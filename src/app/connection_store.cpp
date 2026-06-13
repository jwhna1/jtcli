#include "app/connection_store.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "app/connection_parsers.hpp"
#include "app/paths.hpp"

namespace jtcli {

namespace {

namespace fs = std::filesystem;

// 纯解析 helpers 都搬到 connection_parsers.hpp 里供单测 include。这里
// using-declaration 出来沿用旧调用名,主逻辑代码不动。
using detail::auth_from_string;
using detail::auth_to_string;
using detail::find_int;
using detail::find_string;
using detail::json_escape;

fs::path connections_path() {
    return config_dir() / "connections.json";
}

std::vector<Connection> g_connections{};
jtui::Signal<> g_signal{};

std::string make_id() {
    static std::atomic<std::uint64_t> counter{0};
    const auto now = std::chrono::system_clock::now().time_since_epoch().count();
    return std::to_string(now) + "-" + std::to_string(counter.fetch_add(1));
}

}  // namespace

const std::vector<Connection>& ConnectionStore::all() noexcept {
    return g_connections;
}

std::string ConnectionStore::add(Connection c) {
    c.id = make_id();
    const std::string id = c.id;
    g_connections.push_back(std::move(c));
    save();
    g_signal.emit();
    return id;
}

void ConnectionStore::update(Connection c) {
    if (c.id.empty()) return;
    for (auto& existing : g_connections) {
        if (existing.id == c.id) {
            existing = std::move(c);
            save();
            g_signal.emit();
            return;
        }
    }
    // No matching id — silently ignore (prevents a stale dialog handler
    // from accidentally inserting a duplicate row).
}

void ConnectionStore::remove(const std::string& id) {
    const auto before = g_connections.size();
    g_connections.erase(
        std::remove_if(g_connections.begin(), g_connections.end(),
                       [&](const Connection& c) { return c.id == id; }),
        g_connections.end());
    if (g_connections.size() == before) return;
    save();
    g_signal.emit();
}

jtui::Signal<>& ConnectionStore::on_changed() noexcept {
    return g_signal;
}

void ConnectionStore::load() {
    g_connections.clear();

    std::ifstream in(connections_path(), std::ios::binary);
    if (!in.is_open()) {
        // 文件不存在(首次启动)— 留空列表,用户加第一条连接时 add() 会
        // 自动 save() 创建 connections.json。不再 seed 演示数据。
        return;
    }

    // ndjson: one JSON object per line. Comments / trailing whitespace
    // tolerated. Empty file → seed defaults.
    std::string line;
    while (std::getline(in, line)) {
        if (line.find('{') == std::string::npos) continue;

        Connection c;
        c.id          = find_string(line, "id");
        c.name        = find_string(line, "name");
        c.host        = find_string(line, "host");
        c.port        = find_int(line, "port", 22);
        c.user        = find_string(line, "user");
        c.password    = find_string(line, "password");
        c.private_key = find_string(line, "private_key");
        c.notes       = find_string(line, "notes");
        c.auth        = auth_from_string(find_string(line, "auth"));
        c.proxy_id    = find_string(line, "proxy_id");

        // Skip rows missing required fields rather than erroring; simpler
        // recovery if a user hand-edits the file and breaks one entry.
        if (c.host.empty()) continue;
        if (c.id.empty()) c.id = make_id();

        g_connections.push_back(std::move(c));
    }

    // 文件存在但所有行都被 skip(全 malformed)— 留空列表。同首次启动路径,
    // 用户重新加连接时 add() 会重写文件。
}

void ConnectionStore::save() {
    std::error_code ec;
    fs::create_directories(config_dir(), ec);

    std::ofstream out(connections_path(), std::ios::binary | std::ios::trunc);
    if (!out.is_open()) return;

    for (const auto& c : g_connections) {
        out << "{\"id\":\""           << json_escape(c.id)
            << "\",\"name\":\""        << json_escape(c.name)
            << "\",\"host\":\""        << json_escape(c.host)
            << "\",\"port\":"          << c.port
            << ",\"user\":\""          << json_escape(c.user)
            << "\",\"password\":\""    << json_escape(c.password)
            << "\",\"private_key\":\"" << json_escape(c.private_key)
            << "\",\"notes\":\""       << json_escape(c.notes)
            << "\",\"auth\":\""        << auth_to_string(c.auth)
            << "\",\"proxy_id\":\""    << json_escape(c.proxy_id)
            << "\"}\n";
    }
}

}  // namespace jtcli
