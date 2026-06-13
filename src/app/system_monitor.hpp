#pragma once

#include <cstdint>

#include "jtui/jtui.hpp"

namespace jtcli {

struct SystemSnapshot {
    float cpu_percent {0.0F};       // 0..100
    float memory_percent {0.0F};    // 0..100
    std::uint64_t memory_used_bytes {0};
    std::uint64_t memory_total_bytes {0};
};

// Background poller for host CPU + memory usage. Spawn one worker thread at
// startup that samples every second; subscribers see values via snapshot()
// and are notified of changes via on_changed().
//
// Implementation is Windows-only for now (GetSystemTimes + GlobalMemoryStatusEx).
// Other platforms keep returning zeros so the UI still works in mingw-cross
// dev builds.
class SystemMonitor {
public:
    static void start(jtui::Application& app);

    [[nodiscard]] static SystemSnapshot snapshot() noexcept;

    [[nodiscard]] static jtui::Signal<>& on_changed() noexcept;

    SystemMonitor() = delete;
};

}  // namespace jtcli
