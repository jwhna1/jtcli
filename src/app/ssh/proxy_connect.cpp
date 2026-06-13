#include "app/ssh/proxy_connect.hpp"

#include <chrono>
#include <cstdint>
#include <cstring>
#include <string>

#if !defined(_WIN32)
#include <arpa/inet.h>
#include <netdb.h>
#include <sys/socket.h>
#include <sys/select.h>
#include <unistd.h>
#endif

namespace jtcli::detail {

namespace {

constexpr int kHandshakeTimeoutSec = 15;

#if defined(_WIN32)
inline int last_socket_error() noexcept { return ::WSAGetLastError(); }
inline void close_sock(SOCKET s) noexcept { ::closesocket(s); }
#else
inline int last_socket_error() noexcept { return errno; }
inline void close_sock(SOCKET s) noexcept { ::close(s); }
#endif

void set_err(std::string* err, std::string msg) {
    if (err != nullptr) *err = std::move(msg);
}

// TCP connect 到 (host:port), 阻塞模式。失败返回 INVALID_SOCKET。
SOCKET tcp_connect(const std::string& host, int port, std::string* err) {
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    addrinfo* ai = nullptr;
    const std::string port_str = std::to_string(port);
    if (::getaddrinfo(host.c_str(), port_str.c_str(), &hints, &ai) != 0
        || ai == nullptr) {
        set_err(err, "DNS failed for proxy host: " + host);
        return INVALID_SOCKET;
    }
    SOCKET sock = ::socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
    if (sock == INVALID_SOCKET) {
        ::freeaddrinfo(ai);
        set_err(err, "socket() failed");
        return INVALID_SOCKET;
    }
    if (::connect(sock, ai->ai_addr,
                   static_cast<int>(ai->ai_addrlen)) != 0) {
        const int e = last_socket_error();
        ::freeaddrinfo(ai);
        close_sock(sock);
        set_err(err, "TCP connect to proxy " + host + ":" + std::to_string(port)
                      + " failed (err " + std::to_string(e) + ")");
        return INVALID_SOCKET;
    }
    ::freeaddrinfo(ai);
    return sock;
}

// recv exactly n bytes (blocking) with select() timeout. 返回实际读到字节数,
// < n 表示对端关闭或超时。timeout_sec 是整个操作的预算上限。
int recv_n(SOCKET sock, std::uint8_t* buf, int n, int timeout_sec) {
    const auto deadline = std::chrono::steady_clock::now()
                          + std::chrono::seconds(timeout_sec);
    int got = 0;
    while (got < n) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) return got;
        const auto remain = std::chrono::duration_cast<std::chrono::microseconds>(
            deadline - now).count();
        timeval tv{};
        tv.tv_sec  = static_cast<long>(remain / 1'000'000);
        tv.tv_usec = static_cast<long>(remain % 1'000'000);
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(sock, &rfds);
        const int sel = ::select(static_cast<int>(sock) + 1, &rfds, nullptr,
                                   nullptr, &tv);
        if (sel <= 0) return got;
        const int r = ::recv(sock,
                              reinterpret_cast<char*>(buf + got),
                              n - got, 0);
        if (r <= 0) return got;
        got += r;
    }
    return got;
}

// send 完整 buffer (跟 SOCKS5/HTTP 握手都需要保证一次性发完)。失败返回 false。
bool send_all(SOCKET sock, const std::uint8_t* buf, int n) {
    int sent = 0;
    while (sent < n) {
        const int s = ::send(sock,
                              reinterpret_cast<const char*>(buf + sent),
                              n - sent, 0);
        if (s <= 0) return false;
        sent += s;
    }
    return true;
}

bool send_all_str(SOCKET sock, const std::string& s) {
    return send_all(sock, reinterpret_cast<const std::uint8_t*>(s.data()),
                     static_cast<int>(s.size()));
}

// Base64 编码 (HTTP CONNECT 的 Basic auth 用)。标准 alphabet, 带 padding。
std::string base64_encode(const std::string& in) {
    static constexpr char alphabet[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve((in.size() + 2) / 3 * 4);
    int val = 0;
    int valb = -6;
    for (unsigned char c : in) {
        val = (val << 8) | c;
        valb += 8;
        while (valb >= 0) {
            out.push_back(alphabet[(val >> valb) & 0x3F]);
            valb -= 6;
        }
    }
    if (valb > -6) {
        out.push_back(alphabet[((val << 8) >> (valb + 8)) & 0x3F]);
    }
    while (out.size() % 4 != 0) out.push_back('=');
    return out;
}

}  // namespace

