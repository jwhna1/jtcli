#include "app/system_monitor.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <thread>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace jtcli {

namespace {

std::mutex g_mu{};
SystemSnapshot g_snapshot{};
jtui::Signal<> g_signal{};
std::atomic<bool> g_started{false};

#if defined(_WIN32)

std::uint64_t to_u64(FILETIME ft) noexcept {
    ULARGE_INTEGER u{};
    u.LowPart = ft.dwLowDateTime;
    u.HighPart = ft.dwHighDateTime;
    return u.QuadPart;
}

// Sample CPU + memory once. Caller passes the previous CPU readings so we
// can diff. On the very first call (prev_total==0) we just record and
// report 0% so we don't spike a bogus first value.
SystemSnapshot sample_once(std::uint64_t& prev_idle,
                            std::uint64_t& prev_kernel,
                            std::uint64_t& prev_user) noexcept {
    SystemSnapshot s{};

    FILETIME idle_ft{}, kernel_ft{}, user_ft{};
    if (GetSystemTimes(&idle_ft, &kernel_ft, &user_ft) != 0) {
        // Windows quirk: kernel time INCLUDES idle time.
        const std::uint64_t idle = to_u64(idle_ft);
        const std::uint64_t kernel = to_u64(kernel_ft);
        const std::uint64_t user = to_u64(user_ft);

        if (prev_kernel != 0) {
            const std::uint64_t d_idle   = idle   - prev_idle;
            const std::uint64_t d_kernel = kernel - prev_kernel;
            const std::uint64_t d_user   = user   - prev_user;
            const std::uint64_t total = d_kernel + d_user;
            if (total > 0) {
                const double busy = static_cast<double>(total - d_idle);
                s.cpu_percent = static_cast<float>(
                    busy / static_cast<double>(total) * 100.0);
                if (s.cpu_percent < 0.0F) s.cpu_percent = 0.0F;
                if (s.cpu_percent > 100.0F) s.cpu_percent = 100.0F;
            }
        }
        prev_idle = idle;
        prev_kernel = kernel;
        prev_user = user;
    }

    MEMORYSTATUSEX ms{};
    ms.dwLength = sizeof(ms);
    if (GlobalMemoryStatusEx(&ms) != 0) {
        s.memory_total_bytes = static_cast<std::uint64_t>(ms.ullTotalPhys);
        s.memory_used_bytes  = s.memory_total_bytes -
                                static_cast<std::uint64_t>(ms.ullAvailPhys);
        if (s.memory_total_bytes > 0) {
            s.memory_percent = static_cast<float>(
                static_cast<double>(s.memory_used_bytes) /
                static_cast<double>(s.memory_total_bytes) * 100.0);
        }
    }
    return s;
}

#else

SystemSnapshot sample_once(std::uint64_t&, std::uint64_t&, std::uint64_t&) noexcept {
    // Non-Windows: stub. Real impl could read /proc/stat + /proc/meminfo.
    return {};
}

#endif

}  // namespace

void SystemMonitor::start(jtui::Application& app) {
    if (g_started.exchange(true)) return;  // single-shot

    auto* app_ptr = &app;
    std::thread([app_ptr]() {
        std::uint64_t prev_idle = 0, prev_kernel = 0, prev_user = 0;
        // Two ticks first so the diff has a baseline. Without this the
        // initial 1s after launch would always show 0% even on a busy box.
        sample_once(prev_idle, prev_kernel, prev_user);

        while (true) {
            std::this_thread::sleep_for(std::chrono::seconds(1));

            const SystemSnapshot fresh = sample_once(
                prev_idle, prev_kernel, prev_user);
            {
                std::lock_guard<std::mutex> lk(g_mu);
                g_snapshot = fresh;
            }
            // Hop to the UI thread before emit; the slot's rebuild call is
            // not safe to invoke from a worker thread (it touches widgets).
            app_ptr->post([]() { g_signal.emit(); });
        }
    }).detach();
}

SystemSnapshot SystemMonitor::snapshot() noexcept {
    std::lock_guard<std::mutex> lk(g_mu);
    return g_snapshot;
}

jtui::Signal<>& SystemMonitor::on_changed() noexcept {
    return g_signal;
}

}  // namespace jtcli
