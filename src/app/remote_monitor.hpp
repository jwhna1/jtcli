#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "jtui/jtui.hpp"

namespace jtcli {

class SshSession;

// One row in the sidebar process table. Field semantics match `ps -eo
// pid,pmem,pcpu,rss,comm`: pmem / pcpu are percentages, rss is resident
// set size in KiB (= actual physical memory the process occupies), comm
// is the short command name. Sorted by mem desc by the poll command.
struct ProcessInfo {
    std::uint32_t pid {0};
    float mem_percent {0.0F};
    float cpu_percent {0.0F};
    std::uint64_t mem_kib {0};
    std::string command;
};

struct RemoteSnapshot {
    bool valid {false};

    // CPU / memory / swap.
    float cpu_percent {0.0F};      // 0..100
    float memory_percent {0.0F};   // 0..100
    float swap_percent {0.0F};

    std::uint64_t mem_used_kib {0};
    std::uint64_t mem_total_kib {0};
    std::uint64_t swap_used_kib {0};
    std::uint64_t swap_total_kib {0};

    // Host descriptors.
    std::string ip;
    std::uint64_t uptime_secs {0};
    float load_1min {0.0F};

    // Root filesystem usage (kibibytes).
    std::uint64_t disk_used_kib {0};
    std::uint64_t disk_total_kib {0};

    // Aggregate network throughput (bytes per second).
    float net_rx_bps {0.0F};
    float net_tx_bps {0.0F};

    // Top processes by memory (sorted desc). Capped at ~16 entries by the
    // poll command; ProcessTable shows however many fit in its body.
    std::vector<ProcessInfo> top_processes;
};

// Per-session remote-host poller. Owned by a Session — each tab has its own
// poller hitting its own SshSession::run_command, so multiple connected tabs
// keep their sidebar metrics independent.
//
// State lives in a std::shared_ptr<State> so the detached poll thread can
// keep it alive across the owner's destruction. Worker checks state->stop
// each iteration; once set, it exits soon and drops its ref.
class RemoteMonitor : public jtui::RealtimeSource<int> {
public:
    RemoteMonitor(jtui::Application& app, SshSession& ssh);
    ~RemoteMonitor();

    RemoteMonitor(const RemoteMonitor&) = delete;
    RemoteMonitor& operator=(const RemoteMonitor&) = delete;

    [[nodiscard]] RemoteSnapshot snapshot() const;

    // 时间序列历史 — 给 sparkline / line chart 渲染用。环形 buffer,最多
    // 保留最近 kHistoryCap 帧 snapshot。snapshot_history() 返回当前所有
    // 帧的副本(从旧到新),容量上限 60 = 2 分钟 @ 2s/poll。
    static constexpr std::size_t kHistoryCap = 60;
    [[nodiscard]] std::vector<RemoteSnapshot> snapshot_history() const;

    // RealtimeSource<int>
    [[nodiscard]] std::optional<int> latest() const override;
    [[nodiscard]] std::uint64_t generation() const noexcept override;

    // Defined in the .cpp — public so the detached poll_loop free function
    // can name the type. All actual fields stay opaque to external callers.
    struct State;

private:
    std::shared_ptr<State> state_;
};

}  // namespace jtcli
