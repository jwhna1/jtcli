#pragma once

#include <optional>
#include <string>

// 前置声明,不把 libssh2.h 拖进头文件 — 让 widgets / dialog state 这些
// 不需要直接调 libssh2 的 TU 不必间接引入 windows.h / winsock2.h。
typedef struct _LIBSSH2_SESSION LIBSSH2_SESSION;

namespace jtcli {

// 已握手 session 上提取的服务器主机指纹。compute() 后既给 UI 显示用
// (sha256_b64 / md5_hex / key_type),也给 check / add 当输入(libssh2 用
// raw key_blob 比对,显示用是衍生信息)。
//
// sha256_b64: OpenSSH 风格 base64 (不带尾部 padding =),例:
//             "ZJDxQJ9k...kY7g"。前端展示时再前缀 "SHA256: " 即可。
// md5_hex   : 小写 hex + ":" 分隔,例: "4f:1a:8c:...:be"。前端前缀 "MD5: "。
// key_type  : SSH key 类型字符串,例: "ssh-ed25519" / "ssh-rsa" /
//             "ecdsa-sha2-nistp256"。直接展示。
// key_blob  : 原始 hostkey bytes,libssh2_knownhost_* 比对/写库时需要。
//             session 释放后仍然安全(已经拷贝过)。
// libssh2_key_type: LIBSSH2_HOSTKEY_TYPE_* 整数,内部 add() 用于 typemask。
struct HostKeyInfo {
    std::string sha256_b64;
    std::string md5_hex;
    std::string key_type;
    std::string key_blob;
    int libssh2_key_type {0};
};

// 三态 + 失败兜底。Failure 表示 libssh2 内部错误或文件 IO 异常,跟
// MISMATCH 不同(后者是真有条目但指纹不一样,前者纯粹没法判断)。
enum class HostKeyCheckResult {
    Match,
    NotFound,
    Mismatch,
    Failure,
};

class KnownHosts {
public:
    // 从握手好的 session 提取 hostkey + 计算两个 fingerprint。session 必须
    // 已 libssh2_session_handshake 成功(否则 hostkey 还没 negotiate 出来)。
    // 失败返回 nullopt(libssh2 异常 / hostkey 缺失)。
    [[nodiscard]] static std::optional<HostKeyInfo> compute(
        LIBSSH2_SESSION* sess);

    // 比对 (host:port, info) 与 <exe>/config/known_hosts 已有条目。
    // sess 仅给 libssh2_knownhost_init 当上下文用(libssh2 内部用 session
    // 的 allocator),不需要保持 connected。
    //
    // existing_sha256_b64: out, MISMATCH 时填入已有条目的 SHA256 指纹,供
    // UI 对比展示;Match/NotFound/Failure 不写。可以传 nullptr 忽略。
    [[nodiscard]] static HostKeyCheckResult check(
        LIBSSH2_SESSION* sess,
        const std::string& host, int port,
        const HostKeyInfo& info,
        std::string* existing_sha256_b64 = nullptr);

    // 写一条新指纹进 known_hosts(MISMATCH 场景会先删旧再写,所以"接受新
    // 指纹"也走这一个 API)。文件不存在会创建,父目录不存在会 mkdir。
    // 成功返回 true。失败原因可能是磁盘只读 / 文件权限 / libssh2 异常。
    [[nodiscard]] static bool add(
        LIBSSH2_SESSION* sess,
        const std::string& host, int port,
        const HostKeyInfo& info);

    KnownHosts() = delete;
};

}  // namespace jtcli
