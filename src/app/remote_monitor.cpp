#include "app/remote_monitor.hpp"

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "app/proc_parsers.hpp"
#include "app/ssh/session.hpp"

namespace jtcli {

namespace {

// 纯解析 helper 已搬到 proc_parsers.hpp 供单测使用,此处 using 沿用旧调用名。
using detail::parse_kb_field;

struct CpuTimes {
    std::uint64_t total {0};
    std::uint64_t idle {0};
    bool valid {false};
};
CpuTimes parse_cpu_times(std::string_view stat) {
    const auto eol = stat.find('\n');
    const auto line = stat.substr(0, eol == std::string_view::npos ? stat.size() : eol);
    if (line.size() < 4 || line.substr(0, 4) != "cpu ") return {};

    std::istringstream iss{std::string(line.substr(4))};
    std::vector<std::uint64_t> nums;
    std::uint64_t v;
    while (iss >> v) nums.push_back(v);
    if (nums.size() < 4) return {};

    CpuTimes t;
    for (auto n : nums) t.total += n;
    t.idle = nums[3];
    t.valid = true;
    return t;
}

std::string_view section(std::string_view body, std::string_view tag) {
    std::string marker = "@@";
    marker.append(tag);
    const auto pos = body.find(marker);
    if (pos == std::string_view::npos) return {};
    const auto start = body.find('\n', pos);
    if (start == std::string_view::npos) return {};
    const auto end = body.find("@@", start + 1);
    return body.substr(start + 1,
                        (end == std::string_view::npos ? body.size() : end)
                            - (start + 1));
}

std::string_view first_token(std::string_view s) {
    std::size_t i = 0;
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\n')) ++i;
    std::size_t j = i;
    while (j < s.size() && s[j] != ' ' && s[j] != '\t' && s[j] != '\n') ++j;
    return s.substr(i, j - i);
}

struct NetTotals { std::uint64_t rx {0}; std::uint64_t tx {0}; };
NetTotals parse_net_dev(std::string_view body) {
    NetTotals out;
    std::size_t line_start = 0;
    int line_no = 0;
    while (line_start <= body.size()) {
        const auto eol = body.find('\n', line_start);
        const auto line = body.substr(
            line_start,
            (eol == std::string_view::npos ? body.size() : eol) - line_start);
        line_start = (eol == std::string_view::npos) ? body.size() + 1 : eol + 1;
        ++line_no;
        if (line_no <= 2) continue;
        const auto colon = line.find(':');
        if (colon == std::string_view::npos) continue;
        std::size_t a = 0;
        while (a < colon && (line[a] == ' ' || line[a] == '\t')) ++a;
        const std::string_view iface = line.substr(a, colon - a);
        if (iface == "lo") continue;
        std::istringstream iss{std::string(line.substr(colon + 1))};
        std::vector<std::uint64_t> nums;
        std::uint64_t v;
        while (iss >> v) nums.push_back(v);
        if (nums.size() >= 9) {
            out.rx += nums[0];
            out.tx += nums[8];
        }
    }
    return out;
}

// Parses `ps -eo pid,pmem,rss,comm --sort=-pmem` body (pcpu 列已删 — CPU%
// 由 /proc/<pid>/stat 算即时值,见 parse_proc_stats)。第一行是 header
// `PID %MEM RSS COMMAND`,跳过。后续行空格分隔,comm 在尾部允许带空格。
// ProcessInfo.cpu_percent 留 0,等 poll_loop 用 prev_proc_jiffies 差分填上。
std::vector<ProcessInfo> parse_ps(std::string_view body) {
    std::vector<ProcessInfo> out;
    std::size_t line_start = 0;
    int line_no = 0;
    while (line_start <= body.size()) {
        const auto eol = body.find('\n', line_start);
        const auto line = body.substr(
            line_start,
            (eol == std::string_view::npos ? body.size() : eol) - line_start);
        line_start = (eol == std::string_view::npos) ? body.size() + 1 : eol + 1;
        ++line_no;
        if (line_no == 1) continue;  // header
        if (line.empty()) continue;

        std::istringstream iss{std::string(line)};
        ProcessInfo p;
        std::string comm;
        if (!(iss >> p.pid >> p.mem_percent
                  >> p.mem_kib >> comm)) continue;
        std::string tail;
        if (std::getline(iss, tail)) {
            std::size_t ti = 0;
            while (ti < tail.size() && (tail[ti] == ' ' || tail[ti] == '\t')) ++ti;
            if (ti < tail.size()) comm += " " + tail.substr(ti);
        }
        p.command = std::move(comm);
        out.push_back(std::move(p));
    }
    return out;
}

// 解析多行 /proc/<pid>/stat 输出,每行 1 个 pid。提取 pid + utime + stime
// (jiffies,跨所有 cores 累加)。/proc/<pid>/stat 字段 (man proc(5)):
//   1=pid  2=(comm)  3=state  4..13=ppid/pgrp/.../cmajflt  14=utime  15=stime
// comm 在括号里可能含空格,用 rfind(')') 锚定结尾后再 split。
std::unordered_map<std::uint32_t, std::uint64_t>
parse_proc_stats(std::string_view body) {
    std::unordered_map<std::uint32_t, std::uint64_t> out;
    std::size_t line_start = 0;
    while (line_start <= body.size()) {
        const auto eol = body.find('\n', line_start);
        const auto line = body.substr(
            line_start,
            (eol == std::string_view::npos ? body.size() : eol) - line_start);
        line_start = (eol == std::string_view::npos)
            ? body.size() + 1 : eol + 1;
        if (line.empty()) continue;

        const auto sp = line.find(' ');
        if (sp == std::string_view::npos) continue;
        std::uint32_t pid = 0;
        {
            std::string s(line.substr(0, sp));
            char* end = nullptr;
            const auto v = std::strtoul(s.c_str(), &end, 10);
            if (end == s.c_str()) continue;
            pid = static_cast<std::uint32_t>(v);
        }

        const auto rparen = line.rfind(')');
        if (rparen == std::string_view::npos
            || rparen + 2 >= line.size()) continue;

        std::istringstream iss{std::string(line.substr(rparen + 2))};
        std::string state;
        if (!(iss >> state)) continue;
        // 跳过 ppid pgrp session tty_nr tpgid flags minflt cminflt majflt cmajflt
        bool ok = true;
        for (int i = 0; i < 10; ++i) {
            std::uint64_t skip;
            if (!(iss >> skip)) { ok = false; break; }
        }
        if (!ok) continue;
        std::uint64_t utime = 0;
        std::uint64_t stime = 0;
        if (!(iss >> utime >> stime)) continue;
        out[pid] = utime + stime;
    }
    return out;
}

struct DiskUsage { std::uint64_t total_kib {0}; std::uint64_t used_kib {0}; };
DiskUsage parse_df(std::string_view body) {
    DiskUsage out;
    const auto eol = body.find('\n');
    if (eol == std::string_view::npos) return out;
    const auto data = body.substr(eol + 1);
    std::istringstream iss{std::string(data)};
    std::string fs;
    std::uint64_t blocks {0};
    std::uint64_t used {0};
    iss >> fs >> blocks >> used;
    if (iss.fail() || blocks == 0) return out;
    out.total_kib = blocks;
    out.used_kib = used;
    return out;
}

}  // namespace

struct RemoteMonitor::State {
    jtui::Application* app{nullptr};
    SshSession* ssh{nullptr};
    std::atomic<bool> stop{false};

