#include "app/ssh/session.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#include "app/host_key_dialog_state.hpp"
#include "app/i18n.hpp"
#include "app/log.hpp"
#include "app/proxy_store.hpp"
#include "app/ssh/known_hosts.hpp"
#include "app/ssh/proxy_connect.hpp"

#if defined(JTCLI_HAVE_LIBSSH2)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <mstcpip.h>
#include <windows.h>
#include <libssh2.h>
#include <libssh2_sftp.h>
#endif

namespace jtcli {

namespace {

#if defined(JTCLI_HAVE_LIBSSH2)
void ensure_global_init() {
    static std::once_flag once;
    std::call_once(once, []() {
        WSADATA wsa{};
        WSAStartup(MAKEWORD(2, 2), &wsa);
        libssh2_init(0);
    });
}

std::string libssh2_last_error_string(LIBSSH2_SESSION* sess) {
    char* buf = nullptr;
    int len = 0;
    libssh2_session_last_error(sess, &buf, &len, /*want_buf=*/0);
    return (buf != nullptr && len > 0) ? std::string(buf, static_cast<std::size_t>(len))
                                       : std::string{"unknown libssh2 error"};
}

// UTF-8 路径开本地文件。Windows 的 std::fopen 默认走 ANSI 代码页(GBK/
// CP936),拿到 UTF-8 字节序的中文路径会解析失败,典型错误就是用户 log
// 里看到的 "fopen failed for H:\xxx\最终提交包-...zip"。
//
// 必须先 MultiByteToWideChar 转 UTF-16,再调 _wfopen。Linux/mac 直接
// fopen,POSIX 文件系统 API 接 UTF-8 是原生支持的。
//
// 返回 nullptr 时 caller 自行 LOG_ERROR。mode 用 ASCII("rb"/"wb"/...)
// 即可,内部宽化。
std::FILE* fopen_local(const std::string& path_utf8, const char* mode_ascii) {
    if (path_utf8.empty()) return nullptr;
    const int n = MultiByteToWideChar(CP_UTF8, 0,
                                        path_utf8.c_str(), -1,
                                        nullptr, 0);
    if (n <= 0) return nullptr;
    std::wstring path_w(static_cast<std::size_t>(n - 1), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, path_utf8.c_str(), -1,
                         path_w.data(), n);
    // mode 短 ASCII,直接 widening
    std::wstring mode_w;
    for (const char* p = mode_ascii; *p != '\0'; ++p) {
        mode_w.push_back(static_cast<wchar_t>(*p));
    }
    return ::_wfopen(path_w.c_str(), mode_w.c_str());
}
#endif

}  // namespace

// All state that worker / reader threads need access to lives here so they
// can capture a shared_ptr and outlive the owning SshSession instance.
// Field access discipline:
//   - ssh_state: atomic
//   - err: under err_mu
//   - on_state_changed: emitted on UI thread only
//   - 主 transport (sock/session/channel/sftp): under resource_mu
//   - 副 transport (t_sock/t_session/t_sftp): under t_resource_mu
//   - stop: atomic — workers check each iteration and bail
//
// 双 transport 设计:主连接跑交互 shell + run_command (RemoteMonitor) +
// FileBrowser 的 sftp_list/realpath/mkdir/rename;副连接专做 SFTP transfer
// (sftp_download / sftp_upload)。两条物理 SSH 连接各自独立 LIBSSH2_SESSION
// + socket + mutex,worker 持副锁不影响主锁的所有用户。这样上传/下载
// 期间终端能输入、监控能刷新、文件浏览器能切目录 — 不再饥饿。
//
// 副连接的代价:多一次 TCP+SSH 握手 + 鉴权 (~100-500ms),首次 transfer 时
// 在 worker thread 上 lazy init,不阻 UI。鉴权信息复用主 connection (host
// /port/user/auth/credentials),保存在 conn 字段里。失败设 t_init_failed,
// 后续 transfer 直接返回 false。
struct SshSession::State {
    jtui::Application* app{nullptr};
    std::string conn_id;
    BytesCallback on_bytes;

    std::atomic<SshState> ssh_state{SshState::Idle};
    mutable std::mutex err_mu;
    // err_kind 给上层做语言无关的判定(如 AuthFailed → 弹密码窗);
    // err_detail 是 libssh2 / 系统 errno 的原始诊断文本,给 muted 显示。
    // 用户可见的本地化字描述由 SshSession::error_message() 现场用 tr() 装。
    SshErrorKind err_kind {SshErrorKind::Ok};
    std::string err_detail;
    jtui::Signal<> on_state_changed;
    std::atomic<bool> stop{false};

    // 鉴权信息副本,供副 transport lazy connect 时复用。在 ctor 一次性写入,
    // 之后 read-only,不需要锁(string 字段拷贝即可)。
    Connection conn;

    mutable std::mutex resource_mu;
    // 主 SFTP subsystem 的"操作级"互斥 — resource_mu 是 libssh2 物理调用粒度
    // (lock-per-call,跟 reader_loop 穿插跑避免饥饿),而 SFTP 状态机要求一个
    // 完整逻辑操作(opendir → readdir* → closedir、open → read* → close 等)
    // 之间不能插入另一个对同一 LIBSSH2_SFTP* 的操作 —— libssh2 内部基于
    // request-id 配对响应,并发 sftp_list 会乱掉 handle/packet 流(实测会让
    // 部分 path 拿到 entries=0 写进 cache,见 logs/jtcli-2026-05-14)。
    // 所有走 state_->sftp 的整段操作在最外层拿这把锁;持锁期间 resource_mu
    // 仍可被 reader_loop / 其它非主 sftp 调用获取,不会饥饿。副 sftp
    // (t_sftp) 不受影响,transfer 仍独立并发。
    mutable std::mutex sftp_op_mu;
#if defined(JTCLI_HAVE_LIBSSH2)
    SOCKET sock{INVALID_SOCKET};
    LIBSSH2_SESSION* session{nullptr};
    LIBSSH2_CHANNEL* channel{nullptr};
    // 主 transport handshake 通过用户校验后写入,Match / AcceptOnce /
    // AcceptAndSave 都填同一指纹值。副 transport (ensure_secondary_transport)
    // handshake 后会跟它比对,相等才放行 — 假设副 socket 上的 hostkey 跟
    // 主一致(同一 host:port 几秒内是同一服务器)。空字符串表示主 transport
    // 还没建立完(副不该早于主跑,设计上由 t_init_failed fast path 兜底)。
    std::string verified_sha256_b64;
    // 主 SFTP subsystem,FileBrowser 的 list/realpath/mkdir/rename 走这条;
    // freed in teardown_locked。
    LIBSSH2_SFTP* sftp{nullptr};

