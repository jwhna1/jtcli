#pragma once

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "app/connection_store.hpp"
#include "app/ssh/sftp_entry.hpp"
#include "jtui/jtui.hpp"

namespace jtcli {

enum class SshState {
    Idle,
    Connecting,
    Connected,
    Failed,
};

// Failed 状态下的失败分类 — 给上层(ReconnectPlaceholder / 自动弹密码窗 /
// i18n)用。每一个 publish(SshState::Failed, ...) 都要标一个 kind,这样
// 用户看到的提示就能跟随 locale,不再是裸的英文 libssh2 错误串。
//
// 设计取向:把"网络层 / 协议层 / 认证层 / 通道层 / 运行时"分开,粒度
// 够让 UI 区分场景(比如 AuthFailed 配合 Password 才弹密码窗,DnsFailed
// 直接提示主机名拼错)。详细 libssh2 raw message 走 error_detail()。
enum class SshErrorKind {
    Ok,                       // 不在 Failed 状态
    DnsFailed,
    SocketFailed,
    ConnectFailed,
    LibsshInitFailed,
    HandshakeFailed,
    HostKeyComputeFailed,
    HostKeyUserRejected,
    HostKeyTimeout,
    HostKeySaveFailed,
    AuthFailed,
    ChannelOpenFailed,
    PtyRequestFailed,
    ShellStartFailed,
    ChannelReadError,
    StubBuild,
    // 代理握手失败 — SOCKS5/HTTP CONNECT 协议层错误。detail() 携带具体原因
    // (REP=N / proxy 拒绝 / 认证失败 等)。
    ProxyHandshakeFailed,
    Unknown,
};

// Per-tab SSH session. One instance per OpenedSessions tab, lifetime tied
// to the tab — constructor kicks off the handshake on a worker thread,
// destructor tears down (sets stop flag, closes channel/session/socket).
//
// Internal state lives in a std::shared_ptr<State> that the constructor
// hands to its worker / reader threads. The threads are detached but
// hold their own State refs, so the State outlives this object — even
// if the SshSession is destroyed mid-handshake the worker can finish
// cleanly without UAF on member fields. The only cost: a State object
// can persist a few extra ms after ~SshSession returns (until the
// thread's poll loop notices `stop`).
//
// Bytes received from the channel route into a caller-supplied callback
// (the owning Session passes a lambda that calls TerminalState::append).
// State transitions emit on_state_changed() — Session subscribes to
// start/stop its RemoteMonitor.
class SshSession {
public:
    using BytesCallback = std::function<void(std::string)>;

    SshSession(jtui::Application& app,
               const Connection& conn,
               BytesCallback on_bytes);
    ~SshSession();

    SshSession(const SshSession&) = delete;
    SshSession& operator=(const SshSession&) = delete;

    [[nodiscard]] SshState state() const noexcept;
    // 用户可见的本地化错误描述 — 按 error_kind() + 现场上下文(host/port)装
    // 配,locale 切换后下一次 paint 即生效。
    [[nodiscard]] std::string error_message() const;
    // 失败分类。Failed 状态时有效;其它状态返回 Ok。UI 用来挑模板字 + 决
    // 定是否触发"AuthFailed 自动弹密码窗"等流程。
    [[nodiscard]] SshErrorKind error_kind() const noexcept;
    // 原始 libssh2 / 系统 errno 文本 — 给 diagnostic 用,Reconnect 占位区
    // 在用户语言描述下面 muted 色显示,方便排错。Ok 时为空。
    [[nodiscard]] std::string error_detail() const;
    [[nodiscard]] const std::string& current_id() const noexcept;

    // Send raw bytes to the remote shell (typed keystrokes, etc.). Safe to
    // call from the UI thread; serialised via a mutex inside. No-op when
    // not Connected.
    void write(std::string_view data);

    // Notify the remote PTY of a new logical size (cells, not pixels).
    // No-op when not Connected.
    void request_pty_size(int cols, int rows);

    // One-shot exec on a fresh channel. See header comment in the .cpp.
    [[nodiscard]] std::string run_command(std::string_view cmd);

