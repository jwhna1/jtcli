#include "app/log.hpp"

#include <chrono>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <mutex>
#include <sstream>
#include <string>
#include <system_error>
#include <thread>

#include "app/paths.hpp"

namespace jtcli {

namespace {

std::FILE* g_fp {nullptr};
std::mutex g_mu;

}  // namespace

void log_init() {
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_fp != nullptr) return;

    namespace fs = std::filesystem;
    const fs::path log_dir = config_dir() / "logs";
    std::error_code ec;
    fs::create_directories(log_dir, ec);
    // Even if create_directories failed (e.g. permissions), keep going —
    // log_line will just see g_fp == nullptr and silently drop messages.

    const auto now = std::chrono::system_clock::now();
    const std::time_t t = std::chrono::system_clock::to_time_t(now);
    std::tm tm{};
#if defined(_WIN32)
    localtime_s(&tm, &t);
#else
    if (auto* p = std::localtime(&t)) tm = *p;
#endif
    char date[16];
    std::strftime(date, sizeof(date), "%Y-%m-%d", &tm);

    const fs::path path = log_dir / (std::string{"jtcli-"} + date + ".log");
    // path.string() 在 Windows 上走 ANSI 代码页(GBK)转换,exe 装在中文目录
    // (例: D:\工具\jtcli\) 时路径会乱码 → fopen 失败 → log 静默丢失。
    // 直接用 wstring() + _wfopen,wide → wide 无 codepage 中转。
#if defined(_WIN32)
    g_fp = ::_wfopen(path.wstring().c_str(), L"ab");
#else
    g_fp = std::fopen(path.string().c_str(), "ab");
#endif
    if (g_fp != nullptr) {
        std::fprintf(g_fp, "\n=== jtcli session start ===\n");
        std::fflush(g_fp);
    }
}

void log_shutdown() {
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_fp != nullptr) {
        std::fprintf(g_fp, "=== jtcli session end ===\n");
        std::fclose(g_fp);
        g_fp = nullptr;
    }
}

void log_line(std::string_view level, std::string_view msg) {
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_fp == nullptr) return;

    const auto now = std::chrono::system_clock::now();
    const std::time_t t = std::chrono::system_clock::to_time_t(now);
    const long long ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                              now.time_since_epoch())
                              .count() % 1000;
    std::tm tm{};
#if defined(_WIN32)
    localtime_s(&tm, &t);
#else
    if (auto* p = std::localtime(&t)) tm = *p;
#endif
    char ts[16];
    std::strftime(ts, sizeof(ts), "%H:%M:%S", &tm);

    std::ostringstream tid;
    tid << std::this_thread::get_id();

    // %.*s prints exactly `msg.size()` bytes — handles non-NUL-terminated
    // string_views.
    std::fprintf(g_fp, "%s.%03lld [%.*s] T%s | %.*s\n",
                 ts, ms,
                 static_cast<int>(level.size()), level.data(),
                 tid.str().c_str(),
                 static_cast<int>(msg.size()), msg.data());
    // Flush after every line so a hard crash leaves the most recent entry
    // on disk (this is the whole reason the logger exists right now).
    std::fflush(g_fp);
}

}  // namespace jtcli