    // 副 transport — 仅 SFTP transfer 用。和主 transport 完全独立,
    // 两套 mutex 互不竞争。teardown_locked 会一并清理。
    mutable std::mutex t_resource_mu;
    SOCKET t_sock{INVALID_SOCKET};
    LIBSSH2_SESSION* t_session{nullptr};
    LIBSSH2_SFTP* t_sftp{nullptr};
    std::atomic<bool> t_init_failed{false};
#endif
};

namespace {

// Publish a state transition. Only writes to State; the actual signal emit
// is posted to the UI thread so subscribers always run there.
// kind 给上层做语言无关判定;detail 是 libssh2 / errno 原文,UI 可选展示。
void publish(const std::shared_ptr<SshSession::State>& s,
             SshState next, SshErrorKind kind, std::string detail) {
    s->ssh_state.store(next);
    {
        std::lock_guard<std::mutex> lk(s->err_mu);
        s->err_kind = (next == SshState::Failed) ? kind : SshErrorKind::Ok;
        s->err_detail = (next == SshState::Failed) ? std::move(detail)
                                                    : std::string{};
    }
    if (s->app != nullptr) {
        // Capture shared_ptr by value so the closure keeps State alive
        // until it runs, even if the SshSession is destroyed in the
        // interim.
        auto state_copy = s;
        s->app->post([state_copy]() {
            state_copy->on_state_changed.emit();
        });
    }
}

#if defined(JTCLI_HAVE_LIBSSH2)

void teardown_locked(SshSession::State& s) {
    LOG_INFO(std::string{"teardown_locked: sftp="}
              + (s.sftp != nullptr ? "Y" : "N")
              + " channel=" + (s.channel != nullptr ? "Y" : "N")
              + " session=" + (s.session != nullptr ? "Y" : "N")
              + " sock=" + (s.sock != INVALID_SOCKET ? "Y" : "N"));
    if (s.sftp != nullptr) {
        libssh2_sftp_shutdown(s.sftp);
        s.sftp = nullptr;
    }
    if (s.channel != nullptr) {
        libssh2_channel_free(s.channel);
        s.channel = nullptr;
    }
    if (s.session != nullptr) {
        libssh2_session_disconnect(s.session, "bye");
        libssh2_session_free(s.session);
        s.session = nullptr;
    }
    if (s.sock != INVALID_SOCKET) {
        closesocket(s.sock);
        s.sock = INVALID_SOCKET;
    }
    LOG_INFO("teardown_locked: done");
}

// 副 transport teardown。caller 持 s.t_resource_mu。teardown 顺序固定:
// sftp_shutdown → session_disconnect → session_free → closesocket。
void teardown_secondary_locked(SshSession::State& s) {
    LOG_INFO(std::string{"teardown_secondary_locked: t_sftp="}
              + (s.t_sftp != nullptr ? "Y" : "N")
              + " t_session=" + (s.t_session != nullptr ? "Y" : "N")
              + " t_sock=" + (s.t_sock != INVALID_SOCKET ? "Y" : "N"));
    if (s.t_sftp != nullptr) {
        libssh2_sftp_shutdown(s.t_sftp);
        s.t_sftp = nullptr;
    }
    if (s.t_session != nullptr) {
        libssh2_session_disconnect(s.t_session, "bye");
        libssh2_session_free(s.t_session);
        s.t_session = nullptr;
    }
    if (s.t_sock != INVALID_SOCKET) {
        closesocket(s.t_sock);
        s.t_sock = INVALID_SOCKET;
    }
    LOG_INFO("teardown_secondary_locked: done");
}

// 启用 socket 层 keepalive: OS 兜底心跳,SSH 协议层 keepalive (libssh2_
// keepalive_config + libssh2_keepalive_send) 是主力,这一层是双保险 —
// 万一应用线程卡住没及时发 SSH keepalive,内核仍会按这里设的间隔发 TCP
// keepalive 探测包,让 NAT/防火墙的连接表不会因空闲超时被回收。
//
// Windows 默认 SO_KEEPALIVE 时空闲 2 小时才开始探测,远水不解近渴 —
// 大多数家用路由器 / 企业 NAT 5-15 分钟就把空闲连接回收掉。这里走
// SIO_KEEPALIVE_VALS 把空闲时间压到 60s,探测间隔 10s。探测次数走系统
// 默认(Win 10/11 是 10 次,跟传统 ioctl 接口兼容)。
//
// 失败不致命 — keepalive 是优化项,setsockopt / WSAIoctl 哪怕全部失败,
// SSH 协议层 keepalive 仍然在跑。只 LOG 不返回错。
void enable_socket_keepalive(SOCKET sock) {
    if (sock == INVALID_SOCKET) return;
    int yes = 1;
    setsockopt(sock, SOL_SOCKET, SO_KEEPALIVE,
               reinterpret_cast<const char*>(&yes), sizeof(yes));
    tcp_keepalive ka{};
    ka.onoff             = 1;
    ka.keepalivetime     = 60u * 1000u;  // 空闲 60s 后开始探测
    ka.keepaliveinterval = 10u * 1000u;  // 失败后每 10s 重试
    DWORD bytes_returned = 0;
    WSAIoctl(sock, SIO_KEEPALIVE_VALS, &ka, sizeof(ka),
             nullptr, 0, &bytes_returned, nullptr, nullptr);
}

// connect_target_socket: 一处统一对外 TCP 接入点。优先按 c.proxy_id 查
// ProxyStore,命中走 SOCKS5 / HTTP CONNECT 隧道,未命中 (或代理已删除) 退化
// 成直连。封装了原 do_real_connect / ensure_secondary_transport 里的 DNS +
// ::connect 段, 让两条路径共享代理逻辑。
//
// 成功返回 blocking SOCKET (上游再 set_blocking(0) 给 libssh2 用)。失败返
// 回 INVALID_SOCKET, 通过 *err_kind / *err_detail 输出语义。err_kind 区分:
//   - DnsFailed / ConnectFailed: 直连失败 (原行为)
//   - ProxyHandshakeFailed: 代理协议失败 (新增,UI 可显示代理相关错误)
SOCKET connect_target_socket(const Connection& c,
                              SshErrorKind* err_kind,
                              std::string* err_detail) {
    auto set_err = [&](SshErrorKind k, std::string d) {
        if (err_kind != nullptr) *err_kind = k;
        if (err_detail != nullptr) *err_detail = std::move(d);
    };

    // ---- 代理路径 ----
    if (!c.proxy_id.empty()) {
        const ProxyServer* p = ProxyStore::find(c.proxy_id);
        if (p == nullptr) {
            // proxy_id 指向已被删的 ProxyServer — log + 退化直连。不报错
            // 是为了让用户能修复代理配置后无缝重连;若实在没代理直连不通,
            // 紧接着的直连段会自然报 DnsFailed/ConnectFailed。
            LOG_INFO(std::string{"connect_target: proxy_id "} + c.proxy_id
                      + " not found, falling back to direct");
        } else {
            std::string proxy_err;
            SOCKET sock = INVALID_SOCKET;
            if (p->type == ProxyType::Socks5) {
                sock = detail::connect_via_socks5(
                    p->host, p->port, c.host, c.port,
                    p->user, p->password, &proxy_err);
            } else {
                sock = detail::connect_via_http_connect(
                    p->host, p->port, c.host, c.port,
                    p->user, p->password, &proxy_err);
            }
            if (sock == INVALID_SOCKET) {
                LOG_ERROR(std::string{"connect_target: proxy failed: "}
                          + proxy_err);
                set_err(SshErrorKind::ProxyHandshakeFailed, std::move(proxy_err));
                return INVALID_SOCKET;
            }
            LOG_INFO(std::string{"connect_target: proxy tunnel OK via "}
                      + p->host + ":" + std::to_string(p->port)
                      + " (" + proxy_type_to_string(p->type) + ")");
            return sock;
        }
    }

    // ---- 直连路径 (原 do_real_connect 段) ----
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    addrinfo* ai = nullptr;
    const std::string port_str = std::to_string(c.port);
    if (getaddrinfo(c.host.c_str(), port_str.c_str(), &hints, &ai) != 0
        || ai == nullptr) {
        set_err(SshErrorKind::DnsFailed, c.host);
        return INVALID_SOCKET;
    }
    SOCKET sock = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
    if (sock == INVALID_SOCKET) {
        freeaddrinfo(ai);
        set_err(SshErrorKind::SocketFailed, {});
        return INVALID_SOCKET;
    }
    if (::connect(sock, ai->ai_addr,
                   static_cast<int>(ai->ai_addrlen)) != 0) {
        const int e = WSAGetLastError();
        freeaddrinfo(ai);
        closesocket(sock);
        set_err(SshErrorKind::ConnectFailed,
                c.host + ":" + std::to_string(c.port)
                + " (WSA " + std::to_string(e) + ")");
        return INVALID_SOCKET;
    }
    freeaddrinfo(ai);
    return sock;
}

// Canonical libssh2 non-blocking helper: wait until the underlying
// socket is actually readable / writable in the direction libssh2 said
// it was blocked on. Replaces blind sleep — without an explicit select,
// big SFTP transfers stall after the first chunk because every
// `sleep(5ms)` retry hits EAGAIN again before STATUS packets have had
// time to arrive over the wire. select() returns as soon as the kernel
// has the right state, so retries happen exactly when libssh2 can
// actually progress. Caller must NOT hold resource_mu — the wait may
// be 50ms+, which would otherwise starve everyone else (reader,
// RemoteMonitor poll, UI typing, etc.).
//
// `dir` and `sock` are captured under the lock by the caller before
// release; this fn is pure I/O wait, no libssh2 state touched.
void wait_socket(SOCKET sock, int dir) {
    if (sock == INVALID_SOCKET) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        return;
    }
    fd_set rfd;
    fd_set wfd;
    FD_ZERO(&rfd);
    FD_ZERO(&wfd);
    fd_set* readfd  = nullptr;
    fd_set* writefd = nullptr;
    if (dir & LIBSSH2_SESSION_BLOCK_INBOUND)  { FD_SET(sock, &rfd); readfd  = &rfd; }
    if (dir & LIBSSH2_SESSION_BLOCK_OUTBOUND) { FD_SET(sock, &wfd); writefd = &wfd; }
    if (readfd == nullptr && writefd == nullptr) {
        // libssh2 didn't tell us a direction — fall back to a small sleep
        // so we don't busy-loop.
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        return;
    }
    timeval tv{};
    tv.tv_sec  = 0;
    tv.tv_usec = 100000;  // 100ms cap so we re-check stop flag etc.
    select(static_cast<int>(sock) + 1, readfd, writefd, nullptr, &tv);
}

// 主 transport hostkey 校验流程 — handshake 之后、auth 之前必走。Match
// (known_hosts 已存且指纹一致)直接放行;NotFound (第一次见)弹三选项弹窗;
// Mismatch (指纹变了)弹二选项警告弹窗。用户拒绝 → 返回 false,err_kind_out
// 填具体 SshErrorKind(上层 publish 时统一 tr() 装本地化字);接受 +
// AcceptAndSave 还顺路写 known_hosts 文件。
//
// 通过后把本次确认的 SHA256 通过 out_sha256 返回,caller 写进
// State::verified_sha256_b64,供副 transport 复用做 fast path。
//
// 跨线程提醒:本函数在 worker thread 上跑,会通过 HostKeyDialogState
// 阻塞等用户在 UI 线程点按钮。should_cancel = [s]() { return s->stop.load(); }
// 让 SshSession 析构(关 tab)能 timely 唤醒 worker,500ms 内退出。
bool verify_hostkey_interactive(LIBSSH2_SESSION* sess,
                                  const std::string& host, int port,
                                  const std::function<bool()>& should_cancel,
                                  std::string* out_sha256,
                                  SshErrorKind* err_kind_out) {
    LOG_INFO(std::string{"verify_hostkey_interactive: "} + host + ":"
              + std::to_string(port));
    auto info = KnownHosts::compute(sess);
    if (!info) {
        LOG_ERROR("KnownHosts::compute returned nullopt");
        if (err_kind_out != nullptr) *err_kind_out = SshErrorKind::HostKeyComputeFailed;
        return false;
    }
    LOG_INFO(std::string{"hostkey computed: type="} + info->key_type
              + " sha256=" + info->sha256_b64);

    const auto check = KnownHosts::check(sess, host, port, *info);
    LOG_INFO(std::string{"KnownHosts::check returned "}
              + std::to_string(static_cast<int>(check)));

    using Decision = HostKeyDialogState::Decision;
    using Mode = HostKeyDialogState::Mode;
    Decision decision = Decision::AcceptAndSave;  // Match 路径不弹窗

    switch (check) {
    case HostKeyCheckResult::Match:
        // 已知 host,指纹一致 — 静默通过。
        break;
    case HostKeyCheckResult::NotFound:
        decision = HostKeyDialogState::open_and_wait(
            Mode::FirstTime, host, port,
            info->key_type, info->sha256_b64, info->md5_hex,
            should_cancel);
        break;
    case HostKeyCheckResult::Mismatch:
        decision = HostKeyDialogState::open_and_wait(
            Mode::Mismatch, host, port,
            info->key_type, info->sha256_b64, info->md5_hex,
            should_cancel);
        break;
    case HostKeyCheckResult::Failure:
        // known_hosts 文件 IO 异常(磁盘满 / 权限) — 降级当 NotFound 处理,
        // 不静默通过(免被中间人利用磁盘异常绕过校验)。
        LOG_WARN("KnownHosts::check returned Failure, treating as NotFound");
        decision = HostKeyDialogState::open_and_wait(
            Mode::FirstTime, host, port,
            info->key_type, info->sha256_b64, info->md5_hex,
            should_cancel);
        break;
    }

    if (decision == Decision::Reject) {
        LOG_INFO("verify_hostkey_interactive: user rejected");
        if (err_kind_out != nullptr) *err_kind_out = SshErrorKind::HostKeyUserRejected;
        return false;
    }

    if (decision == Decision::AcceptAndSave) {
        if (!KnownHosts::add(sess, host, port, *info)) {
            // 写文件失败但本次握手仍可推进 — 记录 warn,下次重连还会
            // 弹 NotFound,用户体感"保存失败"但没阻塞当下连接。
            LOG_WARN("KnownHosts::add failed (disk full / readonly?)");
        } else {
            LOG_INFO("KnownHosts::add succeeded");
        }
    }

    if (out_sha256 != nullptr) *out_sha256 = info->sha256_b64;
    LOG_INFO("verify_hostkey_interactive: passed");
    return true;
}

// 副 transport hostkey 校验 — 不弹窗,只跟主 transport 已确认的 sha256
// 比对。指纹一致(同一服务器)放行;不一致拒绝。这一层 fast path 让用户
// 不会在每次 SFTP transfer lazy connect 时再被 dialog 打扰一次,但仍能
// 防住"主 socket 通,副 socket 上中间人偷换"这类(罕见)攻击。
//
// 调用前请确认 expected 非空(主 transport 已 verified 完成)。
bool verify_hostkey_against(LIBSSH2_SESSION* sess,
                              const std::string& expected_sha256_b64) {
    if (expected_sha256_b64.empty()) return false;
    auto info = KnownHosts::compute(sess);
    if (!info) return false;
    return info->sha256_b64 == expected_sha256_b64;
}

// Lock-per-call SFTP init: caller does NOT hold resource_mu. We acquire
// it just for the libssh2_sftp_init call, then release + wait_socket on
// EAGAIN. This is the canonical pattern for any path that's competing
// with an in-flight transfer worker — without it, monitor poll /
// directory listing / mkdir / rename all freeze for the duration of the
// upload because they pile up behind the lock.
bool ensure_sftp_unlocked(SshSession::State& s) {
    while (true) {
        int dir = 0;
        SOCKET sock = INVALID_SOCKET;
        {
            std::lock_guard<std::mutex> lk(s.resource_mu);
            if (s.session == nullptr) return false;
            if (s.sftp != nullptr) return true;
            s.sftp = libssh2_sftp_init(s.session);
            if (s.sftp != nullptr) return true;
            const int rc = libssh2_session_last_errno(s.session);
            if (rc != LIBSSH2_ERROR_EAGAIN) return false;
            dir = libssh2_session_block_directions(s.session);
            sock = s.sock;
        }
        wait_socket(sock, dir);
    }
}

// 主 SFTP "操作级"互斥的 RAII 抓取。每个走 state_->sftp 的 SshSession::sftp_*
// 入口都应该构造一个本对象 —— ensure_sftp_unlocked 确保 sftp init 完成,
// 同时持有 sftp_op_mu 直到本对象析构,把 opendir/readdir/closedir、
// open/read/close 等整段 SFTP 状态机操作串行化。libssh2 的 LIBSSH2_SFTP*
// 不支持并发逻辑操作,虽然 resource_mu 把 libssh2 物理调用 lock-per-call
// 化避免饥饿,但状态机层面必须排他 —— 否则 worker 并发跑 sftp_list 会
// 让 readdir 拿到错配的 packet,部分 path 返回 entries=0 写进 cache
// (见 logs/jtcli-2026-05-14)。失败(session 已 down)owns_lock()=false,
// 调用方 fast-fail return。reader_loop 只拿 resource_mu,从不拿这把锁,
// 不会饥饿;副 sftp (t_sftp / transfer) 用另一套锁,完全独立。
[[nodiscard]] std::unique_lock<std::mutex>
acquire_main_sftp_op(SshSession::State& s) {
    if (!ensure_sftp_unlocked(s)) {
        return std::unique_lock<std::mutex>{};
    }
    return std::unique_lock<std::mutex>(s.sftp_op_mu);
}

// 副 transport lazy connect。第一次 transfer 时在 worker thread 上跑
// (DNS + TCP + SSH handshake + auth + sftp_init),不持任何锁,不阻 UI。
// 成功后 t_session/t_sock/t_sftp 全部 ready,后续 transfer 只走副锁。
// 失败一次就 set t_init_failed = true,后续 transfer 直接返回 false
// (不重试 — 用户可以等连接重建后再传)。
//
// 注意:握手阶段的 socket 是 blocking 模式,handshake / auth 都是同步
// 等;sftp_init 之前才 set_blocking(0)。这跟 do_real_connect 的主连接
// 流程一致,共享 ensure_global_init 的 WSAStartup + libssh2_init。
bool ensure_secondary_transport(SshSession::State& s) {
    // Fast path 1:已经 ready
    {
        std::lock_guard<std::mutex> lk(s.t_resource_mu);
        if (s.t_session != nullptr && s.t_sftp != nullptr) return true;
    }
    // Fast path 2:之前失败过
    if (s.t_init_failed.load(std::memory_order_acquire)) return false;
    if (s.stop.load()) return false;
    LOG_INFO(std::string{"ensure_secondary_transport begin: "} + s.conn.host
              + ":" + std::to_string(s.conn.port));

    ensure_global_init();

    // ---- DNS + TCP (经代理或直连,跟主 transport 同款) ----
    SOCKET sock = connect_target_socket(s.conn, nullptr, nullptr);
    if (sock == INVALID_SOCKET) {
        // 副 transport 不弹 UI 错误,但仍记 t_init_failed 阻止后续重试
        // (fast path 2)。用户重连主链路时 State 会重建,失败标志一起清零。
        LOG_ERROR("ensure_secondary_transport: connect_target_socket failed");
        s.t_init_failed.store(true, std::memory_order_release);
        return false;
    }
    enable_socket_keepalive(sock);

    // ---- SSH handshake ----
    LIBSSH2_SESSION* sess = libssh2_session_init();
    if (sess == nullptr) {
        closesocket(sock);
        s.t_init_failed.store(true, std::memory_order_release);
        return false;
    }
    if (libssh2_session_handshake(sess, sock) != 0) {
        libssh2_session_free(sess);
        closesocket(sock);
        s.t_init_failed.store(true, std::memory_order_release);
        return false;
    }

    // 副 transport hostkey 校验:跟主 transport 已确认的 sha256 比对。
    // 不弹 dialog,严格防 socket 层 MITM 偷换(主 socket 通而副不通的极
    // 端场景)。expected 来自主 transport `s.verified_sha256_b64`,主连
    // 接 ready 之后才有值;副连接 lazy init 时主早已 verified,正常路径
    // 必非空。
    {
        std::string expected;
        {
            std::lock_guard<std::mutex> lk(s.resource_mu);
            expected = s.verified_sha256_b64;
        }
        if (!verify_hostkey_against(sess, expected)) {
            libssh2_session_disconnect(sess, "host key mismatch on secondary");
            libssh2_session_free(sess);
            closesocket(sock);
            s.t_init_failed.store(true, std::memory_order_release);
            LOG_ERROR("Secondary transport hostkey verification failed");
            return false;
        }
    }

    // ---- Auth ----
    int auth_rc = -1;
    switch (s.conn.auth) {
    case AuthMethod::Password:
        auth_rc = libssh2_userauth_password(
            sess, s.conn.user.c_str(), s.conn.password.c_str());
        break;
    case AuthMethod::PublicKey:
        auth_rc = libssh2_userauth_publickey_fromfile(
            sess, s.conn.user.c_str(), nullptr,
            s.conn.private_key.c_str(), "");
        break;
    case AuthMethod::KeyboardInteractive:
        auth_rc = -1;
        break;
    }
    if (auth_rc != 0) {
        libssh2_session_disconnect(sess, "auth failed");
        libssh2_session_free(sess);
        closesocket(sock);
        s.t_init_failed.store(true, std::memory_order_release);
        return false;
    }

    // SSH 协议层 keepalive,跟主连接同款。副 transport 长时间无传输任务时
    // 也不能让 NAT 把 socket 回收 — 否则下次用户点上传/下载的瞬间会先撞
    // 一记「重新建副连接」的延迟(~100-500ms)甚至失败(t_init_failed 直接
    // 锁死)。reader_loop 不管副连接,但副连接的 keepalive_send 调用放在
    // 传输 worker / wait_secondary_idle 路径里 (后续如果出现长时间空闲
    // 副连接的场景再加;当前传输完成后副连接保留但低频访问,SSH 协议
    // keepalive 主要靠服务器定期 send_request 维持 — 这里 want_reply=1 +
    // 30s 间隔已经让服务器侧的 sshd 有理由不超时关连接)。
    libssh2_keepalive_config(sess, /*want_reply=*/1, /*interval=*/30);

    // ---- 切非阻塞 + SFTP init ----
    libssh2_session_set_blocking(sess, 0);

    LIBSSH2_SFTP* sftp = nullptr;
    while (true) {
        sftp = libssh2_sftp_init(sess);
        if (sftp != nullptr) break;
        const int rc = libssh2_session_last_errno(sess);
        if (rc != LIBSSH2_ERROR_EAGAIN) {
            libssh2_session_disconnect(sess, "sftp init failed");
            libssh2_session_free(sess);
            closesocket(sock);
            s.t_init_failed.store(true, std::memory_order_release);
            return false;
        }
        const int dir = libssh2_session_block_directions(sess);
        wait_socket(sock, dir);
    }

    // ---- Publish 进 State ----
    {
        std::lock_guard<std::mutex> lk(s.t_resource_mu);
        if (s.stop.load()) {
            // SshSession 析构中,撤
            libssh2_sftp_shutdown(sftp);
            libssh2_session_disconnect(sess, "ssh session aborted");
            libssh2_session_free(sess);
            closesocket(sock);
            return false;
        }
        s.t_sock = sock;
        s.t_session = sess;
        s.t_sftp = sftp;
    }
    return true;
}

// Reader thread body — drains channel into the on_bytes callback. Holds
// resource_mu while calling libssh2 (libssh2 isn't reentrant on the same
// session). Exits when stop is set or on EOF / hard error.
//
// 三个职责合在这一个线程:
//   1. 拿 channel 数据喂 on_bytes (主功能)
//   2. EAGAIN 时锁外 wait_socket,跟 §3.14 风格一致 — 不再盲 sleep(30ms)
//   3. 周期调 libssh2_keepalive_send 触发 SSH 协议层心跳。libssh2 内部
//      不会自己定时发 (config 只是配参数),必须有人来 poke。reader 是
//      session 上唯一的常驻线程,放这里最自然。空闲 shell 才不会被 NAT/
//      防火墙无声 RST。
void reader_loop(std::shared_ptr<SshSession::State> s) {
    LOG_INFO(std::string{"reader_loop enter: conn_id="} + s->conn_id);
    char buf[4096];
    auto next_keepalive = std::chrono::steady_clock::now()
                        + std::chrono::seconds(30);
    while (!s->stop.load()) {
        ssize_t n = -1;
        bool eof = false;
        int dir = 0;
        SOCKET sock = INVALID_SOCKET;
        {
            std::lock_guard<std::mutex> lk(s->resource_mu);
            if (s->channel == nullptr) break;

            // SSH 协议层心跳 — 必须持 resource_mu (同 session 不可重入,
            // §3.6)。libssh2_keepalive_send 第二参数是 out,告诉调用方下
            // 次该多久后再调。EAGAIN 不更新 next_keepalive 让下次循环
            // 重试;其它错误也不专门处理 — 下面的 channel_read 会因
            // socket 异常进 n<0 分支自然退出。
            if (std::chrono::steady_clock::now() >= next_keepalive
                && s->session != nullptr) {
                int next_secs = 30;
                const int rc = libssh2_keepalive_send(s->session, &next_secs);
                if (rc == 0) {
                    if (next_secs <= 0) next_secs = 30;
                    next_keepalive = std::chrono::steady_clock::now()
                                   + std::chrono::seconds(next_secs);
                }
            }

            n = libssh2_channel_read(s->channel, buf, sizeof(buf));
            if (n == 0) {
                eof = (libssh2_channel_eof(s->channel) != 0);
            }
            if ((n == LIBSSH2_ERROR_EAGAIN || (n == 0 && !eof))
                && s->session != nullptr) {
                dir = libssh2_session_block_directions(s->session);
                sock = s->sock;
            }
        }
        if (n == LIBSSH2_ERROR_EAGAIN) {
            wait_socket(sock, dir);
            continue;
        }
        if (n < 0) {
            publish(s, SshState::Failed, SshErrorKind::ChannelReadError,
                    "channel read error: " + std::to_string(n));
            break;
        }
        if (n == 0) {
            if (eof) {
                publish(s, SshState::Idle, SshErrorKind::Ok, {});
                break;
            }
            wait_socket(sock, dir);
            continue;
        }
        if (s->on_bytes) {
            s->on_bytes(std::string(buf, static_cast<std::size_t>(n)));
        }
    }
    LOG_INFO(std::string{"reader_loop exit: conn_id="} + s->conn_id
              + " stop=" + (s->stop.load() ? "Y" : "N"));
}

// Connect worker — runs on a detached thread, kicks off the SSH handshake
// + auth + channel + shell, then spawns the reader thread.
void do_real_connect(std::shared_ptr<SshSession::State> s, Connection c) {
    LOG_INFO(std::string{"do_real_connect enter: "} + c.host + ":"
              + std::to_string(c.port));
    ensure_global_init();

    SshErrorKind sock_err_kind = SshErrorKind::Unknown;
    std::string  sock_err_detail;
    SOCKET sock = connect_target_socket(c, &sock_err_kind, &sock_err_detail);
    if (sock == INVALID_SOCKET) {
        publish(s, SshState::Failed, sock_err_kind, std::move(sock_err_detail));
        return;
    }
    enable_socket_keepalive(sock);

    LIBSSH2_SESSION* sess = libssh2_session_init();
    if (sess == nullptr) {
        closesocket(sock);
        publish(s, SshState::Failed, SshErrorKind::LibsshInitFailed, {});
        return;
    }
    if (libssh2_session_handshake(sess, sock) != 0) {
        std::string err = libssh2_last_error_string(sess);
        libssh2_session_free(sess);
        closesocket(sock);
        publish(s, SshState::Failed, SshErrorKind::HandshakeFailed, err);
        return;
    }
    LOG_INFO("do_real_connect: handshake OK");

    // Hostkey 校验 — handshake 之后、auth 之前必走。用户拒绝则不应该把
    // 密码 / 私钥递交给一个未确认身份的服务器。should_cancel = stop flag
    // 让 SshSession 析构(关 tab)能 timely 唤醒 worker(500ms 内)。
    {
        std::string verified_sha256;
        SshErrorKind hostkey_err_kind = SshErrorKind::HostKeyUserRejected;
        auto stop_pred = [s]() { return s->stop.load(); };
        if (!verify_hostkey_interactive(sess, c.host, c.port,
                                          stop_pred,
                                          &verified_sha256, &hostkey_err_kind)) {
            libssh2_session_disconnect(sess, "host key rejected");
            libssh2_session_free(sess);
            closesocket(sock);
            // stop=true 路径不 publish Failed,直接静默退出 —— SshSession
            // 已析构,不应该在 UI 上显示一个莫须有的"用户拒绝"。
            if (!s->stop.load()) {
                publish(s, SshState::Failed, hostkey_err_kind, {});
            }
            return;
        }
        if (s->stop.load()) {
            libssh2_session_disconnect(sess, "ssh session aborted");
            libssh2_session_free(sess);
            closesocket(sock);
            return;
        }
        std::lock_guard<std::mutex> lk(s->resource_mu);
        s->verified_sha256_b64 = std::move(verified_sha256);
    }

    int auth_rc = -1;
    switch (c.auth) {
    case AuthMethod::Password:
        auth_rc = libssh2_userauth_password(sess, c.user.c_str(), c.password.c_str());
        break;
    case AuthMethod::PublicKey:
        auth_rc = libssh2_userauth_publickey_fromfile(
            sess, c.user.c_str(), nullptr, c.private_key.c_str(), "");
        break;
    case AuthMethod::KeyboardInteractive:
        auth_rc = -1;
        break;
    }
    if (auth_rc != 0) {
        std::string err = libssh2_last_error_string(sess);
        libssh2_session_disconnect(sess, "auth failed");
        libssh2_session_free(sess);
        closesocket(sock);
        publish(s, SshState::Failed, SshErrorKind::AuthFailed, err);
        return;
    }
    LOG_INFO("do_real_connect: auth OK");

    // SSH 协议层 keepalive: 30s 一次,want_reply=1 走 keepalive@openssh.com
    // global request,服务器必须 ack。穿透 NAT/防火墙的有效心跳就靠它 —
    // 同类 SSH 客户端通常默认开启,空闲 shell 才
    // 不会被中间设备无声 RST 掉。reader_loop 周期调 libssh2_keepalive_send
    // 实际触发发送(libssh2 内部不会自动定时)。
    libssh2_keepalive_config(sess, /*want_reply=*/1, /*interval=*/30);

    LIBSSH2_CHANNEL* ch = libssh2_channel_open_session(sess);
    if (ch == nullptr) {
        std::string err = libssh2_last_error_string(sess);
        libssh2_session_disconnect(sess, "channel open failed");
        libssh2_session_free(sess);
        closesocket(sock);
        publish(s, SshState::Failed, SshErrorKind::ChannelOpenFailed, err);
        return;
    }
    if (libssh2_channel_request_pty(ch, "xterm-256color") != 0) {
        std::string err = libssh2_last_error_string(sess);
        libssh2_channel_free(ch);
        libssh2_session_disconnect(sess, "pty failed");
        libssh2_session_free(sess);
        closesocket(sock);
        publish(s, SshState::Failed, SshErrorKind::PtyRequestFailed, err);
        return;
    }
    if (libssh2_channel_shell(ch) != 0) {
        std::string err = libssh2_last_error_string(sess);
        libssh2_channel_free(ch);
        libssh2_session_disconnect(sess, "shell failed");
        libssh2_session_free(sess);
        closesocket(sock);
        publish(s, SshState::Failed, SshErrorKind::ShellStartFailed, err);
        return;
    }

    libssh2_session_set_blocking(sess, 0);

    // Stash + spawn reader. Check stop one more time under the resource
    // lock so a destructor between handshake and reader-spawn doesn't get
    // a stranded session.
    {
        std::lock_guard<std::mutex> lk(s->resource_mu);
        if (s->stop.load()) {
            // SshSession was destroyed mid-handshake. Tear down what we
            // built and bail without publishing Connected.
            libssh2_channel_free(ch);
            libssh2_session_disconnect(sess, "ssh session aborted");
            libssh2_session_free(sess);
            closesocket(sock);
            return;
        }
        s->sock = sock;
        s->session = sess;
        s->channel = ch;
    }

    LOG_INFO("do_real_connect: stash done, publishing Connected");
    publish(s, SshState::Connected, SshErrorKind::Ok, {});

    std::thread([s]() { reader_loop(std::move(s)); }).detach();
}

#else  // !JTCLI_HAVE_LIBSSH2 → stub

// 没有 libssh2 链接进来 (mingw-cross 编译验证版本 / 缺 vcpkg 的 MSVC 配置)
// 时,绝不能假装 Connected — 之前那样做会让用户在死终端里打字,没回显也
// 没错误,体感是「程序坏了」。改为:短暂 Connecting → 立刻 Failed,带明确
// 诊断信息,沿用主线连接失败的展示通路(main_window 的 build_terminal_view
// 会把 error_message 显示在终端占位区)。
//
// 这样 stub 模式仍然能跑 UI 流程(连接列表 / 对话框 / 主题切换 / sidebar
// 占位等),但试图连接服务器时立刻给出可执行的修复路径(用 vcpkg 重建)。
void do_real_connect(std::shared_ptr<SshSession::State> s, Connection /*c*/) {
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    if (s->stop.load()) return;
    publish(s, SshState::Failed, SshErrorKind::StubBuild, {});
}

#endif

}  // namespace

