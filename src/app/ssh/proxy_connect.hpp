#pragma once

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
using SOCKET = int;
#ifndef INVALID_SOCKET
#define INVALID_SOCKET (-1)
#endif
#endif

#include <string>

namespace jtcli::detail {

// 通过 SOCKS5 (RFC 1928) 代理建立到 target_host:target_port 的 TCP 隧道。
//   - user / password 空 → 走 no-auth (METHOD=0x00)
//   - user / password 非空 → 走 RFC 1929 username/password (METHOD=0x02)
//   - ATYP 固定走 0x03 (domain name), 服务端做 DNS,避免客户端漏 IPv6 等情况
//
// 成功返回 blocking 模式的 SOCKET, 可直接交给 libssh2_session_handshake。
// 调用方负责后续 enable_socket_keepalive 与 set_blocking(0) (若 libssh2 需要)。
// 失败返回 INVALID_SOCKET, 通过 *err (可空) 输出原因字符串供日志/UI 用。
//
// 内部 select() 等可读, 默认 15 秒超时, 避免代理卡死。
[[nodiscard]] SOCKET connect_via_socks5(
    const std::string& proxy_host, int proxy_port,
    const std::string& target_host, int target_port,
    const std::string& user, const std::string& password,
    std::string* err = nullptr);

// 通过 HTTP CONNECT (RFC 7230 §5.3) 建立 TCP 隧道。
//   - user / password 非空 → 加 Proxy-Authorization: Basic <base64(user:pwd)>
//   - 收到 2xx (尤其 200 Connection Established) 即视为成功
//
// 同款返回约定 (成功 socket / 失败 INVALID_SOCKET + err)。
[[nodiscard]] SOCKET connect_via_http_connect(
    const std::string& proxy_host, int proxy_port,
    const std::string& target_host, int target_port,
    const std::string& user, const std::string& password,
    std::string* err = nullptr);

}  // namespace jtcli::detail
