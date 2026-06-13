#include "app/ssh/known_hosts.hpp"

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <system_error>

#include "app/paths.hpp"

#if defined(JTCLI_HAVE_LIBSSH2)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <windows.h>
#include <libssh2.h>
#endif

namespace jtcli {

#if defined(JTCLI_HAVE_LIBSSH2)

namespace {

// OpenSSH 风格 base64: 标准 alphabet 但**不**带尾部 '=' padding。
// SHA256 32 bytes -> 44 chars 含 padding,去掉变 43 chars,跟 ssh-keygen
// -lf 的输出格式一致("SHA256:ZJDx...kY7g")。
std::string base64_encode_no_padding(const unsigned char* data, std::size_t len) {
    static constexpr char kAlphabet[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((len + 2) / 3) * 4);
    for (std::size_t i = 0; i < len; i += 3) {
        const unsigned int b0 = data[i];
        const unsigned int b1 = (i + 1 < len) ? data[i + 1] : 0;
        const unsigned int b2 = (i + 2 < len) ? data[i + 2] : 0;
        const unsigned int v = (b0 << 16) | (b1 << 8) | b2;
        out.push_back(kAlphabet[(v >> 18) & 0x3F]);
        out.push_back(kAlphabet[(v >> 12) & 0x3F]);
        if (i + 1 < len) out.push_back(kAlphabet[(v >> 6) & 0x3F]);
        if (i + 2 < len) out.push_back(kAlphabet[v & 0x3F]);
    }
    return out;
}

// MD5 -> "4f:1a:..." 风格。OpenSSH 旧 fingerprint 格式,某些用户习惯比对
// 这个(老资料 / 服务器配置文件里常见)。
std::string md5_hex_colons(const unsigned char* data, std::size_t len) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(len * 3);
    for (std::size_t i = 0; i < len; ++i) {
        if (i > 0) out.push_back(':');
        out.push_back(kHex[(data[i] >> 4) & 0xF]);
        out.push_back(kHex[data[i] & 0xF]);
    }
    return out;
}

// LIBSSH2_HOSTKEY_TYPE_* -> 显示字符串。跟 SSH 协议字面量一致。
const char* hostkey_type_name(int t) {
    switch (t) {
    case LIBSSH2_HOSTKEY_TYPE_RSA:       return "ssh-rsa";
    case LIBSSH2_HOSTKEY_TYPE_DSS:       return "ssh-dss";
    case LIBSSH2_HOSTKEY_TYPE_ECDSA_256: return "ecdsa-sha2-nistp256";
    case LIBSSH2_HOSTKEY_TYPE_ECDSA_384: return "ecdsa-sha2-nistp384";
    case LIBSSH2_HOSTKEY_TYPE_ECDSA_521: return "ecdsa-sha2-nistp521";
    case LIBSSH2_HOSTKEY_TYPE_ED25519:   return "ssh-ed25519";
    default:                             return "unknown";
    }
}

// LIBSSH2_HOSTKEY_TYPE_* -> LIBSSH2_KNOWNHOST_KEY_* (写入 known_hosts 时的
// typemask 一部分)。typemask = TYPE_PLAIN | KEYENC_RAW | KEY_<具体>。
int hostkey_type_to_known_flag(int t) {
    switch (t) {
    case LIBSSH2_HOSTKEY_TYPE_RSA:       return LIBSSH2_KNOWNHOST_KEY_SSHRSA;
    case LIBSSH2_HOSTKEY_TYPE_DSS:       return LIBSSH2_KNOWNHOST_KEY_SSHDSS;
    case LIBSSH2_HOSTKEY_TYPE_ECDSA_256: return LIBSSH2_KNOWNHOST_KEY_ECDSA_256;
    case LIBSSH2_HOSTKEY_TYPE_ECDSA_384: return LIBSSH2_KNOWNHOST_KEY_ECDSA_384;
    case LIBSSH2_HOSTKEY_TYPE_ECDSA_521: return LIBSSH2_KNOWNHOST_KEY_ECDSA_521;
    case LIBSSH2_HOSTKEY_TYPE_ED25519:   return LIBSSH2_KNOWNHOST_KEY_ED25519;
    default:                             return LIBSSH2_KNOWNHOST_KEY_UNKNOWN;
    }
}

// 拼 host string for libssh2_knownhost_addc。OpenSSH 习惯:22 端口写裸
// host,非 22 端口写 [host]:port (RFC 4251 的扩展)。libssh2_knownhost_checkp
// 会自动根据 port 参数匹配,但 add 时格式得我们自己拼。
std::string format_host_for_storage(const std::string& host, int port) {
    if (port == 22 || port <= 0) return host;
    std::string s;
    s.reserve(host.size() + 16);
    s.push_back('[');
    s.append(host);
    s.append("]:");
    s.append(std::to_string(port));
    return s;
}

// 算 raw key blob 的 fingerprint(SHA256 / MD5)。compute() 用 libssh2_
// hostkey_hash 拿 session 当前 hostkey 的 hash;但 check() 比对老条目
// 时,我们只有 raw key bytes 没有 session,所以不算 — UI 显示老条目指纹
// 时直接信任 known_hosts 里 add 的时刻已存好的指纹? 不,我们没存。
//
// 简化方案:check() MISMATCH 时,从 libssh2_knownhost_get 拿到老条目的
// raw key blob,我们这里**不**自己算 SHA256(libssh2 没暴露独立 hash API),
// 而是用 OpenSSL 之类。鉴于不想新增依赖,改方案:MISMATCH 弹窗只展示
// 「上次 SHA256 已变化」的提示语 + 本次 SHA256,不展示老指纹原文。同
// 类客户端(PuTTY)其实也是这样 — 只警告不对比。
//
// 这个 helper 留着空,以备将来真要算时再实现(可以引 OpenSSL 或自带
// 一个 256-line 的 SHA256 实现)。

}  // namespace