SshSession::SshSession(jtui::Application& app,
                        const Connection& conn,
                        BytesCallback on_bytes)
    : state_{std::make_shared<State>()} {
    state_->app = &app;
    state_->conn_id = conn.id;
    state_->conn = conn;  // 副 transport lazy connect 时复用鉴权信息
    state_->on_bytes = std::move(on_bytes);
    state_->ssh_state.store(SshState::Connecting);
    LOG_INFO(std::string{"SshSession ctor: conn_id="} + conn.id
              + " host=" + conn.host
              + ":" + std::to_string(conn.port));

    Connection c = conn;
    auto s = state_;
    std::thread([s = std::move(s), c = std::move(c)]() mutable {
        do_real_connect(std::move(s), std::move(c));
    }).detach();
}

SshSession::~SshSession() {
    if (!state_) return;
    LOG_INFO(std::string{"SshSession dtor enter: conn_id="} + state_->conn_id);
    state_->stop.store(true);
#if defined(JTCLI_HAVE_LIBSSH2)
    {
        std::lock_guard<std::mutex> lk(state_->resource_mu);
        teardown_locked(*state_);
    }
    {
        // 副 transport 完全独立的 mutex,跟主清理顺序无依赖。如果还没
        // lazy init 过 t_session 就是 nullptr,teardown_secondary_locked 全 no-op。
        std::lock_guard<std::mutex> lk(state_->t_resource_mu);
        teardown_secondary_locked(*state_);
    }
#endif
    state_->ssh_state.store(SshState::Idle);
    LOG_INFO(std::string{"SshSession dtor exit: conn_id="} + state_->conn_id);
    // Detached threads still hold their own shared_ptr<State> copies and
    // will exit on the next iteration when they see stop=true / channel
    // null. Our shared_ptr drops here; State is freed once they exit.
}