    // 部署引擎用 — 比 run_command 更细粒度的 exec:
    //   - stdout/stderr 分别走独立回调(libssh2 extended data stream id 1)
    //   - 可选 stdin 注入(给 mysql 设密码这种场景用,避免命令本身携带密码)
    //   - wall-clock 超时(libssh2 没原生 timeout)
    //   - 取得 exit code (libssh2_channel_get_exit_status)
    //   - 可中断:should_cancel 回调返回 true 时立即关 channel
    //
    // 同步阻塞,worker thread 调用。回调在调用线程触发。
    // 跟其它 lock-per-call 路径(RemoteMonitor.run_command / sftp_*)共享
    // resource_mu — 部署期间的命令短促,不会饿其它路径。
    using StreamCallback = std::function<void(std::string_view)>;
    using CancelPredicate = std::function<bool()>;
    struct ExecResult {
        bool started {false};   // channel open + exec 是否成功(false 时 exit_code 无意义)
        int exit_code {-1};     // -1 表示没拿到(channel 异常关闭 / 超时)
        bool timed_out {false}; // wall-clock 超过 timeout_sec
        bool canceled {false};  // should_cancel 返回 true
        std::string error;      // started=false 时的诊断信息
    };
    [[nodiscard]] ExecResult exec_command_streaming(
        std::string_view command,
        std::string_view stdin_data,
        StreamCallback on_stdout,
        StreamCallback on_stderr,
        int timeout_sec,
        CancelPredicate should_cancel);

    // SFTP directory listing for `path`. Lazily inits the SFTP subsystem on
    // first call (cached in State::sftp until disconnect). Returns an empty
    // vector when not Connected, when libssh2 is not linked (stub build),
    // or on libssh2 errors. Synchronous; serialised under the same
    // resource_mu as other session ops, so a long readdir briefly blocks
    // the channel reader.
    [[nodiscard]] std::vector<SftpEntry> sftp_list(const std::string& path);

    // Resolves an SFTP path (e.g. ".", "~", relative) to its absolute form
    // via libssh2_sftp_realpath. Used by FileBrowser to default to the
    // user's home directory on first connect. Returns empty string on any
    // failure (caller should fall back to "/").
    [[nodiscard]] std::string sftp_realpath(const std::string& rel);

    // Create a directory at `path` with POSIX `mode` (default 0755 →
    // rwxr-xr-x, matching coreutils mkdir's default). Returns true on
    // success; false on any error (including parent missing, permission
    // denied, name already exists). Same locking discipline as the other
    // SFTP helpers — synchronous, serialised under resource_mu, so a slow
    // remote briefly blocks the channel reader.
    [[nodiscard]] bool sftp_mkdir(const std::string& path, long mode = 0755);

    // Rename `from` to `to`. POSIX-style: works for both files and dirs,
    // fails atomically if `to` already exists (libssh2 default flags).
    // Returns true on success.
    [[nodiscard]] bool sftp_rename(const std::string& from, const std::string& to);

    // 删除单个文件(libssh2_sftp_unlink_ex)。失败返回 false:权限不够 /
    // 路径不存在 / 是目录(用 sftp_rmdir 而不是 unlink)。
    [[nodiscard]] bool sftp_unlink(const std::string& path);

    // 删除空目录(libssh2_sftp_rmdir_ex)。非空目录会失败 — 调用方需要
    // 自己递归 (TODO: SshSession 加 recursive sftp_rm_rf 或者上层 walk)。
    [[nodiscard]] bool sftp_rmdir(const std::string& path);

    // chmod (libssh2_sftp_setstat with PERMISSIONS bit)。mode 取 POSIX 低 12
    // 位 (0777 + setuid/gid/sticky),0755 / 0644 这种调用即可。失败原因
    // 一般是权限不够。
    [[nodiscard]] bool sftp_chmod(const std::string& path, unsigned int mode);

    // 取目标路径 mode (低 12 位)。失败 / 路径不存在返回 std::nullopt。
    // 给权限对话框初值用。
    [[nodiscard]] std::optional<unsigned int> sftp_get_mode(const std::string& path);

    // 远端路径是否存在(文件 / 目录都算)。libssh2_sftp_stat 成功返回 true;
    // 任何失败(LIBSSH2_FX_NO_SUCH_FILE / 权限 / 网络抖动)统一返回 false。
    // 设计意图是"fail-open":批量上传冲突检测里返回 false 等于"按不存在处理,
    // 直接上传",对用户最不打扰;真有覆盖风险时 sftp_upload 自身的写句柄会
    // 接管(LIBSSH2_FXF_TRUNC 语义),不会数据错乱。
    [[nodiscard]] bool sftp_path_exists(const std::string& path);

    // Stream `remote_path` from the server to `local_path` on disk. Calls
    // `on_progress(transferred, total)` after each chunk so a UI can
    // render a progress bar; total may be 0 if the remote stat doesn't
    // expose a size. Returns true on success. Synchronous — meant to be
    // run from a worker thread by the caller.
    using ProgressCallback = std::function<void(std::uint64_t /*transferred*/,
                                                  std::uint64_t /*total*/)>;
    [[nodiscard]] bool sftp_download(const std::string& remote_path,
                                       const std::string& local_path,
                                       ProgressCallback on_progress);