std::optional<HostKeyInfo> KnownHosts::compute(LIBSSH2_SESSION* sess) {
    if (sess == nullptr) return std::nullopt;

    std::size_t key_len = 0;
    int key_type = 0;
    const char* key = libssh2_session_hostkey(sess, &key_len, &key_type);
    if (key == nullptr || key_len == 0) return std::nullopt;

    const char* sha256_raw = libssh2_hostkey_hash(sess, LIBSSH2_HOSTKEY_HASH_SHA256);
    const char* md5_raw    = libssh2_hostkey_hash(sess, LIBSSH2_HOSTKEY_HASH_MD5);

    HostKeyInfo info;
    info.libssh2_key_type = key_type;
    info.key_type = hostkey_type_name(key_type);
    info.key_blob.assign(key, key_len);
    if (sha256_raw != nullptr) {
        info.sha256_b64 = base64_encode_no_padding(
            reinterpret_cast<const unsigned char*>(sha256_raw), 32);
    }
    if (md5_raw != nullptr) {
        info.md5_hex = md5_hex_colons(
            reinterpret_cast<const unsigned char*>(md5_raw), 16);
    }
    return info;
}

HostKeyCheckResult KnownHosts::check(LIBSSH2_SESSION* sess,
                                       const std::string& host, int port,
                                       const HostKeyInfo& info,
                                       std::string* existing_sha256_b64) {
    if (sess == nullptr || info.key_blob.empty()) return HostKeyCheckResult::Failure;

    LIBSSH2_KNOWNHOSTS* kh = libssh2_knownhost_init(sess);
    if (kh == nullptr) return HostKeyCheckResult::Failure;

    const std::string kh_path = known_hosts_path().string();

    // readfile 失败不致命:文件不存在 = 第一次连接,任何 host 都 NOTFOUND。
    libssh2_knownhost_readfile(kh, kh_path.c_str(),
                                LIBSSH2_KNOWNHOST_FILE_OPENSSH);

    const int typemask = LIBSSH2_KNOWNHOST_TYPE_PLAIN
                       | LIBSSH2_KNOWNHOST_KEYENC_RAW;

    libssh2_knownhost* match = nullptr;
    const int rc = libssh2_knownhost_checkp(
        kh, host.c_str(), port,
        info.key_blob.data(), info.key_blob.size(),
        typemask, &match);

    HostKeyCheckResult result = HostKeyCheckResult::Failure;
    switch (rc) {
    case LIBSSH2_KNOWNHOST_CHECK_MATCH:    result = HostKeyCheckResult::Match;    break;
    case LIBSSH2_KNOWNHOST_CHECK_NOTFOUND: result = HostKeyCheckResult::NotFound; break;
    case LIBSSH2_KNOWNHOST_CHECK_MISMATCH: result = HostKeyCheckResult::Mismatch; break;
    default:                                result = HostKeyCheckResult::Failure;  break;
    }

    // MISMATCH 时尝试给老条目的指纹 — libssh2 没暴露独立 SHA256 hash
    // API(只有 session 级 libssh2_hostkey_hash),要从 raw blob 自己算
    // 需要外引 OpenSSL/自带 sha256 impl。当前 v0:UI 只展示「上次指纹
    // 不同」的警告,不对比原文(同 PuTTY 行为)。existing_sha256_b64 保留
    // 接口位但暂留空,为将来加 sha256 做准备。
    if (existing_sha256_b64 != nullptr) existing_sha256_b64->clear();

    libssh2_knownhost_free(kh);
    return result;
}