SshState SshSession::state() const noexcept {
    return state_ ? state_->ssh_state.load() : SshState::Idle;
}

// 现场用 tr() 装配:err_kind 选模板字符串,detail(host/raw libssh2 文本)
// 拼到尾巴。locale 切换后下一次 paint 调本函数 即拿到新语言。Ok 状态 / state_
// 为空时返回空串,调用方据此决定要不要画 placeholder 文案。
std::string SshSession::error_message() const {
    if (!state_) return {};
    SshErrorKind kind;
    std::string detail;
    {
        std::lock_guard<std::mutex> lk(state_->err_mu);
        kind = state_->err_kind;
        detail = state_->err_detail;
    }
    auto with_detail = [&](std::string_view key) -> std::string {
        std::string base = tr(key);
        if (!detail.empty()) {
            base.append(": ");
            base.append(detail);
        }
        return base;
    };
    switch (kind) {
    case SshErrorKind::Ok:                  return {};
    case SshErrorKind::DnsFailed:           return with_detail("ssh.error.dns_failed");
    case SshErrorKind::SocketFailed:        return tr("ssh.error.socket_failed");
    case SshErrorKind::ConnectFailed:       return with_detail("ssh.error.connect_failed");
    case SshErrorKind::LibsshInitFailed:    return tr("ssh.error.libssh_init_failed");
    case SshErrorKind::HandshakeFailed:     return with_detail("ssh.error.handshake_failed");
    case SshErrorKind::HostKeyComputeFailed: return tr("security.hostkey.error.compute_failed");
    case SshErrorKind::HostKeyUserRejected: return tr("security.hostkey.error.user_rejected");
    case SshErrorKind::HostKeyTimeout:      return tr("security.hostkey.error.timeout");
    case SshErrorKind::HostKeySaveFailed:   return tr("security.hostkey.error.save_failed");
    case SshErrorKind::AuthFailed:          return tr("ssh.error.auth_failed");
    case SshErrorKind::ChannelOpenFailed:   return with_detail("ssh.error.channel_open_failed");
    case SshErrorKind::PtyRequestFailed:    return with_detail("ssh.error.pty_request_failed");
    case SshErrorKind::ShellStartFailed:    return with_detail("ssh.error.shell_start_failed");
    case SshErrorKind::ChannelReadError:    return with_detail("ssh.error.channel_read_error");
    case SshErrorKind::StubBuild:           return tr("ssh.error.stub_build");
    case SshErrorKind::ProxyHandshakeFailed: return with_detail("ssh.error.proxy_handshake_failed");
    case SshErrorKind::Unknown:             return with_detail("ssh.error.unknown");
    }
    return with_detail("ssh.error.unknown");
}

SshErrorKind SshSession::error_kind() const noexcept {
    if (!state_) return SshErrorKind::Ok;
    std::lock_guard<std::mutex> lk(state_->err_mu);
    return state_->err_kind;
}

std::string SshSession::error_detail() const {
    if (!state_) return {};
    std::lock_guard<std::mutex> lk(state_->err_mu);
    return state_->err_detail;
}

const std::string& SshSession::current_id() const noexcept {
    static const std::string empty;
    return state_ ? state_->conn_id : empty;
}

void SshSession::write(std::string_view data) {
    if (data.empty() || !state_) return;
#if defined(JTCLI_HAVE_LIBSSH2)
    // Lock-per-call (§3.14). UI thread calls this on every keystroke;
    // if a transfer is in flight, holding the lock through EAGAIN sleep
    // would cause the worker to starve and the typed key to hang.
    std::size_t total = 0;
    while (total < data.size()) {
        ssize_t n;
        int dir = 0;
        SOCKET sock = INVALID_SOCKET;
        {
            std::lock_guard<std::mutex> lk(state_->resource_mu);
            if (state_->channel == nullptr) return;
            n = libssh2_channel_write(
                state_->channel, data.data() + total, data.size() - total);
            if (n == LIBSSH2_ERROR_EAGAIN) {
                dir = libssh2_session_block_directions(state_->session);
                sock = state_->sock;
            }
        }
        if (n == LIBSSH2_ERROR_EAGAIN) {
            wait_socket(sock, dir);
            continue;
        }
        if (n < 0) break;
        total += static_cast<std::size_t>(n);
    }
#else
    (void)data;
#endif
}

void SshSession::request_pty_size(int cols, int rows) {
    if (cols <= 0 || rows <= 0 || !state_) return;
#if defined(JTCLI_HAVE_LIBSSH2)
    // Lock-per-call (§3.14) — request_pty_size is called from the UI
    // thread on TerminalView's first tick after a rebuild. If we held
    // the lock through the EAGAIN sleep, an in-flight SFTP transfer
    // worker would be starved (lock held by UI thread spinning in this
    // loop) → the whole app freezes until pty_size finally succeeds.
    while (true) {
        int rc;
        int dir = 0;
        SOCKET sock = INVALID_SOCKET;
        {
            std::lock_guard<std::mutex> lk(state_->resource_mu);
            if (state_->channel == nullptr) return;
            rc = libssh2_channel_request_pty_size(state_->channel, cols, rows);
            if (rc == LIBSSH2_ERROR_EAGAIN) {
                dir = libssh2_session_block_directions(state_->session);
                sock = state_->sock;
            }
        }
        if (rc == 0) return;
        if (rc != LIBSSH2_ERROR_EAGAIN) return;
        wait_socket(sock, dir);
    }
#else
    (void)cols;
    (void)rows;
#endif
}

std::string SshSession::run_command(std::string_view cmd) {
    if (!state_) return {};
#if defined(JTCLI_HAVE_LIBSSH2)
    // Lock-per-call (§3.14). RemoteMonitor 每 2s 跑一次,如果整段持锁 +
    // 锁内 sleep,传输 worker 在 chunk 之间释放锁的窗口立刻被 run_command
    // 抢走,然后 worker 又抢回去 — 互相饿,体感就是传输期间 sidebar 不
    // 更新、终端打字卡半秒。改成 lock-per-call:每个 libssh2 调用 in/out
    // 锁一次,EAGAIN 时把 dir+sock 在锁内捕获,锁外 select 等 socket 就
    // 绪。reader / worker / 别的 SFTP 调用都能在 EAGAIN 间隙抢到锁。
    LIBSSH2_CHANNEL* ch = nullptr;

    // ---- Phase 1: open channel ----
    while (true) {
        int dir = 0;
        SOCKET sock = INVALID_SOCKET;
        bool need_wait = false;
        {
            std::lock_guard<std::mutex> lk(state_->resource_mu);
            if (state_->session == nullptr) return {};
            ch = libssh2_channel_open_session(state_->session);
            if (ch != nullptr) break;
            const int rc = libssh2_session_last_errno(state_->session);
            if (rc != LIBSSH2_ERROR_EAGAIN) return {};
            dir = libssh2_session_block_directions(state_->session);
            sock = state_->sock;
            need_wait = true;
        }
        if (need_wait) wait_socket(sock, dir);
    }

    // ---- Phase 2: exec ----
    const std::string cmd_str{cmd};
    while (true) {
        int rc;
        int dir = 0;
        SOCKET sock = INVALID_SOCKET;
        {
            std::lock_guard<std::mutex> lk(state_->resource_mu);
            if (state_->session == nullptr) return {};
            rc = libssh2_channel_exec(ch, cmd_str.c_str());
            if (rc == 0) break;
            if (rc != LIBSSH2_ERROR_EAGAIN) {
                libssh2_channel_free(ch);
                return {};
            }
            dir = libssh2_session_block_directions(state_->session);
            sock = state_->sock;
        }
        wait_socket(sock, dir);
    }

    // ---- Phase 3: read until idle ----
    // wait_socket 是 100ms timeout,idle_ticks > 5 ≈ 500ms 没数据就认定
    // 命令完成。比老的 200 * 5ms 紧凑,但 RemoteMonitor 的命令(cat
    // /proc/* + echo @@END)输出 ms 级,500ms tail 足够。
    std::string out;
    char buf[4096];
    int idle_ticks = 0;
    while (true) {
        ssize_t n;
        int dir = 0;
        SOCKET sock = INVALID_SOCKET;
        {
            std::lock_guard<std::mutex> lk(state_->resource_mu);
            if (state_->session == nullptr) break;
            n = libssh2_channel_read(ch, buf, sizeof(buf));
            if (n == LIBSSH2_ERROR_EAGAIN) {
                dir = libssh2_session_block_directions(state_->session);
                sock = state_->sock;
            }
        }
        if (n > 0) {
            out.append(buf, static_cast<std::size_t>(n));
            idle_ticks = 0;
            continue;
        }
        if (n == LIBSSH2_ERROR_EAGAIN) {
            if (++idle_ticks > 5) break;
            wait_socket(sock, dir);
            continue;
        }
        break;
    }

    // ---- Phase 4: close + free ----
    while (true) {
        int rc;
        int dir = 0;
        SOCKET sock = INVALID_SOCKET;
        {
            std::lock_guard<std::mutex> lk(state_->resource_mu);
            if (state_->session == nullptr) break;
            rc = libssh2_channel_close(ch);
            if (rc == LIBSSH2_ERROR_EAGAIN) {
                dir = libssh2_session_block_directions(state_->session);
                sock = state_->sock;
            }
        }
        if (rc != LIBSSH2_ERROR_EAGAIN) break;
        wait_socket(sock, dir);
    }
    {
        std::lock_guard<std::mutex> lk(state_->resource_mu);
        if (state_->session != nullptr) libssh2_channel_free(ch);
    }
    return out;
#else
    (void)cmd;
    return {};
#endif
}