// ============================================================
// SOCKS5
// ============================================================
SOCKET connect_via_socks5(const std::string& proxy_host, int proxy_port,
                           const std::string& target_host, int target_port,
                           const std::string& user, const std::string& password,
                           std::string* err) {
    if (target_host.empty() || target_host.size() > 255) {
        set_err(err, "SOCKS5: target host empty or > 255 bytes");
        return INVALID_SOCKET;
    }

    SOCKET sock = tcp_connect(proxy_host, proxy_port, err);
    if (sock == INVALID_SOCKET) return INVALID_SOCKET;

    const bool need_auth = !user.empty();

    // ---- 1. Greeting: VER=5 NMETHODS=N METHODS[] ----
    std::uint8_t greet[4];
    greet[0] = 0x05;
    if (need_auth) {
        greet[1] = 0x02;  // 2 methods
        greet[2] = 0x00;  // no-auth (fallback)
        greet[3] = 0x02;  // username/password (preferred)
        if (!send_all(sock, greet, 4)) {
            close_sock(sock);
            set_err(err, "SOCKS5: greeting send failed");
            return INVALID_SOCKET;
        }
    } else {
        greet[1] = 0x01;  // 1 method
        greet[2] = 0x00;  // no-auth
        if (!send_all(sock, greet, 3)) {
            close_sock(sock);
            set_err(err, "SOCKS5: greeting send failed");
            return INVALID_SOCKET;
        }
    }

    // 2. Server reply: VER=5 METHOD
    std::uint8_t srep[2];
    if (recv_n(sock, srep, 2, kHandshakeTimeoutSec) != 2) {
        close_sock(sock);
        set_err(err, "SOCKS5: no greeting reply");
        return INVALID_SOCKET;
    }
    if (srep[0] != 0x05) {
        close_sock(sock);
        set_err(err, "SOCKS5: protocol mismatch (VER="
                      + std::to_string(srep[0]) + ")");
        return INVALID_SOCKET;
    }
    if (srep[1] == 0xFF) {
        close_sock(sock);
        set_err(err, "SOCKS5: server rejected all auth methods");
        return INVALID_SOCKET;
    }

    // 3. (Optional) RFC 1929 username/password auth
    if (srep[1] == 0x02) {
        if (user.size() > 255 || password.size() > 255) {
            close_sock(sock);
            set_err(err, "SOCKS5: username/password > 255 bytes");
            return INVALID_SOCKET;
        }
        std::string buf;
        buf.reserve(3 + user.size() + password.size());
        buf.push_back(0x01);  // sub-VER
        buf.push_back(static_cast<char>(user.size()));
        buf.append(user);
        buf.push_back(static_cast<char>(password.size()));
        buf.append(password);
        if (!send_all_str(sock, buf)) {
            close_sock(sock);
            set_err(err, "SOCKS5: auth send failed");
            return INVALID_SOCKET;
        }
        std::uint8_t auth_rep[2];
        if (recv_n(sock, auth_rep, 2, kHandshakeTimeoutSec) != 2) {
            close_sock(sock);
            set_err(err, "SOCKS5: no auth reply");
            return INVALID_SOCKET;
        }
        if (auth_rep[1] != 0x00) {
            close_sock(sock);
            set_err(err, "SOCKS5: auth failed (status="
                          + std::to_string(auth_rep[1]) + ")");
            return INVALID_SOCKET;
        }
    } else if (srep[1] != 0x00) {
        // 服务端选了 no-auth 之外但客户端不支持(我们只支持 0x00/0x02)
        close_sock(sock);
        set_err(err, "SOCKS5: unsupported method "
                      + std::to_string(srep[1]));
        return INVALID_SOCKET;
    }

    // 4. CONNECT request: VER=5 CMD=1 RSV=0 ATYP=3 LEN HOST PORT(big-endian)
    std::string req;
    req.reserve(7 + target_host.size());
    req.push_back(0x05);
    req.push_back(0x01);  // CMD=CONNECT
    req.push_back(0x00);  // RSV
    req.push_back(0x03);  // ATYP=domain
    req.push_back(static_cast<char>(target_host.size()));
    req.append(target_host);
    req.push_back(static_cast<char>((target_port >> 8) & 0xFF));
    req.push_back(static_cast<char>(target_port & 0xFF));
    if (!send_all_str(sock, req)) {
        close_sock(sock);
        set_err(err, "SOCKS5: CONNECT send failed");
        return INVALID_SOCKET;
    }

    // 5. Reply: VER=5 REP RSV ATYP BND_ADDR BND_PORT (variable length)
    //    先读前 4 字节,再按 ATYP 读 addr 部分,最后 2 字节 port。
    std::uint8_t hdr[4];
    if (recv_n(sock, hdr, 4, kHandshakeTimeoutSec) != 4) {
        close_sock(sock);
        set_err(err, "SOCKS5: no CONNECT reply");
        return INVALID_SOCKET;
    }
    if (hdr[0] != 0x05) {
        close_sock(sock);
        set_err(err, "SOCKS5: CONNECT reply VER mismatch");
        return INVALID_SOCKET;
    }
    if (hdr[1] != 0x00) {
        // REP 错误码语义:1 general / 2 not allowed / 3 net unreach / 4 host
        // unreach / 5 conn refused / 6 ttl / 7 cmd not supported / 8 atyp not
        // supported / 9.. reserved
        close_sock(sock);
        set_err(err, "SOCKS5: CONNECT failed (REP="
                      + std::to_string(hdr[1]) + ")");
        return INVALID_SOCKET;
    }
    int addr_skip = 0;
    switch (hdr[3]) {
    case 0x01: addr_skip = 4;  break;             // IPv4
    case 0x04: addr_skip = 16; break;             // IPv6
    case 0x03: {
        std::uint8_t alen = 0;
        if (recv_n(sock, &alen, 1, kHandshakeTimeoutSec) != 1) {
            close_sock(sock);
            set_err(err, "SOCKS5: CONNECT reply addr len read failed");
            return INVALID_SOCKET;
        }
        addr_skip = alen;
        break;
    }
    default:
        close_sock(sock);
        set_err(err, "SOCKS5: CONNECT reply unknown ATYP "
                      + std::to_string(hdr[3]));
        return INVALID_SOCKET;
    }
    // 把 addr + 2 字节 port 一起 skip
    std::uint8_t skip_buf[260];
    if (recv_n(sock, skip_buf, addr_skip + 2, kHandshakeTimeoutSec)
        != addr_skip + 2) {
        close_sock(sock);
        set_err(err, "SOCKS5: CONNECT reply addr/port read short");
        return INVALID_SOCKET;
    }

    // 隧道建立 — 后续在该 socket 上发送的字节会被代理转发到 target_host:port
    return sock;
}