    mutable std::mutex mu;
    RemoteSnapshot snap{};
    // 时间序列历史 — 每次 poll 完成把新 snap push_back 进去,超过
    // kHistoryCap (60 帧 = 2 分钟@2s) 弹掉最旧。SparklineChart 调
    // snapshot_history() 拉副本绘制。
    std::deque<RemoteSnapshot> history;
    std::atomic<std::uint64_t> generation{0};

    std::uint64_t prev_total{0};
    std::uint64_t prev_idle{0};
    std::uint64_t prev_net_rx{0};
    std::uint64_t prev_net_tx{0};
    std::int64_t prev_net_ms{0};

    // 进程级即时 CPU 采样:每次 poll 拿 top-mem pids 的 /proc/<pid>/stat
    // (utime + stime jiffies),跟 prev 差分 / total_jiffies delta * 100 =
    // 进程对整机的即时 CPU 占比(跨所有 cores 累加 / 总累加,口径跟
    // /proc/stat 整机 CPU% 完全一致,不再用 ps 的 pcpu (生命周期平均))。
    std::unordered_map<std::uint32_t, std::uint64_t> prev_proc_jiffies;

    // 进程列表 last-good 兜底:exec_command_streaming 偶发拉不到 ps/procstat
    // 时(SSH 抖动 / 远端瞬时 fork),复用上一次解析结果显示,避免 widget 看到
    // 空 vector 立刻闪 "暂无数据"。stale_count 连续 N 次为空才放空,容忍
    // 短网络抖动。
    std::vector<ProcessInfo> last_good_procs;
    int stale_count{0};
};

namespace {

void poll_loop(std::shared_ptr<RemoteMonitor::State> s) {
    // PS 段:去掉 pcpu 列(它是生命周期累计平均,跟整机即时 CPU% 对不上)。
    //
    // PROCSTAT 段:对 top-mem 前 16 个 pid 拿 /proc/<pid>/stat 原始行,
    // 提供 (utime+stime) jiffies。跟 /proc/stat 整机 total_jiffies 差分
    // 算即时整机 CPU% — 数学上保证「所有进程 cpu% 之和 ≤ 整机 cpu%」,
    // 不会出现"单进程 55% 整机 30%"这种矛盾视感。
    //
    // 整个 brace group 走 exec_command_streaming(下面 5s timeout),不
    // 走 run_command(500ms idle timeout 在远端负载高时会把 ps 段切掉,
    // 见 memory: run_command_500ms_idle_timeout)。
    constexpr const char* kPollCmd =
        "{ printf '@@CPU\\n'; head -n1 /proc/stat;"
        " printf '@@MEM\\n'; cat /proc/meminfo;"
        " printf '@@UP\\n'; cat /proc/uptime;"
        " printf '@@LOAD\\n'; cat /proc/loadavg;"
        " printf '@@NET\\n'; cat /proc/net/dev;"
        " printf '@@IP\\n'; hostname -I 2>/dev/null;"
        " printf '@@DISK\\n'; df -k / 2>/dev/null;"
        " printf '@@PS\\n'; ps -eo pid,pmem,rss,comm --sort=-pmem 2>/dev/null"
        " | head -200;"
        " printf '@@PROCSTAT\\n';"
        " ps -eo pid --sort=-pmem 2>/dev/null | tail -n +2 | head -16"
        " | while read p; do"
        "   test -f /proc/$p/stat && cat /proc/$p/stat 2>/dev/null;"
        " done;"
        " printf '@@END\\n'; }";

    // Wait for the SSH handshake to land BEFORE the first run_command. If
    // we don't, that first call fires while state_->session is still null,
    // returns empty, and the loop's 2s sleep means the sidebar stays blank
    // for at least two seconds after the handshake completes — visible on
    // cold-first-launch where DNS / TCP / SSH negotiation is slow. Polling
    // for the state at 100ms cadence means the first real poll runs within
    // ~100ms of Connected.
    while (!s->stop.load()) {
        const SshState st = s->ssh->state();
        if (st == SshState::Connected) break;
        if (st == SshState::Failed || st == SshState::Idle) {
            // Connect failed or session torn down before reaching ready;
            // no point polling. Fall through and keep waiting in case the
            // user retries — but if stop is set, exit cleanly.
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
            if (s->ssh->state() == SshState::Failed) return;
            continue;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    if (s->stop.load()) return;

    while (!s->stop.load()) {
        // 走 exec_command_streaming 不走 run_command:run_command 500ms idle
        // timeout 在远端 ps 输出有微停顿(disk 阻塞 / 高负载)时会截断 PS/
        // PROCSTAT 段,导致进程列表偶发闪 "暂无数据"。streaming 5s wall-
        // clock timeout 等够整段输出,cancel 接 stop flag 保证 dtor 路径
        // 立即退出。
        std::string out;
        const auto exec_res = s->ssh->exec_command_streaming(
            kPollCmd, /*stdin*/std::string_view{},
            /*on_stdout*/[&out](std::string_view chunk) {
                out.append(chunk.data(), chunk.size());
            },
            /*on_stderr*/[](std::string_view) {},
            /*timeout_sec*/5,
            /*should_cancel*/[&s]() { return s->stop.load(); });

        const bool exec_ok = exec_res.started && !exec_res.canceled;
        if (exec_ok && !out.empty()) {
            const std::string_view view{out};
            const auto cpu_part      = section(view, "CPU");
            const auto mem_part      = section(view, "MEM");
            const auto up_part       = section(view, "UP");
            const auto load_part     = section(view, "LOAD");
            const auto net_part      = section(view, "NET");
            const auto ip_part       = section(view, "IP");
            const auto disk_part     = section(view, "DISK");
            const auto ps_part       = section(view, "PS");
            const auto procstat_part = section(view, "PROCSTAT");

            RemoteSnapshot snap{};
            snap.valid = true;

            const CpuTimes now = parse_cpu_times(cpu_part);
            std::uint64_t d_total_jiff = 0;
            if (now.valid && s->prev_total != 0) {
                const std::uint64_t d_total = (now.total > s->prev_total) ? (now.total - s->prev_total) : 0;
                const std::uint64_t d_idle  = (now.idle  > s->prev_idle)  ? (now.idle  - s->prev_idle)  : 0;
                if (d_total > 0) {
                    const double busy = static_cast<double>(d_total - d_idle);
                    snap.cpu_percent = static_cast<float>(
                        busy / static_cast<double>(d_total) * 100.0);
                    if (snap.cpu_percent < 0.0F) snap.cpu_percent = 0.0F;
                    if (snap.cpu_percent > 100.0F) snap.cpu_percent = 100.0F;
                    d_total_jiff = d_total;
                }
            }
            s->prev_total = now.total;
            s->prev_idle  = now.idle;

            if (!mem_part.empty()) {
                const std::uint64_t mem_total = parse_kb_field(mem_part, "MemTotal");
                const std::uint64_t mem_avail = parse_kb_field(mem_part, "MemAvailable");
                const std::uint64_t swap_total = parse_kb_field(mem_part, "SwapTotal");
                const std::uint64_t swap_free = parse_kb_field(mem_part, "SwapFree");

                snap.mem_total_kib = mem_total;
                snap.mem_used_kib  = (mem_total > mem_avail) ? (mem_total - mem_avail) : 0;
                if (mem_total > 0) {
                    snap.memory_percent = static_cast<float>(
                        static_cast<double>(snap.mem_used_kib) /
                        static_cast<double>(mem_total) * 100.0);
                }

                snap.swap_total_kib = swap_total;
                snap.swap_used_kib  = (swap_total > swap_free) ? (swap_total - swap_free) : 0;
                if (swap_total > 0) {
                    snap.swap_percent = static_cast<float>(
                        static_cast<double>(snap.swap_used_kib) /
                        static_cast<double>(swap_total) * 100.0);
                }
            }

            if (!up_part.empty()) {
                const auto tok = first_token(up_part);
                snap.uptime_secs = static_cast<std::uint64_t>(std::strtoull(
                    std::string(tok).c_str(), nullptr, 10));
            }

            if (!load_part.empty()) {
                const auto tok = first_token(load_part);
                snap.load_1min = static_cast<float>(std::strtod(
                    std::string(tok).c_str(), nullptr));
            }

            if (!ip_part.empty()) {
                snap.ip = std::string(first_token(ip_part));
            }

            if (!disk_part.empty()) {
                const DiskUsage d = parse_df(disk_part);
                snap.disk_total_kib = d.total_kib;
                snap.disk_used_kib  = d.used_kib;
            }

            // 进程列表:parse_ps 拿 pid/mem/comm,procstat 拿 prev/cur
            // jiffies 算即时整机 CPU%(口径跟 snap.cpu_percent 完全一致)。
            // last-good 兜底:本次 parse_ps 空 + stale_count<3 → 复用上次
            // 结果不闪。stale_count 满 3 才真正放空显示 "暂无数据"。
            std::vector<ProcessInfo> filled = parse_ps(ps_part);
            const auto cur_proc_jiff = parse_proc_stats(procstat_part);
            if (d_total_jiff > 0) {
                for (auto& p : filled) {
                    const auto cit = cur_proc_jiff.find(p.pid);
                    if (cit == cur_proc_jiff.end()) continue;
                    const auto pit = s->prev_proc_jiffies.find(p.pid);
                    if (pit == s->prev_proc_jiffies.end()) continue;
                    if (cit->second < pit->second) continue;  // 进程重启
                    const std::uint64_t d_proc = cit->second - pit->second;
                    p.cpu_percent = static_cast<float>(
                        static_cast<double>(d_proc)
                        / static_cast<double>(d_total_jiff) * 100.0);
                    if (p.cpu_percent < 0.0F) p.cpu_percent = 0.0F;
                    if (p.cpu_percent > 100.0F) p.cpu_percent = 100.0F;
                }
            }
            s->prev_proc_jiffies = cur_proc_jiff;

            if (filled.empty()) {
                if (s->stale_count < 3 && !s->last_good_procs.empty()) {
                    snap.top_processes = s->last_good_procs;
                }
                ++s->stale_count;
            } else {
                snap.top_processes = std::move(filled);
                s->last_good_procs = snap.top_processes;
                s->stale_count = 0;
            }

            if (!net_part.empty()) {
                const NetTotals nt = parse_net_dev(net_part);
                const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now().time_since_epoch()).count();
                if (s->prev_net_ms != 0 && now_ms > s->prev_net_ms) {
                    const double dt = static_cast<double>(now_ms - s->prev_net_ms) / 1000.0;
                    if (dt > 0.0) {
                        const auto rx_d = (nt.rx > s->prev_net_rx) ? (nt.rx - s->prev_net_rx) : 0;
                        const auto tx_d = (nt.tx > s->prev_net_tx) ? (nt.tx - s->prev_net_tx) : 0;
                        snap.net_rx_bps = static_cast<float>(static_cast<double>(rx_d) / dt);
                        snap.net_tx_bps = static_cast<float>(static_cast<double>(tx_d) / dt);
                    }
                }
                s->prev_net_rx = nt.rx;
                s->prev_net_tx = nt.tx;
                s->prev_net_ms = now_ms;
            }

            {
                std::lock_guard<std::mutex> lk(s->mu);
                s->snap = snap;
                if (snap.valid) {
                    s->history.push_back(snap);
                    while (s->history.size() > RemoteMonitor::kHistoryCap) {
                        s->history.pop_front();
                    }
                }
            }
            s->generation.fetch_add(1, std::memory_order_release);
            if (s->app != nullptr) {
                s->app->post([]() {});  // wake message pump
            }
        }

        // 2s cadence, broken into 100ms chunks so stop is responsive.
        for (int i = 0; i < 20; ++i) {
            if (s->stop.load()) return;
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    }
}

}  // namespace

RemoteMonitor::RemoteMonitor(jtui::Application& app, SshSession& ssh)
    : state_{std::make_shared<State>()} {
    state_->app = &app;
    state_->ssh = &ssh;
    auto s = state_;
    std::thread([s = std::move(s)]() { poll_loop(std::move(s)); }).detach();
}

RemoteMonitor::~RemoteMonitor() {
    if (!state_) return;
    state_->stop.store(true);
    // Detached worker holds its own shared_ptr<State>; State frees once
    // the worker drops it (within at most one poll-cadence chunk).
}

RemoteSnapshot RemoteMonitor::snapshot() const {
    if (!state_) return {};
    std::lock_guard<std::mutex> lk(state_->mu);
    return state_->snap;
}

std::vector<RemoteSnapshot> RemoteMonitor::snapshot_history() const {
    std::vector<RemoteSnapshot> out;
    if (!state_) return out;
    std::lock_guard<std::mutex> lk(state_->mu);
    out.reserve(state_->history.size());
    out.assign(state_->history.begin(), state_->history.end());
    return out;
}

std::optional<int> RemoteMonitor::latest() const {
    if (!state_) return 0;
    return static_cast<int>(state_->generation.load(std::memory_order_acquire));
}

std::uint64_t RemoteMonitor::generation() const noexcept {
    if (!state_) return 0;
    return state_->generation.load(std::memory_order_acquire);
}

}  // namespace jtcli