SshSession::ExecResult SshSession::exec_command_streaming(
        std::string_view command,
        std::string_view stdin_data,
        StreamCallback on_stdout,
        StreamCallback on_stderr,
        int timeout_sec,
        CancelPredicate should_cancel) {
    ExecResult result;
    if (!state_) {
        result.error = "session 未连接";
        return result;
    }
#if defined(JTCLI_HAVE_LIBSSH2)
    using Clock = std::chrono::steady_clock;
    const auto deadline = Clock::now()
        + std::chrono::seconds(timeout_sec > 0 ? timeout_sec : 600);

    auto check_timeout = [&]() -> bool {
        if (Clock::now() >= deadline) {
            result.timed_out = true;
            return true;
        }
        return false;
    };
    auto check_cancel = [&]() -> bool {
        if (should_cancel && should_cancel()) {
            result.canceled = true;
            return true;
        }
        return false;
    };

    LIBSSH2_CHANNEL* ch = nullptr;

    // ---- Phase 1: open channel ----
    while (true) {
        if (check_cancel() || check_timeout()) {
            result.error = result.timed_out ? "open channel 超时" : "用户取消";
            return result;
        }
        int dir = 0;
        SOCKET sock = INVALID_SOCKET;
        bool need_wait = false;
        {
            std::lock_guard<std::mutex> lk(state_->resource_mu);
            if (state_->session == nullptr) {
                result.error = "session 已断开";
                return result;
            }
            ch = libssh2_channel_open_session(state_->session);
            if (ch != nullptr) break;
            const int rc = libssh2_session_last_errno(state_->session);
            if (rc != LIBSSH2_ERROR_EAGAIN) {
                char* msg = nullptr;
                libssh2_session_last_error(state_->session, &msg, nullptr, 0);
                result.error = std::string{"open channel failed: "} + (msg ? msg : "");
                return result;
            }
            dir = libssh2_session_block_directions(state_->session);
            sock = state_->sock;
            need_wait = true;
        }
        if (need_wait) wait_socket(sock, dir);
    }

    auto cleanup = [&]() {
        // 不论成功 / 失败 / 超时都关 + 释放 channel,避免泄露。
        // close + free 也按 lock-per-call,EAGAIN 短轮询。
        for (int phase = 0; phase < 2; ++phase) {
            while (true) {
                int rc = 0;
                int dir = 0;
                SOCKET sock = INVALID_SOCKET;
                bool retry = false;
                {
                    std::lock_guard<std::mutex> lk(state_->resource_mu);
                    if (state_->session == nullptr) return;
                    if (phase == 0) {
                        rc = libssh2_channel_close(ch);
                    } else {
                        rc = libssh2_channel_free(ch);
                        if (rc == 0) return;
                    }
                    if (rc == LIBSSH2_ERROR_EAGAIN) {
                        dir = libssh2_session_block_directions(state_->session);
                        sock = state_->sock;
                        retry = true;
                    }
                }
                if (!retry) break;
                wait_socket(sock, dir);
                if (Clock::now() >= deadline + std::chrono::seconds(2)) return;
            }
        }
    };

    // ---- Phase 2: exec ----
    // 注意:cleanup() 内部会自行 lock state_->resource_mu (line 1266),
    // 所以**绝不能在 lock 持有期间调用 cleanup()** —— std::mutex 不可重入,
    // 同线程递归 lock 会抛 std::system_error(device_or_resource_busy)
    // → terminate → abort (复现:远端服务器重启,libssh2_channel_exec 直接
    //   返回错误,命中下方 "exec failed" 分支)。
    // 模式:lock 内只设 error + bail_out 标志,跳出作用域后再 cleanup+return。
    const std::string cmd_str{command};
    while (true) {
        if (check_cancel() || check_timeout()) {
            result.error = result.timed_out ? "exec 超时" : "用户取消";
            cleanup();
            return result;
        }
        int rc = 0;
        int dir = 0;
        SOCKET sock = INVALID_SOCKET;
        bool exec_done = false;
        bool bail_out = false;
        {
            std::lock_guard<std::mutex> lk(state_->resource_mu);
            if (state_->session == nullptr) {
                result.error = "session 已断开";
                bail_out = true;
            } else {
                rc = libssh2_channel_exec(ch, cmd_str.c_str());
                if (rc == 0) {
                    exec_done = true;
                } else if (rc != LIBSSH2_ERROR_EAGAIN) {
                    char* msg = nullptr;
                    libssh2_session_last_error(state_->session, &msg, nullptr, 0);
                    result.error = std::string{"exec failed: "} + (msg ? msg : "");
                    bail_out = true;
                } else {
                    dir = libssh2_session_block_directions(state_->session);
                    sock = state_->sock;
                }
            }
        }
        if (bail_out) {
            cleanup();
            return result;
        }
        if (exec_done) break;
        wait_socket(sock, dir);
    }
    result.started = true;

    // ---- Phase 3: 写 stdin(可选)----
    if (!stdin_data.empty()) {
        std::size_t off = 0;
        while (off < stdin_data.size()) {
            if (check_cancel() || check_timeout()) {
                result.error = result.timed_out ? "stdin 写入超时" : "用户取消";
                cleanup();
                return result;
            }
            ssize_t w = 0;
            int dir = 0;
            SOCKET sock = INVALID_SOCKET;
            bool bail_out = false;
            {
                std::lock_guard<std::mutex> lk(state_->resource_mu);
                if (state_->session == nullptr) {
                    result.error = "stdin 写入时 session 断开";
                    bail_out = true;
                } else {
                    w = libssh2_channel_write(ch,
                        stdin_data.data() + off, stdin_data.size() - off);
                    if (w == LIBSSH2_ERROR_EAGAIN) {
                        dir = libssh2_session_block_directions(state_->session);
                        sock = state_->sock;
                    }
                }
            }
            // cleanup() 内部会自 lock resource_mu,必须在 lock 释放之后调用
            // (避免同线程递归 lock std::mutex)。详见 Phase 2 注释。
            if (bail_out) {
                cleanup();
                return result;
            }
            if (w > 0) {
                off += static_cast<std::size_t>(w);
                continue;
            }
            if (w == LIBSSH2_ERROR_EAGAIN) {
                wait_socket(sock, dir);
                continue;
            }
            // 其它错误 — 写失败但 channel 还活着,继续读输出再退出
            break;
        }
        // 写完一次性 EOF,通知远端 stdin 结束。
        while (true) {
            int rc = 0;
            int dir = 0;
            SOCKET sock = INVALID_SOCKET;
            {
                std::lock_guard<std::mutex> lk(state_->resource_mu);
                if (state_->session == nullptr) break;
                rc = libssh2_channel_send_eof(ch);
                if (rc == 0) break;
                if (rc != LIBSSH2_ERROR_EAGAIN) break;
                dir = libssh2_session_block_directions(state_->session);
                sock = state_->sock;
            }
            wait_socket(sock, dir);
            if (Clock::now() >= deadline) break;
        }
    }

    // ---- Phase 4: 读 stdout + stderr ----
    char buf[4096];
    bool got_eof = false;
    while (true) {
        if (check_cancel() || check_timeout()) {
            result.error = result.timed_out ? "读取超时" : "用户取消";
            cleanup();
            return result;
        }

        ssize_t n_out = 0;
        ssize_t n_err = 0;
        int dir = 0;
        SOCKET sock = INVALID_SOCKET;
        bool bail_out = false;
        {
            std::lock_guard<std::mutex> lk(state_->resource_mu);
            if (state_->session == nullptr) {
                result.error = "读取时 session 断开";
                bail_out = true;
            } else {
                // libssh2_channel_read_ex(stream_id=0) → stdout
                n_out = libssh2_channel_read_ex(ch, 0, buf, sizeof(buf));
                // 抓 dir 之前先尝试 stderr stream(id=SSH_EXTENDED_DATA_STDERR=1)
                // 不要把 EAGAIN 误报成 EOF
                // 用一个 stack buffer + on_stderr 回调; 失败的话只是这一轮没数据
                if (n_out == LIBSSH2_ERROR_EAGAIN) {
                    // stdout EAGAIN,试 stderr
                    char ebuf[4096];
                    n_err = libssh2_channel_read_ex(ch,
                        SSH_EXTENDED_DATA_STDERR, ebuf, sizeof(ebuf));
                    if (n_err > 0) {
                        if (on_stderr) on_stderr(std::string_view{ebuf,
                            static_cast<std::size_t>(n_err)});
                    }
                    if (n_err == LIBSSH2_ERROR_EAGAIN) {
                        if (libssh2_channel_eof(ch) == 1) {
                            got_eof = true;
                        } else {
                            dir = libssh2_session_block_directions(state_->session);
                            sock = state_->sock;
                        }
                    }
                }
            }
        }
        // cleanup() 内部会自 lock resource_mu,必须在 lock 释放之后调用
        // (避免同线程递归 lock std::mutex)。详见 Phase 2 注释。
        if (bail_out) {
            cleanup();
            return result;
        }

        if (n_out > 0) {
            if (on_stdout) on_stdout(std::string_view{buf,
                static_cast<std::size_t>(n_out)});
            continue;
        }
        if (got_eof) break;
        if (n_out == 0) {
            // libssh2_channel_read returned 0 → EOF on this stream
            // 仍要把 stderr 抽干净
            char ebuf[4096];
            ssize_t en = 0;
            do {
                {
                    std::lock_guard<std::mutex> lk(state_->resource_mu);
                    if (state_->session == nullptr) break;
                    en = libssh2_channel_read_ex(ch,
                        SSH_EXTENDED_DATA_STDERR, ebuf, sizeof(ebuf));
                }
                if (en > 0 && on_stderr) {
                    on_stderr(std::string_view{ebuf,
                        static_cast<std::size_t>(en)});
                }
            } while (en > 0);
            break;
        }
        if (n_out == LIBSSH2_ERROR_EAGAIN) {
            wait_socket(sock, dir);
            continue;
        }
        // 其它负值 — 错误,跳出读循环去拿 exit code
        break;
    }

    // ---- Phase 5: 等 channel close 后取 exit code ----
    while (true) {
        if (check_timeout()) {
            // 超时也尽量拿 exit code,先不强制返回
            break;
        }
        int rc = 0;
        int dir = 0;
        SOCKET sock = INVALID_SOCKET;
        {
            std::lock_guard<std::mutex> lk(state_->resource_mu);
            if (state_->session == nullptr) break;
            rc = libssh2_channel_close(ch);
            if (rc == 0) break;
            if (rc != LIBSSH2_ERROR_EAGAIN) break;
            dir = libssh2_session_block_directions(state_->session);
            sock = state_->sock;
        }
        wait_socket(sock, dir);
    }
    {
        std::lock_guard<std::mutex> lk(state_->resource_mu);
        if (state_->session != nullptr) {
            result.exit_code = libssh2_channel_get_exit_status(ch);
            libssh2_channel_free(ch);
        }
    }
    return result;
#else
    (void)command; (void)stdin_data;
    (void)on_stdout; (void)on_stderr;
    (void)timeout_sec; (void)should_cancel;
    result.error = "libssh2 未编译进 jtcli (stub build)";
    return result;
#endif
}

bool SshSession::pack_download(const std::string& remote_path,
                                 const std::string& local_path,
                                 ProgressCallback on_progress) {
    if (!state_) return false;
#if defined(JTCLI_HAVE_LIBSSH2)
    // 副 transport — tar 流可能 GB 级,跟主连接物理隔离避免饿主 reader/
    // sftp_list/run_command。
    if (!ensure_secondary_transport(*state_)) return false;

    // 路径单引号转义(同 quick-delete 那条 rm -rf 路径)兜底空格 / 特殊字符。
    std::string escaped = "'";
    for (char ch : remote_path) {
        if (ch == '\'') escaped += "'\\''";
        else escaped += ch;
    }
    escaped += "'";

    // tar -C 切到 parent 让归档里只包含 leaf 名,不带绝对路径前缀。
    // parent 计算:remote_path 的最后一个 / 之前部分;根目录或无 / 的情况
    // 走 / 兜底。
    std::string parent = "/";
    std::string leaf = remote_path;
    {
        const auto slash = remote_path.find_last_of('/');
        if (slash == 0) {
            parent = "/";
            leaf = remote_path.substr(1);
        } else if (slash != std::string::npos) {
            parent = remote_path.substr(0, slash);
            leaf = remote_path.substr(slash + 1);
        }
    }
    std::string esc_parent = "'";
    for (char ch : parent) {
        if (ch == '\'') esc_parent += "'\\''";
        else esc_parent += ch;
    }
    esc_parent += "'";
    std::string esc_leaf = "'";
    for (char ch : leaf) {
        if (ch == '\'') esc_leaf += "'\\''";
        else esc_leaf += ch;
    }
    esc_leaf += "'";

    const std::string cmd = "tar -C " + esc_parent + " -czf - " + esc_leaf;

    // 打开本地文件准备写。fopen_local 走 _wfopen 兼容 Windows 中文路径。
    FILE* fp = fopen_local(local_path, "wb");
    if (fp == nullptr) return false;

    LIBSSH2_CHANNEL* ch = nullptr;

    // ---- Phase 1: open channel on secondary transport ----
    while (true) {
        int dir = 0;
        SOCKET sock = INVALID_SOCKET;
        bool need_wait = false;
        {
            std::lock_guard<std::mutex> lk(state_->t_resource_mu);
            if (state_->t_session == nullptr) {
                std::fclose(fp);
                return false;
            }
            ch = libssh2_channel_open_session(state_->t_session);
            if (ch != nullptr) break;
            const int rc = libssh2_session_last_errno(state_->t_session);
            if (rc != LIBSSH2_ERROR_EAGAIN) {
                std::fclose(fp);
                return false;
            }
            dir = libssh2_session_block_directions(state_->t_session);
            sock = state_->t_sock;
            need_wait = true;
        }
        if (need_wait) wait_socket(sock, dir);
    }

    // ---- Phase 2: exec ----
    while (true) {
        int rc;
        int dir = 0;
        SOCKET sock = INVALID_SOCKET;
        {
            std::lock_guard<std::mutex> lk(state_->t_resource_mu);
            if (state_->t_session == nullptr) {
                libssh2_channel_free(ch);
                std::fclose(fp);
                return false;
            }
            rc = libssh2_channel_exec(ch, cmd.c_str());
            if (rc == 0) break;
            if (rc != LIBSSH2_ERROR_EAGAIN) {
                libssh2_channel_free(ch);
                std::fclose(fp);
                return false;
            }
            dir = libssh2_session_block_directions(state_->t_session);
            sock = state_->t_sock;
        }
        wait_socket(sock, dir);
    }

    // ---- Phase 3: stream stdout into local file ----
    char buf[16384];
    std::uint64_t total_written = 0;
    bool failed = false;
    while (!state_->stop.load()) {
        ssize_t n;
        int dir = 0;
        SOCKET sock = INVALID_SOCKET;
        {
            std::lock_guard<std::mutex> lk(state_->t_resource_mu);
            if (state_->t_session == nullptr) { failed = true; break; }
            n = libssh2_channel_read(ch, buf, sizeof(buf));
            if (n == LIBSSH2_ERROR_EAGAIN) {
                dir = libssh2_session_block_directions(state_->t_session);
                sock = state_->t_sock;
            }
        }
        if (n > 0) {
            const std::size_t w = std::fwrite(
                buf, 1, static_cast<std::size_t>(n), fp);
            if (w != static_cast<std::size_t>(n)) { failed = true; break; }
            total_written += static_cast<std::uint64_t>(n);
            if (on_progress) on_progress(total_written, 0);
            continue;
        }
        if (n == 0) break;  // EOF — tar 完成
        if (n == LIBSSH2_ERROR_EAGAIN) {
            wait_socket(sock, dir);
            continue;
        }
        // 其它负数 = error
        failed = true;
        break;
    }

    // ---- Phase 4: close + free ----
    while (true) {
        int rc;
        int dir = 0;
        SOCKET sock = INVALID_SOCKET;
        {
            std::lock_guard<std::mutex> lk(state_->t_resource_mu);
            if (state_->t_session == nullptr) break;
            rc = libssh2_channel_close(ch);
            if (rc == LIBSSH2_ERROR_EAGAIN) {
                dir = libssh2_session_block_directions(state_->t_session);
                sock = state_->t_sock;
            }
        }
        if (rc != LIBSSH2_ERROR_EAGAIN) break;
        wait_socket(sock, dir);
    }
    {
        std::lock_guard<std::mutex> lk(state_->t_resource_mu);
        if (ch != nullptr) libssh2_channel_free(ch);
    }
    std::fclose(fp);
    return !failed;
#else
    (void)remote_path;
    (void)local_path;
    (void)on_progress;
    return false;
#endif
}