bool KnownHosts::add(LIBSSH2_SESSION* sess,
                      const std::string& host, int port,
                      const HostKeyInfo& info) {
    if (sess == nullptr || info.key_blob.empty()) return false;

    // 父目录(<exe>/config)可能不存在 — 首次启动且用户从未保存过设置时。
    std::error_code ec;
    std::filesystem::create_directories(known_hosts_path().parent_path(), ec);

    LIBSSH2_KNOWNHOSTS* kh = libssh2_knownhost_init(sess);
    if (kh == nullptr) return false;

    const std::string kh_path = known_hosts_path().string();
    libssh2_knownhost_readfile(kh, kh_path.c_str(),
                                LIBSSH2_KNOWNHOST_FILE_OPENSSH);

    // MISMATCH 场景:先删除老条目(同 host:port,任意 keytype),再 add 新
    // 的。否则 OpenSSH 文件里会有两条冲突,libssh2_knownhost_checkp 下次
    // 还会报 MISMATCH。删除走 libssh2_knownhost_check + libssh2_knownhost_del
    // 配合。
    {
        const std::string storage_host = format_host_for_storage(host, port);
        // 尝试删除所有匹配 (host, port) 的条目。libssh2 没批量删,我们
        // 循环 check + del,直到 NOTFOUND/MATCH 都查不到为止。这里偷懒:
        // 只 del 一次（绝大多数 known_hosts 同 host:port 只一条;若有多
        // 条 — 多 keytype — 用户重装系统极少见,可后续优化）。
        libssh2_knownhost* old = nullptr;
        const int chk = libssh2_knownhost_checkp(
            kh, host.c_str(), port,
            info.key_blob.data(), info.key_blob.size(),
            LIBSSH2_KNOWNHOST_TYPE_PLAIN | LIBSSH2_KNOWNHOST_KEYENC_RAW,
            &old);
        if (chk == LIBSSH2_KNOWNHOST_CHECK_MISMATCH && old != nullptr) {
            libssh2_knownhost_del(kh, old);
        }
        // 即便上面是 NOTFOUND,我们也走 add 流程 — 共用代码路径。
        (void)storage_host;
    }

    const int typemask = LIBSSH2_KNOWNHOST_TYPE_PLAIN
                       | LIBSSH2_KNOWNHOST_KEYENC_RAW
                       | hostkey_type_to_known_flag(info.libssh2_key_type);

    const std::string storage_host = format_host_for_storage(host, port);
    const int rc = libssh2_knownhost_addc(
        kh, storage_host.c_str(), /*salt=*/nullptr,
        info.key_blob.data(), info.key_blob.size(),
        /*comment=*/nullptr, /*commentlen=*/0,
        typemask, /*store=*/nullptr);
    if (rc != 0) {
        libssh2_knownhost_free(kh);
        return false;
    }

    const int wrc = libssh2_knownhost_writefile(
        kh, kh_path.c_str(), LIBSSH2_KNOWNHOST_FILE_OPENSSH);
    libssh2_knownhost_free(kh);
    return wrc == 0;
}

#else  // !JTCLI_HAVE_LIBSSH2

// stub 模式: do_real_connect 自身已经直接 publish Failed,不会走到 hostkey
// 校验。这里留空壳让链接器满意即可。
std::optional<HostKeyInfo> KnownHosts::compute(LIBSSH2_SESSION*) {
    return std::nullopt;
}

HostKeyCheckResult KnownHosts::check(LIBSSH2_SESSION*,
                                       const std::string&, int,
                                       const HostKeyInfo&,
                                       std::string*) {
    return HostKeyCheckResult::Failure;
}

bool KnownHosts::add(LIBSSH2_SESSION*,
                      const std::string&, int,
                      const HostKeyInfo&) {
    return false;
}

#endif

}  // namespace jtcli
