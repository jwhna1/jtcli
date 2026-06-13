#pragma once

#include <string>
#include <vector>

#include "jtui/jtui.hpp"

namespace jtcli {

// 代理协议类型。SOCKS5 (RFC 1928, 默认端口 1080) 支持 no-auth 或
// username/password (RFC 1929);HTTP CONNECT (RFC 7231, 通常端口 8080)
// 支持 Proxy-Authorization Basic。两者都走 TCP 隧道, libssh2 拿到
// 已建好的 socket 就跟直连无差别。
enum class ProxyType {
    Socks5,
    HttpConnect,
};

// 全局代理服务器条目。多个 Connection 可以引用同一个代理 (Connection.proxy_id
// = ProxyServer.id), 改一处生效全连接,采用通用代理库语义。
struct ProxyServer {
    std::string id;        // 持久化 ID, 跟 ConnectionStore 同款 make_id
    std::string name;      // 用户给的展示名称
    ProxyType type {ProxyType::Socks5};
    std::string host;
    int port {1080};       // SOCKS5 默认 1080, HTTP CONNECT 默认 8080
    std::string user;      // 可空 — SOCKS5 走 no-auth, HTTP 不带 Authorization
    std::string password;
};

// 进程级代理库, 持久化到 %APPDATA%/jtcli/proxies.json (跟 connections.json
// 同 ndjson 格式)。改动自动 save + emit on_changed, 让 NewConnectionDialog
// 的代理 panel 能跟手刷新。
class ProxyStore {
public:
    [[nodiscard]] static const std::vector<ProxyServer>& all() noexcept;

    // 按 id 查找,命中返回指针, 未命中返回 nullptr。Connection.proxy_id 为
    // 空 或 引用了已删除的 id 都会拿到 nullptr — caller 当 "不使用代理" 处理。
    [[nodiscard]] static const ProxyServer* find(const std::string& id) noexcept;

    // 新增 — 内部分配 id 写回 p.id 并落盘。返回分配的 id。
    static std::string add(ProxyServer p);

    // 按 p.id 替换。id 不匹配则静默忽略 (跟 ConnectionStore 同款抗 stale UI)。
    static void update(ProxyServer p);

    static void remove(const std::string& id);

    [[nodiscard]] static jtui::Signal<>& on_changed() noexcept;

    static void load();
    static void save();

    ProxyStore() = delete;
};

// ProxyType <-> 字符串。"socks5" / "http_connect" 是稳定 wire 表示, 不要
// 改;UI 显示走 i18n 文案。
[[nodiscard]] const char* proxy_type_to_string(ProxyType t) noexcept;
[[nodiscard]] ProxyType   proxy_type_from_string(std::string_view s) noexcept;

}  // namespace jtcli