    // Mirror of sftp_download for the other direction. `on_progress`
    // total is the local file's size (queried before the loop). Returns
    // true on success.
    [[nodiscard]] bool sftp_upload(const std::string& local_path,
                                     const std::string& remote_path,
                                     ProgressCallback on_progress);

    // 「打包传输」: 远端 tar czf - <path> 流式写本地 .tar.gz 文件,目录 +
    // 单文件都支持(tar 自身支持)。走副 transport 跟主连接物理隔离,期间
    // 终端 / 监控 / 文件浏览器不被饿。total 未知传 0,progress_cb 仅报
    // transferred 字节累计;同步,worker thread 调用。失败返回 false。
    [[nodiscard]] bool pack_download(const std::string& remote_path,
                                       const std::string& local_path,
                                       ProgressCallback on_progress);

    // 把远端文件整段读到内存 (in-app 编辑器用)。max_size 兜底过大文件
    // 不打 OOM(默认 8MB,源代码 / 配置文件够用)。失败 / 超大返回 nullopt。
    // 走主 transport 主连接,适合编辑器场景(小文件,快速一次性读)。
    [[nodiscard]] std::optional<std::string> sftp_read_file(
            const std::string& remote_path,
            std::size_t max_size = 8u * 1024u * 1024u);

    // 整段写回远端 (sftp_open WRITE | TRUNC | CREATE,模式保留原文件 mode
    // 由 stat 取出,失败 fallback 0644)。in-app 编辑器保存。
    [[nodiscard]] bool sftp_write_file(const std::string& remote_path,
                                         const std::string& content);

    // Per-instance signal — fires after every state transition (Connecting
    // → Connected, → Failed, → Idle on disconnect). Subscribers run on the
    // UI thread.
    [[nodiscard]] jtui::Signal<>& on_state_changed() noexcept;

    // 打开远端文件准备 chunk 读。返回 unique_ptr<SftpReadHandle> 让调用方
    // 持有句柄做 byte-level 拉取(OLE 拖出下载的 IStream::Read 走这里 —
    // shell 拉多少我们拉多少,真正延迟拉取不预下载到 temp)。失败返 nullptr。
    // 走副 transport (跟 sftp_upload / sftp_download 同 t_resource_mu),
    // 服从 §3.16 物理隔离主连接。
    [[nodiscard]] std::unique_ptr<class SftpReadHandle>
    sftp_open_read(const std::string& path);

    // Defined in the .cpp — public so the worker / reader free functions
    // can name the type. All actual fields stay opaque to external callers.
    struct State;

private:
    std::shared_ptr<State> state_;
};

// 远端 SFTP 文件读句柄。SshSession::sftp_open_read 工厂返回,持 shared_ptr
// 给 State 让 reader 跨 Session 析构存活(detached worker / OLE shell 线程
// 调用都可能在 Session 销毁后继续 read):
//
//   - State 内 t_session/t_sftp 被 SshSession::~SshSession 持 t_resource_mu
//     置 nullptr 后,read() 看到 nullptr 返 -1,不触碰悬空 LIBSSH2_SFTP_HANDLE
//   - ~SftpReadHandle 持 t_resource_mu,仅当 t_sftp 还活着才 libssh2_sftp_close_handle
//     (避免 double-close / use-after-free)
//
// chunk-level API:read(buf, cap) 一次返最多 cap 字节(可能 <cap,跟 fread
// 一致),0 = EOF,<0 = error。底层一次 libssh2_sftp_read 调用,EAGAIN 走
// wait_socket(锁外阻塞,避免饿死其它持锁者)。
class SftpReadHandle {
public:
    ~SftpReadHandle();
    SftpReadHandle(const SftpReadHandle&) = delete;
    SftpReadHandle& operator=(const SftpReadHandle&) = delete;
    SftpReadHandle(SftpReadHandle&&) = delete;
    SftpReadHandle& operator=(SftpReadHandle&&) = delete;

    [[nodiscard]] std::int64_t read(void* buf, std::size_t cap);
    [[nodiscard]] std::uint64_t size() const noexcept { return size_; }

private:
    friend class SshSession;
    // h 是 LIBSSH2_SFTP_HANDLE*,头文件不暴露 libssh2 类型 → void*。
    SftpReadHandle(std::shared_ptr<SshSession::State> state,
                    void* h, std::uint64_t size) noexcept;

    std::shared_ptr<SshSession::State> state_;
    void* h_ {nullptr};
    std::uint64_t size_ {0};
};

}  // namespace jtcli