std::optional<std::string> SshSession::sftp_read_file(
        const std::string& remote_path, std::size_t max_size) {
    if (!state_) return std::nullopt;
#if defined(JTCLI_HAVE_LIBSSH2)
    auto sftp_op = acquire_main_sftp_op(*state_);
    if (!sftp_op.owns_lock()) return std::nullopt;

    LIBSSH2_SFTP_HANDLE* h = nullptr;

    // ---- open ----
    while (true) {
        int dir = 0;
        SOCKET sock = INVALID_SOCKET;
        {
            std::lock_guard<std::mutex> lk(state_->resource_mu);
            if (state_->session == nullptr || state_->sftp == nullptr) return std::nullopt;
            h = libssh2_sftp_open_ex(
                state_->sftp, remote_path.c_str(),
                static_cast<unsigned int>(remote_path.size()),
                LIBSSH2_FXF_READ, 0,
                LIBSSH2_SFTP_OPENFILE);
            if (h != nullptr) break;
            const int rc = libssh2_session_last_errno(state_->session);
            if (rc != LIBSSH2_ERROR_EAGAIN) return std::nullopt;
            dir = libssh2_session_block_directions(state_->session);
            sock = state_->sock;
        }
        wait_socket(sock, dir);
    }

    // ---- read loop ----
    std::string out;
    char buf[16384];
    bool failed = false;
    while (true) {
        ssize_t n;
        int dir = 0;
        SOCKET sock = INVALID_SOCKET;
        {
            std::lock_guard<std::mutex> lk(state_->resource_mu);
            if (state_->session == nullptr) { failed = true; break; }
            n = libssh2_sftp_read(h, buf, sizeof(buf));
            if (n == LIBSSH2_ERROR_EAGAIN) {
                dir = libssh2_session_block_directions(state_->session);
                sock = state_->sock;
            }
        }
        if (n > 0) {
            if (out.size() + static_cast<std::size_t>(n) > max_size) {
                failed = true;  // 超过 max_size 上限,放弃
                break;
            }
            out.append(buf, static_cast<std::size_t>(n));
            continue;
        }
        if (n == 0) break;  // EOF
        if (n == LIBSSH2_ERROR_EAGAIN) {
            wait_socket(sock, dir);
            continue;
        }
        failed = true;
        break;
    }

    // ---- close ----
    while (true) {
        int rc;
        int dir = 0;
        SOCKET sock = INVALID_SOCKET;
        {
            std::lock_guard<std::mutex> lk(state_->resource_mu);
            if (state_->session == nullptr) break;
            rc = libssh2_sftp_close_handle(h);
            if (rc == LIBSSH2_ERROR_EAGAIN) {
                dir = libssh2_session_block_directions(state_->session);
                sock = state_->sock;
            }
        }
        if (rc != LIBSSH2_ERROR_EAGAIN) break;
        wait_socket(sock, dir);
    }
    if (failed) return std::nullopt;
    return out;
#else
    (void)remote_path;
    (void)max_size;
    return std::nullopt;
#endif
}

bool SshSession::sftp_write_file(const std::string& remote_path,
                                   const std::string& content) {
    if (!state_) return false;
#if defined(JTCLI_HAVE_LIBSSH2)
    // 先取原 mode 保留 — 必须在 acquire_main_sftp_op 之前调,sftp_get_mode
    // 自己要拿 sftp_op_mu (非 recursive),嵌套到本函数已持锁的区间内会
    // EDEADLK,std::mutex::lock throw std::system_error,EditorState
    // save_async 的 worker 线程没 catch 直接 terminate (见 logs/
    // jtcli-2026-05-15 crash @ 02:24:25)。失败 fallback 0644。
    unsigned int mode = 0644u;
    if (auto m = sftp_get_mode(remote_path)) mode = *m;

    auto sftp_op = acquire_main_sftp_op(*state_);
    if (!sftp_op.owns_lock()) return false;

    LIBSSH2_SFTP_HANDLE* h = nullptr;

    // ---- open WRITE | CREATE | TRUNC ----
    while (true) {
        int dir = 0;
        SOCKET sock = INVALID_SOCKET;
        {
            std::lock_guard<std::mutex> lk(state_->resource_mu);
            if (state_->session == nullptr || state_->sftp == nullptr) return false;
            h = libssh2_sftp_open_ex(
                state_->sftp, remote_path.c_str(),
                static_cast<unsigned int>(remote_path.size()),
                LIBSSH2_FXF_WRITE | LIBSSH2_FXF_CREAT | LIBSSH2_FXF_TRUNC,
                static_cast<long>(mode),
                LIBSSH2_SFTP_OPENFILE);
            if (h != nullptr) break;
            const int rc = libssh2_session_last_errno(state_->session);
            if (rc != LIBSSH2_ERROR_EAGAIN) return false;
            dir = libssh2_session_block_directions(state_->session);
            sock = state_->sock;
        }
        wait_socket(sock, dir);
    }

    // ---- write loop ----
    bool failed = false;
    std::size_t written = 0;
    while (written < content.size()) {
        ssize_t n;
        int dir = 0;
        SOCKET sock = INVALID_SOCKET;
        const std::size_t remaining = content.size() - written;
        const std::size_t chunk = remaining < 16384 ? remaining : 16384;
        {
            std::lock_guard<std::mutex> lk(state_->resource_mu);
            if (state_->session == nullptr) { failed = true; break; }
            n = libssh2_sftp_write(h, content.data() + written, chunk);
            if (n == LIBSSH2_ERROR_EAGAIN) {
                dir = libssh2_session_block_directions(state_->session);
                sock = state_->sock;
            }
        }
        if (n > 0) {
            written += static_cast<std::size_t>(n);
            continue;
        }
        if (n == LIBSSH2_ERROR_EAGAIN || n == 0) {
            wait_socket(sock, dir);
            continue;
        }
        failed = true;
        break;
    }

    // ---- close ----
    while (true) {
        int rc;
        int dir = 0;
        SOCKET sock = INVALID_SOCKET;
        {
            std::lock_guard<std::mutex> lk(state_->resource_mu);
            if (state_->session == nullptr) break;
            rc = libssh2_sftp_close_handle(h);
            if (rc == LIBSSH2_ERROR_EAGAIN) {
                dir = libssh2_session_block_directions(state_->session);
                sock = state_->sock;
            }
        }
        if (rc != LIBSSH2_ERROR_EAGAIN) break;
        wait_socket(sock, dir);
    }
    return !failed;
#else
    (void)remote_path;
    (void)content;
    return false;
#endif
}

std::vector<SftpEntry> SshSession::sftp_list(const std::string& path) {
    std::vector<SftpEntry> out;
    if (!state_) return out;
#if defined(JTCLI_HAVE_LIBSSH2)
    // Lock-per-call (§3.14). FileBrowser 切目录 / 首次加载会同步调本函数,
    // 整段持锁会让 transfer worker 在传输期间被饿死(切目录能等 1s+)。
    // sftp_op 是 SFTP 状态机互斥(opendir/readdir/closedir 整段),跟
    // resource_mu 的 libssh2 物理调用粒度互斥独立 — 见 acquire_main_sftp_op。
    auto sftp_op = acquire_main_sftp_op(*state_);
    if (!sftp_op.owns_lock()) return out;

    // ---- opendir ----
    LIBSSH2_SFTP_HANDLE* dh = nullptr;
    while (true) {
        int dir = 0;
        SOCKET sock = INVALID_SOCKET;
        {
            std::lock_guard<std::mutex> lk(state_->resource_mu);
            if (state_->session == nullptr || state_->sftp == nullptr) return out;
            dh = libssh2_sftp_opendir(state_->sftp, path.c_str());
            if (dh != nullptr) break;
            // EAGAIN 走 session-level errno;sftp_last_error 是 LIBSSH2_FX_*
            // 协议码,EAGAIN 时为 0,会让我们误退出。
            const int rc = libssh2_session_last_errno(state_->session);
            if (rc != LIBSSH2_ERROR_EAGAIN) return out;
            dir = libssh2_session_block_directions(state_->session);
            sock = state_->sock;
        }
        wait_socket(sock, dir);
    }

    // ---- readdir loop ----
    char name_buf[512];
    char long_buf[512];
    while (true) {
        int rc;
        LIBSSH2_SFTP_ATTRIBUTES attrs{};
        int dir = 0;
        SOCKET sock = INVALID_SOCKET;
        {
            std::lock_guard<std::mutex> lk(state_->resource_mu);
            if (state_->session == nullptr) break;
            rc = libssh2_sftp_readdir_ex(
                dh, name_buf, sizeof(name_buf),
                long_buf, sizeof(long_buf), &attrs);
            if (rc == LIBSSH2_ERROR_EAGAIN) {
                dir = libssh2_session_block_directions(state_->session);
                sock = state_->sock;
            }
        }
        if (rc == 0) break;
        if (rc < 0) {
            if (rc == LIBSSH2_ERROR_EAGAIN) {
                wait_socket(sock, dir);
                continue;
            }
            break;
        }
        // rc > 0 = name length. "." 滤掉,".." 保留给 FileBrowser 渲染 up 行。
        std::string name(name_buf, static_cast<std::size_t>(rc));
        if (name == ".") continue;

        SftpEntry e;
        e.name = std::move(name);
        if (attrs.flags & LIBSSH2_SFTP_ATTR_PERMISSIONS) {
            e.permissions = static_cast<std::uint32_t>(attrs.permissions);
            e.is_directory = LIBSSH2_SFTP_S_ISDIR(attrs.permissions);
        }
        if (attrs.flags & LIBSSH2_SFTP_ATTR_SIZE) {
            e.size = static_cast<std::uint64_t>(attrs.filesize);
        }
        if (attrs.flags & LIBSSH2_SFTP_ATTR_ACMODTIME) {
            e.mtime = static_cast<std::uint64_t>(attrs.mtime);
        }
        if (attrs.flags & LIBSSH2_SFTP_ATTR_UIDGID) {
            e.uid = static_cast<std::uint32_t>(attrs.uid);
            e.gid = static_cast<std::uint32_t>(attrs.gid);
        }
        out.push_back(std::move(e));
    }

    // ---- closedir ----
    while (true) {
        int rc;
        int dir = 0;
        SOCKET sock = INVALID_SOCKET;
        {
            std::lock_guard<std::mutex> lk(state_->resource_mu);
            if (state_->session == nullptr) break;
            rc = libssh2_sftp_closedir(dh);
            if (rc == LIBSSH2_ERROR_EAGAIN) {
                dir = libssh2_session_block_directions(state_->session);
                sock = state_->sock;
            }
        }
        if (rc != LIBSSH2_ERROR_EAGAIN) break;
        wait_socket(sock, dir);
    }
#else
    (void)path;
#endif
    return out;
}

