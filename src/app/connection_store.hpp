#pragma once

#include <string>
#include <vector>

#include "jtui/jtui.hpp"

namespace jtcli {

enum class AuthMethod {
    Password,
    PublicKey,
    KeyboardInteractive,
};

struct Connection {
    std::string id;     // Stable identity for selection / persistence keys.
    std::string name;
    std::string host;
    int port {22};
    std::string user;
    std::string password;     // Stored plain in v1; encryption layer is a TODO.
    std::string private_key;  // Path to a private-key file on the local fs.
    std::string notes;
    AuthMethod auth {AuthMethod::Password};
    // 引用 ProxyStore::find 的 ProxyServer.id, 空串 = 不使用代理 (默认直连)。
    // 引用的 proxy 被删除时, find() 返回 nullptr, SshSession 退化成直连
    // — 不主动清空本字段, 允许用户手动重连前先重建代理。
    std::string proxy_id;
};

// Process-wide store, persisted to %APPDATA%/jtcli/connections.json. Mutations
// (add / remove / replace) auto-save and emit on_changed; UI layers can
// subscribe and rebuild via Application::post.
class ConnectionStore {
public:
    [[nodiscard]] static const std::vector<Connection>& all() noexcept;

    // Inserts a copy with a freshly generated id (caller's `id` field is
    // overwritten). Returns the assigned id.
    static std::string add(Connection c);

    // Replaces the existing entry whose id matches `c.id`. No-op (and no
    // signal) if no row matches. Persists + emits on_changed on success.
    static void update(Connection c);

    static void remove(const std::string& id);

    [[nodiscard]] static jtui::Signal<>& on_changed() noexcept;

    // Reads connections.json into the store. Idempotent — if the file is
    // missing or empty, seeds the store with a built-in mock list and saves
    // it back so the next launch reads from disk like normal.
    static void load();

    static void save();

    ConnectionStore() = delete;
};

}  // namespace jtcli
