#include "app/proxy_store.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "app/connection_parsers.hpp"   // find_string / find_int / json_escape
#include "app/paths.hpp"

namespace jtcli {

namespace {

namespace fs = std::filesystem;

using detail::find_int;
using detail::find_string;
using detail::json_escape;

fs::path proxies_path() {
    return config_dir() / "proxies.json";
}

std::vector<ProxyServer> g_proxies{};
jtui::Signal<> g_signal{};

std::string make_id() {
    static std::atomic<std::uint64_t> counter{0};
    const auto now =
        std::chrono::system_clock::now().time_since_epoch().count();
    return std::to_string(now) + "-" + std::to_string(counter.fetch_add(1));
}

}  // namespace

const char* proxy_type_to_string(ProxyType t) noexcept {
    switch (t) {
    case ProxyType::Socks5:      return "socks5";
    case ProxyType::HttpConnect: return "http_connect";
    }
    return "socks5";
}

ProxyType proxy_type_from_string(std::string_view s) noexcept {
    if (s == "http_connect") return ProxyType::HttpConnect;
    return ProxyType::Socks5;
}

const std::vector<ProxyServer>& ProxyStore::all() noexcept {
    return g_proxies;
}

const ProxyServer* ProxyStore::find(const std::string& id) noexcept {
    if (id.empty()) return nullptr;
    for (const auto& p : g_proxies) {
        if (p.id == id) return &p;
    }
    return nullptr;
}

std::string ProxyStore::add(ProxyServer p) {
    p.id = make_id();
    const std::string id = p.id;
    g_proxies.push_back(std::move(p));
    save();
    g_signal.emit();
    return id;
}

void ProxyStore::update(ProxyServer p) {
    if (p.id.empty()) return;
    for (auto& existing : g_proxies) {
        if (existing.id == p.id) {
            existing = std::move(p);
            save();
            g_signal.emit();
            return;
        }
    }
}

void ProxyStore::remove(const std::string& id) {
    const auto before = g_proxies.size();
    g_proxies.erase(
        std::remove_if(g_proxies.begin(), g_proxies.end(),
                       [&](const ProxyServer& p) { return p.id == id; }),
        g_proxies.end());
    if (g_proxies.size() == before) return;
    save();
    g_signal.emit();
}

jtui::Signal<>& ProxyStore::on_changed() noexcept {
    return g_signal;
}

void ProxyStore::load() {
    g_proxies.clear();

    std::ifstream in(proxies_path(), std::ios::binary);
    if (!in.is_open()) return;  // 首次启动,空库

    // 跟 connections.json 同款 ndjson 解析,每行一条 JSON 对象
    std::string line;
    while (std::getline(in, line)) {
        if (line.find('{') == std::string::npos) continue;

        ProxyServer p;
        p.id       = find_string(line, "id");
        p.name     = find_string(line, "name");
        p.type     = proxy_type_from_string(find_string(line, "type"));
        p.host     = find_string(line, "host");
        p.port     = find_int(line, "port", 1080);
        p.user     = find_string(line, "user");
        p.password = find_string(line, "password");

        if (p.host.empty()) continue;          // 必填项缺失,跳过整行
        if (p.id.empty()) p.id = make_id();    // 老格式 / 手编脏数据兜底

        g_proxies.push_back(std::move(p));
    }
}

void ProxyStore::save() {
    std::error_code ec;
    fs::create_directories(config_dir(), ec);

    std::ofstream out(proxies_path(), std::ios::binary | std::ios::trunc);
    if (!out.is_open()) return;

    for (const auto& p : g_proxies) {
        out << "{\"id\":\""        << json_escape(p.id)
            << "\",\"name\":\""    << json_escape(p.name)
            << "\",\"type\":\""    << proxy_type_to_string(p.type)
            << "\",\"host\":\""    << json_escape(p.host)
            << "\",\"port\":"      << p.port
            << ",\"user\":\""      << json_escape(p.user)
            << "\",\"password\":\""<< json_escape(p.password)
            << "\"}\n";
    }
}

}  // namespace jtcli