std::string SshSession::sftp_realpath(const std::string& rel) {
    if (!state_) return {};
#if defined(JTCLI_HAVE_LIBSSH2)
    auto sftp_op = acquire_main_sftp_op(*state_);
    if (!sftp_op.owns_lock()) return {};

    char buf[1024];
    int n = -1;
    while (true) {
        int dir = 0;
        SOCKET sock = INVALID_SOCKET;
        {
            std::lock_guard<std::mutex> lk(state_->resource_mu);
            if (state_->session == nullptr || state_->sftp == nullptr) return {};
            n = libssh2_sftp_realpath(
                state_->sftp, rel.c_str(), buf, sizeof(buf));
            if (n >= 0) break;
            if (n != LIBSSH2_ERROR_EAGAIN) return {};
            dir = libssh2_session_block_directions(state_->session);
            sock = state_->sock;
        }
        wait_socket(sock, dir);
    }
    return std::string(buf, static_cast<std::size_t>(n));
#else
    (void)rel;
    return {};
#endif
}

bool SshSession::sftp_mkdir(const std::string& path, long mode) {
    if (!state_) return false;
#if defined(JTCLI_HAVE_LIBSSH2)
    auto sftp_op = acquire_main_sftp_op(*state_);
    if (!sftp_op.owns_lock()) return false;

    while (true) {
        int rc;
        int dir = 0;
        SOCKET sock = INVALID_SOCKET;
        {
            std::lock_guard<std::mutex> lk(state_->resource_mu);
            if (state_->session == nullptr || state_->sftp == nullptr) return false;
            rc = libssh2_sftp_mkdir_ex(
                state_->sftp,
                path.c_str(),
                static_cast<unsigned int>(path.size()),
                mode);
            if (rc == 0) return true;
            if (rc != LIBSSH2_ERROR_EAGAIN) return false;
            dir = libssh2_session_block_directions(state_->session);
            sock = state_->sock;
        }
        wait_socket(sock, dir);
    }
#else
    (void)path;
    (void)mode;
    return false;
#endif
}

bool SshSession::sftp_rename(const std::string& from, const std::string& to) {
    if (!state_) return false;
#if defined(JTCLI_HAVE_LIBSSH2)
    auto sftp_op = acquire_main_sftp_op(*state_);
    if (!sftp_op.owns_lock()) return false;

    while (true) {
        int rc;
        int dir = 0;
        SOCKET sock = INVALID_SOCKET;
        {
            std::lock_guard<std::mutex> lk(state_->resource_mu);
            if (state_->session == nullptr || state_->sftp == nullptr) return false;
            rc = libssh2_sftp_rename_ex(
                state_->sftp,
                from.c_str(),
                static_cast<unsigned int>(from.size()),
                to.c_str(),
                static_cast<unsigned int>(to.size()),
                LIBSSH2_SFTP_RENAME_OVERWRITE
                    | LIBSSH2_SFTP_RENAME_ATOMIC
                    | LIBSSH2_SFTP_RENAME_NATIVE);
            if (rc == 0) return true;
            if (rc != LIBSSH2_ERROR_EAGAIN) return false;
            dir = libssh2_session_block_directions(state_->session);
            sock = state_->sock;
        }
        wait_socket(sock, dir);
    }
#else
    (void)from;
    (void)to;
    return false;
#endif
}

bool SshSession::sftp_unlink(const std::string& path) {
    if (!state_) return false;
#if defined(JTCLI_HAVE_LIBSSH2)
    auto sftp_op = acquire_main_sftp_op(*state_);
    if (!sftp_op.owns_lock()) return false;

    while (true) {
        int rc;
        int dir = 0;
        SOCKET sock = INVALID_SOCKET;
        {
            std::lock_guard<std::mutex> lk(state_->resource_mu);
            if (state_->session == nullptr || state_->sftp == nullptr) return false;
            rc = libssh2_sftp_unlink_ex(
                state_->sftp,
                path.c_str(),
                static_cast<unsigned int>(path.size()));
            if (rc == 0) return true;
            if (rc != LIBSSH2_ERROR_EAGAIN) return false;
            dir = libssh2_session_block_directions(state_->session);
            sock = state_->sock;
        }
        wait_socket(sock, dir);
    }
#else
    (void)path;
    return false;
#endif
}

bool SshSession::sftp_rmdir(const std::string& path) {
    if (!state_) return false;
#if defined(JTCLI_HAVE_LIBSSH2)
    auto sftp_op = acquire_main_sftp_op(*state_);
    if (!sftp_op.owns_lock()) return false;

    while (true) {
        int rc;
        int dir = 0;
        SOCKET sock = INVALID_SOCKET;
        {
            std::lock_guard<std::mutex> lk(state_->resource_mu);
            if (state_->session == nullptr || state_->sftp == nullptr) return false;
            rc = libssh2_sftp_rmdir_ex(
                state_->sftp,
                path.c_str(),
                static_cast<unsigned int>(path.size()));
            if (rc == 0) return true;
            if (rc != LIBSSH2_ERROR_EAGAIN) return false;
            dir = libssh2_session_block_directions(state_->session);
            sock = state_->sock;
        }
        wait_socket(sock, dir);
    }
#else
    (void)path;
    return false;
#endif
}

std::optional<unsigned int> SshSession::sftp_get_mode(const std::string& path) {
    if (!state_) return std::nullopt;
#if defined(JTCLI_HAVE_LIBSSH2)
    auto sftp_op = acquire_main_sftp_op(*state_);
    if (!sftp_op.owns_lock()) return std::nullopt;

    LIBSSH2_SFTP_ATTRIBUTES attrs{};
    while (true) {
        int rc;
        int dir = 0;
        SOCKET sock = INVALID_SOCKET;
        {
            std::lock_guard<std::mutex> lk(state_->resource_mu);
            if (state_->session == nullptr || state_->sftp == nullptr) return std::nullopt;
            rc = libssh2_sftp_stat_ex(
                state_->sftp, path.c_str(),
                static_cast<unsigned int>(path.size()),
                LIBSSH2_SFTP_STAT, &attrs);
            if (rc == 0) {
                if ((attrs.flags & LIBSSH2_SFTP_ATTR_PERMISSIONS) == 0) {
                    return std::nullopt;
                }
                return static_cast<unsigned int>(attrs.permissions & 07777u);
            }
            if (rc != LIBSSH2_ERROR_EAGAIN) return std::nullopt;
            dir = libssh2_session_block_directions(state_->session);
            sock = state_->sock;
        }
        wait_socket(sock, dir);
    }
#else
    (void)path;
    return std::nullopt;
#endif
}

bool SshSession::sftp_path_exists(const std::string& path) {
    if (!state_) return false;
#if defined(JTCLI_HAVE_LIBSSH2)
    auto sftp_op = acquire_main_sftp_op(*state_);
    if (!sftp_op.owns_lock()) return false;

    LIBSSH2_SFTP_ATTRIBUTES attrs{};
    while (true) {
        int rc;
        int dir = 0;
        SOCKET sock = INVALID_SOCKET;
        {
            std::lock_guard<std::mutex> lk(state_->resource_mu);
            if (state_->session == nullptr || state_->sftp == nullptr) return false;
            rc = libssh2_sftp_stat_ex(
                state_->sftp, path.c_str(),
                static_cast<unsigned int>(path.size()),
                LIBSSH2_SFTP_STAT, &attrs);
            if (rc == 0) return true;
            if (rc != LIBSSH2_ERROR_EAGAIN) return false;
            dir = libssh2_session_block_directions(state_->session);
            sock = state_->sock;
        }
        wait_socket(sock, dir);
    }
#else
    (void)path;
    return false;
#endif
}

bool SshSession::sftp_chmod(const std::string& path, unsigned int mode) {
    if (!state_) return false;
#if defined(JTCLI_HAVE_LIBSSH2)
    auto sftp_op = acquire_main_sftp_op(*state_);
    if (!sftp_op.owns_lock()) return false;

    LIBSSH2_SFTP_ATTRIBUTES attrs{};
    attrs.flags = LIBSSH2_SFTP_ATTR_PERMISSIONS;
    // libssh2 接受 POSIX mode bits 的低 12 位 (0777 + setuid/gid/sticky),
    // 高位它会自己 mask;调用方传 0644 / 0755 这种就行。
    attrs.permissions = mode;

    while (true) {
        int rc;
        int dir = 0;
        SOCKET sock = INVALID_SOCKET;
        {
            std::lock_guard<std::mutex> lk(state_->resource_mu);
            if (state_->session == nullptr || state_->sftp == nullptr) return false;
            rc = libssh2_sftp_stat_ex(
                state_->sftp, path.c_str(),
                static_cast<unsigned int>(path.size()),
                LIBSSH2_SFTP_SETSTAT, &attrs);
            if (rc == 0) return true;
            if (rc != LIBSSH2_ERROR_EAGAIN) return false;
            dir = libssh2_session_block_directions(state_->session);
            sock = state_->sock;
        }
        wait_socket(sock, dir);
    }
#else
    (void)path;
    (void)mode;
    return false;
#endif
}

// CRITICAL pattern for transfer loops: hold resource_mu ONLY during each
// libssh2 call; release it during the EAGAIN sleep. Otherwise the reader
// thread (also gated on resource_mu) can't drain incoming SSH packets,
// and SFTP STATUS acks for our writes never get processed → libssh2's
// internal write buffer fills after the first chunk and every subsequent
// sftp_write returns EAGAIN forever. Symptom: 32K transferred (one
// chunk) then 0% forever, UI frozen because every other SFTP call
// (FileBrowser nav, RemoteMonitor poll) is waiting on the same mutex.
//
// Releasing between calls also lets concurrent UI navigation interleave
// at chunk boundaries — directory clicks aren't starved during a multi-
// MB transfer.

bool SshSession::sftp_download(const std::string& remote_path,
                                 const std::string& local_path,
                                 ProgressCallback on_progress) {
    if (!state_) return false;
#if defined(JTCLI_HAVE_LIBSSH2)
    // 副 transport — 整个 download 流程跟主连接物理隔离。
    if (!ensure_secondary_transport(*state_)) return false;

    LIBSSH2_SFTP_HANDLE* h = nullptr;
    std::uint64_t total = 0;

    // ---- Phase 1: open remote handle + stat (走副锁) ----
    while (true) {
        int dir = 0;
        SOCKET sock = INVALID_SOCKET;
        {
            std::lock_guard<std::mutex> lk(state_->t_resource_mu);
            if (state_->t_session == nullptr || state_->t_sftp == nullptr) return false;
            h = libssh2_sftp_open(state_->t_sftp, remote_path.c_str(),
                                  LIBSSH2_FXF_READ, 0);
            if (h != nullptr) break;
            const int rc = libssh2_session_last_errno(state_->t_session);
            if (rc != LIBSSH2_ERROR_EAGAIN) return false;
            dir = libssh2_session_block_directions(state_->t_session);
            sock = state_->t_sock;
        }
        wait_socket(sock, dir);
    }
    // fstat 必须走 EAGAIN 循环 — 裸调一次会拿到上次 sftp op 的残留 attrs,
    // 在多次 open 串行场景下严重失真(详见 sftp_open_read 处长注释)。
    while (true) {
        int dir = 0;
        SOCKET sock = INVALID_SOCKET;
        bool done = false;
        {
            std::lock_guard<std::mutex> lk(state_->t_resource_mu);
            if (state_->t_session == nullptr) {
                done = true;
            } else {
                LIBSSH2_SFTP_ATTRIBUTES attrs{};
                const int rc = libssh2_sftp_fstat_ex(h, &attrs, /*setstat=*/0);
                if (rc == 0) {
                    if (attrs.flags & LIBSSH2_SFTP_ATTR_SIZE) total = attrs.filesize;
                    done = true;
                } else if (rc != LIBSSH2_ERROR_EAGAIN) {
                    done = true;  // 失败 — total 保持 0,进度条按未知大小走
                } else {
                    dir = libssh2_session_block_directions(state_->t_session);
                    sock = state_->t_sock;
                }
            }
        }
        if (done) break;
        wait_socket(sock, dir);
    }

    // fopen_local 走 _wfopen 兼容 Windows 中文路径。
    std::FILE* fp = fopen_local(local_path, "wb");
    if (fp == nullptr) {
        std::lock_guard<std::mutex> lk(state_->t_resource_mu);
        if (state_->t_session) libssh2_sftp_close_handle(h);
        return false;
    }

    // ---- Phase 2: chunked read loop ----
    constexpr std::size_t kChunk = 16U * 1024U;
    char buf[kChunk];
    std::uint64_t transferred = 0;
    bool ok = true;
    while (true) {
        ssize_t n;
        int dir = 0;
        SOCKET sock = INVALID_SOCKET;
        {
            std::lock_guard<std::mutex> lk(state_->t_resource_mu);
            if (state_->t_session == nullptr) { ok = false; break; }
            n = libssh2_sftp_read(h, buf, sizeof(buf));
            if (n == LIBSSH2_ERROR_EAGAIN) {
                dir = libssh2_session_block_directions(state_->t_session);
                sock = state_->t_sock;
            }
        }
        if (n == LIBSSH2_ERROR_EAGAIN) {
            wait_socket(sock, dir);
            continue;
        }
        if (n == 0) break;
        if (n < 0) { ok = false; break; }
        if (std::fwrite(buf, 1, static_cast<std::size_t>(n), fp)
            != static_cast<std::size_t>(n)) {
            ok = false;
            break;
        }
        transferred += static_cast<std::uint64_t>(n);
        if (on_progress) on_progress(transferred, total);
    }
    std::fclose(fp);

    // ---- Phase 3: close handle ----
    while (true) {
        int rc;
        int dir = 0;
        SOCKET sock = INVALID_SOCKET;
        {
            std::lock_guard<std::mutex> lk(state_->t_resource_mu);
            if (state_->t_session == nullptr || h == nullptr) break;
            rc = libssh2_sftp_close_handle(h);
            if (rc == LIBSSH2_ERROR_EAGAIN) {
                dir = libssh2_session_block_directions(state_->t_session);
                sock = state_->t_sock;
            }
        }
        if (rc != LIBSSH2_ERROR_EAGAIN) break;
        wait_socket(sock, dir);
    }
    return ok;
#else
    (void)remote_path;
    (void)local_path;
    (void)on_progress;
    return false;
#endif
}