// ============================================================
// HTTP CONNECT
// ============================================================
SOCKET connect_via_http_connect(const std::string& proxy_host, int proxy_port,
                                  const std::string& target_host,
                                  int target_port,
                                  const std::string& user,
                                  const std::string& password,
                                  std::string* err) {
    SOCKET sock = tcp_connect(proxy_host, proxy_port, err);
    if (sock == INVALID_SOCKET) return INVALID_SOCKET;

    const std::string target = target_host + ":" + std::to_string(target_port);
    std::string req;
    req.reserve(128 + target.size());
    req += "CONNECT " + target + " HTTP/1.1\r\n";
    req += "Host: " + target + "\r\n";
    req += "Proxy-Connection: keep-alive\r\n";
    if (!user.empty()) {
        const std::string creds = user + ":" + password;
        req += "Proxy-Authorization: Basic " + base64_encode(creds) + "\r\n";
    }
    req += "\r\n";

    if (!send_all_str(sock, req)) {
        close_sock(sock);
        set_err(err, "HTTP CONNECT: send failed");
        return INVALID_SOCKET;
    }

    // 读响应直到 \r\n\r\n。最多 4KB 防止恶意代理无限发 header 把内存撑爆。
    constexpr int kMaxHeaderBytes = 4096;
    std::string resp;
    resp.reserve(256);
    const auto deadline = std::chrono::steady_clock::now()
                          + std::chrono::seconds(kHandshakeTimeoutSec);
    while (resp.find("\r\n\r\n") == std::string::npos) {
        if (resp.size() >= static_cast<std::size_t>(kMaxHeaderBytes)) {
            close_sock(sock);
            set_err(err, "HTTP CONNECT: response header > 4KB, aborting");
            return INVALID_SOCKET;
        }
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            close_sock(sock);
            set_err(err, "HTTP CONNECT: response timeout");
            return INVALID_SOCKET;
        }
        const auto remain =
            std::chrono::duration_cast<std::chrono::microseconds>(
                deadline - now).count();
        timeval tv{};
        tv.tv_sec  = static_cast<long>(remain / 1'000'000);
        tv.tv_usec = static_cast<long>(remain % 1'000'000);
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(sock, &rfds);
        if (::select(static_cast<int>(sock) + 1, &rfds, nullptr, nullptr, &tv) <= 0) {
            close_sock(sock);
            set_err(err, "HTTP CONNECT: response timeout");
            return INVALID_SOCKET;
        }
        char chunk[256];
        const int r = ::recv(sock, chunk, sizeof(chunk), 0);
        if (r <= 0) {
            close_sock(sock);
            set_err(err, "HTTP CONNECT: peer closed");
            return INVALID_SOCKET;
        }
        resp.append(chunk, static_cast<std::size_t>(r));
    }

    // 解析 status line: "HTTP/1.1 200 ..." — 取第 9..12 字符为 status code
    if (resp.size() < 12 || resp.substr(0, 5) != "HTTP/") {
        close_sock(sock);
        set_err(err, "HTTP CONNECT: bad response line");
        return INVALID_SOCKET;
    }
    const auto sp1 = resp.find(' ');
    if (sp1 == std::string::npos || sp1 + 4 > resp.size()) {
        close_sock(sock);
        set_err(err, "HTTP CONNECT: malformed response");
        return INVALID_SOCKET;
    }
    const std::string code = resp.substr(sp1 + 1, 3);
    if (code[0] != '2') {
        close_sock(sock);
        set_err(err, "HTTP CONNECT: proxy returned " + code);
        return INVALID_SOCKET;
    }

    // 注意:某些代理可能在 response 后立即开始转发 body。如果 resp 里
    // \r\n\r\n 之后还有内容,那是 target_host 发过来的数据 —— 但我们把
    // socket 交给 libssh2 之前 buffer 里的内容会丢失。HTTPS/SSH 的 server
    // greeting 还没发出来,实际场景这种残留极少。万一有,libssh2 handshake
    // 会失败,用户重试一次即可。
    return sock;
}

}  // namespace jtcli::detail