bool SshSession::sftp_upload(const std::string& local_path,
                               const std::string& remote_path,
                               ProgressCallback on_progress) {
    if (!state_) return false;
#if defined(JTCLI_HAVE_LIBSSH2)
    LOG_INFO(std::string{"sftp_upload: open local "} + local_path);
    // fopen_local 走 _wfopen 兼容 Windows 中文路径 — std::fopen 默认 ANSI
    // 代码页(GBK)解析 UTF-8 字节会失败,典型崩点是文件名含中文。
    std::FILE* fp = fopen_local(local_path, "rb");
    if (fp == nullptr) {
        LOG_ERROR(std::string{"sftp_upload: fopen failed for "} + local_path);
        return false;
    }

    // Local file size for progress total.
    std::fseek(fp, 0, SEEK_END);
    const long size_l = std::ftell(fp);
    std::fseek(fp, 0, SEEK_SET);
    const std::uint64_t total = (size_l > 0)
        ? static_cast<std::uint64_t>(size_l) : 0ULL;

    {
        char tbuf[64];
        std::snprintf(tbuf, sizeof(tbuf),
                      "sftp_upload: total=%llu",
                      static_cast<unsigned long long>(total));
        LOG_INFO(tbuf);
    }

    // 副 transport lazy connect。失败直接 fail (不 fallback 主连接 — 那
    // 样会回到饥饿问题)。整个 upload 流程从这里起全走 t_resource_mu /
    // t_session / t_sftp / t_sock,跟主连接的 reader / run_command /
    // sftp_list 完全脱钩。
    if (!ensure_secondary_transport(*state_)) {
        LOG_ERROR("sftp_upload: ensure_secondary_transport failed");
        std::fclose(fp);
        return false;
    }

    // ---- Phase 1: open remote handle (lock-per-call,走副锁) ----
    LIBSSH2_SFTP_HANDLE* h = nullptr;
    while (true) {
        int dir = 0;
        SOCKET sock = INVALID_SOCKET;
        {
            std::lock_guard<std::mutex> lk(state_->t_resource_mu);
            if (state_->t_session == nullptr || state_->t_sftp == nullptr) {
                std::fclose(fp);
                return false;
            }
            h = libssh2_sftp_open(state_->t_sftp, remote_path.c_str(),
                                  LIBSSH2_FXF_WRITE | LIBSSH2_FXF_CREAT
                                      | LIBSSH2_FXF_TRUNC,
                                  LIBSSH2_SFTP_S_IRUSR | LIBSSH2_SFTP_S_IWUSR
                                      | LIBSSH2_SFTP_S_IRGRP
                                      | LIBSSH2_SFTP_S_IROTH);
            if (h != nullptr) break;
            const int rc = libssh2_session_last_errno(state_->t_session);
            if (rc != LIBSSH2_ERROR_EAGAIN) {
                char buf[64];
                std::snprintf(buf, sizeof(buf),
                              "sftp_upload: open failed rc=%d", rc);
                LOG_ERROR(buf);
                std::fclose(fp);
                return false;
            }
            dir = libssh2_session_block_directions(state_->t_session);
            sock = state_->t_sock;
        }
        wait_socket(sock, dir);
    }
    LOG_INFO("sftp_upload: remote handle open, entering chunk loop");

    // ---- Phase 2: chunked write loop ----
    // 16K chunks — matches openssh sftp client default。注:走副 transport
    // 之后,worker 持锁再密都不影响主 session,因此这里不用刻意 yield。
    constexpr std::size_t kChunk = 16U * 1024U;
    char buf[kChunk];
    std::uint64_t transferred = 0;
    bool ok = true;
    int eagain_streak = 0;
    while (true) {
        const std::size_t n_read = std::fread(buf, 1, sizeof(buf), fp);
        if (n_read == 0) {
            if (std::ferror(fp)) ok = false;
            break;
        }
        const char* p = buf;
        std::size_t remaining = n_read;
        while (remaining > 0) {
            ssize_t n_written;
            int dir = 0;
            SOCKET sock = INVALID_SOCKET;
            {
                std::lock_guard<std::mutex> lk(state_->t_resource_mu);
                if (state_->t_session == nullptr) { ok = false; break; }
                n_written = libssh2_sftp_write(h, p, remaining);
                if (n_written == LIBSSH2_ERROR_EAGAIN || n_written == 0) {
                    dir = libssh2_session_block_directions(state_->t_session);
                    sock = state_->t_sock;
                }
            }
            if (n_written == LIBSSH2_ERROR_EAGAIN || n_written == 0) {
                ++eagain_streak;
                if ((eagain_streak % 100) == 1) {
                    char ebuf[96];
                    std::snprintf(ebuf, sizeof(ebuf),
                                  "sftp_write EAGAIN streak=%d transferred=%llu dir=%d",
                                  eagain_streak,
                                  static_cast<unsigned long long>(transferred),
                                  dir);
                    LOG_INFO(ebuf);
                }
                wait_socket(sock, dir);
                continue;
            }
            eagain_streak = 0;
            if (n_written < 0) {
                char ebuf[64];
                std::snprintf(ebuf, sizeof(ebuf),
                              "sftp_write error rc=%lld",
                              static_cast<long long>(n_written));
                LOG_ERROR(ebuf);
                ok = false;
                break;
            }
            p += n_written;
            remaining -= static_cast<std::size_t>(n_written);
            transferred += static_cast<std::uint64_t>(n_written);
            if (on_progress) on_progress(transferred, total);
        }
        if (!ok) break;
    }
    std::fclose(fp);
    {
        char tbuf[96];
        std::snprintf(tbuf, sizeof(tbuf),
                      "sftp_upload: chunk loop done ok=%d transferred=%llu",
                      ok ? 1 : 0,
                      static_cast<unsigned long long>(transferred));
        LOG_INFO(tbuf);
    }

    // ---- Phase 3: close handle ----
    while (true) {
        int rc;
        int dir = 0;
        SOCKET sock = INVALID_SOCKET;
        {
            std::lock_guard<std::mutex> lk(state_->t_resource_mu);
            if (state_->t_session == nullptr || h == nullptr) break;
            rc = libssh2_sftp_close_handle(h);
            if (rc == LIBSSH2_ERROR_EAGAIN) {
                dir = libssh2_session_block_directions(state_->t_session);
                sock = state_->t_sock;
            }
        }
        if (rc != LIBSSH2_ERROR_EAGAIN) break;
        wait_socket(sock, dir);
    }
    return ok;
#else
    (void)local_path;
    (void)remote_path;
    (void)on_progress;
    return false;
#endif
}

jtui::Signal<>& SshSession::on_state_changed() noexcept {
    return state_->on_state_changed;
}

// ============== SftpReadHandle (B1 chunk-level read API) ==============
//
// 工厂方法 + 类实现。走副 transport,跟 sftp_download 同 t_resource_mu / t_session /
// t_sftp / t_sock。Phase 1 open + stat 拿 size,Phase 2 用户驱动逐 chunk read,
// Phase 3 析构 close。

std::unique_ptr<SftpReadHandle>
SshSession::sftp_open_read(const std::string& path) {
    if (!state_) return nullptr;
#if defined(JTCLI_HAVE_LIBSSH2)
    if (!ensure_secondary_transport(*state_)) return nullptr;

    LIBSSH2_SFTP_HANDLE* h = nullptr;
    while (true) {
        int dir = 0;
        SOCKET sock = INVALID_SOCKET;
        {
            std::lock_guard<std::mutex> lk(state_->t_resource_mu);
            if (state_->t_session == nullptr || state_->t_sftp == nullptr) {
                return nullptr;
            }
            h = libssh2_sftp_open(state_->t_sftp, path.c_str(),
                                  LIBSSH2_FXF_READ, 0);
            if (h != nullptr) break;
            const int rc = libssh2_session_last_errno(state_->t_session);
            if (rc != LIBSSH2_ERROR_EAGAIN) return nullptr;
            dir = libssh2_session_block_directions(state_->t_session);
            sock = state_->t_sock;
        }
        wait_socket(sock, dir);
    }

    // sftp_fstat 必须走 EAGAIN 循环。曾认为"open 成功后 fstat 几乎不会
    // block"裸调一次,结果踩坑:fstat 第一次返 EAGAIN 被当成失败,服务端
    // 真正回的 ATTRS 包仍留在管道里;下一次 sftp_open + fstat 立刻拿到的
    // 是上一次残留的 attrs(典型场景:用户先拖 A 文件取消、再拖 B 文件,
    // B 拿到的 size 是 A 的)。Stream::Stat 把这个错 size 报给 Explorer,
    // Explorer 写到该 size 就截断,造成"下载不完整"。
    std::uint64_t total = 0;
    while (true) {
        int dir = 0;
        SOCKET sock = INVALID_SOCKET;
        bool done = false;
        {
            std::lock_guard<std::mutex> lk(state_->t_resource_mu);
            if (state_->t_session == nullptr) {
                done = true;
            } else {
                LIBSSH2_SFTP_ATTRIBUTES attrs{};
                const int rc = libssh2_sftp_fstat_ex(h, &attrs, /*setstat=*/0);
                if (rc == 0) {
                    if (attrs.flags & LIBSSH2_SFTP_ATTR_SIZE) {
                        total = attrs.filesize;
                    }
                    done = true;
                } else if (rc != LIBSSH2_ERROR_EAGAIN) {
                    // 真失败 — total 保持 0,上层兜底(Stat 报 cbSize=0,
                    // Explorer 走 Read 到 EOF)。
                    done = true;
                } else {
                    dir = libssh2_session_block_directions(state_->t_session);
                    sock = state_->t_sock;
                }
            }
        }
        if (done) break;
        wait_socket(sock, dir);
    }
    return std::unique_ptr<SftpReadHandle>(
        new SftpReadHandle(state_, h, total));
#else
    (void)path;
    return nullptr;
#endif
}

SftpReadHandle::SftpReadHandle(std::shared_ptr<SshSession::State> state,
                                 void* h, std::uint64_t size) noexcept
    : state_(std::move(state)), h_(h), size_(size) {}

SftpReadHandle::~SftpReadHandle() {
#if defined(JTCLI_HAVE_LIBSSH2)
    if (!state_ || h_ == nullptr) return;
    auto* h = static_cast<LIBSSH2_SFTP_HANDLE*>(h_);
    while (true) {
        int rc;
        int dir = 0;
        SOCKET sock = INVALID_SOCKET;
        {
            std::lock_guard<std::mutex> lk(state_->t_resource_mu);
            // Session 已析构过 / teardown_secondary 已跑过 → t_sftp 为
            // nullptr,libssh2_sftp_shutdown 已收掉所有 handle,这里再 close
            // 是 double-free。跳过即可。
            if (state_->t_sftp == nullptr || state_->t_session == nullptr) {
                h_ = nullptr;
                return;
            }
            rc = libssh2_sftp_close_handle(h);
            if (rc == 0) {
                h_ = nullptr;
                return;
            }
            if (rc != LIBSSH2_ERROR_EAGAIN) {
                // close 失败也不能继续持有 handle 引用 — libssh2 已经
                // 标记该 handle 无效,持着不放反而内存泄漏。
                h_ = nullptr;
                return;
            }
            dir = libssh2_session_block_directions(state_->t_session);
            sock = state_->t_sock;
        }
        wait_socket(sock, dir);
    }
#endif
}

std::int64_t SftpReadHandle::read(void* buf, std::size_t cap) {
    if (cap == 0) return 0;
    if (buf == nullptr || h_ == nullptr || !state_) return -1;
#if defined(JTCLI_HAVE_LIBSSH2)
    auto* h = static_cast<LIBSSH2_SFTP_HANDLE*>(h_);
    while (true) {
        ssize_t n;
        int dir = 0;
        SOCKET sock = INVALID_SOCKET;
        {
            std::lock_guard<std::mutex> lk(state_->t_resource_mu);
            if (state_->t_session == nullptr) return -1;
            n = libssh2_sftp_read(h, static_cast<char*>(buf), cap);
            if (n == LIBSSH2_ERROR_EAGAIN) {
                dir = libssh2_session_block_directions(state_->t_session);
                sock = state_->t_sock;
            }
        }
        if (n == LIBSSH2_ERROR_EAGAIN) {
            wait_socket(sock, dir);
            continue;
        }
        if (n < 0) return -1;
        return static_cast<std::int64_t>(n);  // n == 0 → EOF
    }
#else
    (void)buf;
    (void)cap;
    return -1;
#endif
}

}  // namespace jtcli
