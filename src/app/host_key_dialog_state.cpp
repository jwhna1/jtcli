#include "app/host_key_dialog_state.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <utility>

#include "app/log.hpp"

namespace jtcli {

namespace {

// 串行化锁:多 worker 同时调 open_and_wait 时一个个来,避免叠窗。
// 实践中多 tab 同时首次连接同一/不同主机会触发,虽然边缘但不应炸 UI。
std::mutex g_serial_mu;

// 当前活动 dialog 状态。is_open / snapshot / resolve / open_and_wait 都
// 走这把锁。
std::mutex g_state_mu;
std::condition_variable g_state_cv;
bool g_open {false};
HostKeyDialogState::Display g_display {};
std::optional<HostKeyDialogState::Decision> g_result {};

jtui::Signal<> g_signal {};

// emit signal 但保证在 UI 线程跑。worker thread 不能直接 emit:slot 内
// 部往往再调 app.post / 直接操作 widget tree,而 jtui::Signal 不是线程
// 安全的(§3.11/§3.15 的教训之一,transfer_state.cpp 也走的同款绕路)。
//
// 没拿到 Application*(早期初始化期/退出期)就放弃 — 反正这种时刻 UI
// rebuild 也无意义。worker 那边的 cv.wait_for 30s 超时兜底,不会卡死。
void emit_on_ui_thread() {
    if (auto* app = jtui::Application::instance()) {
        app->post([] { g_signal.emit(); });
    }
}

}  // namespace

bool HostKeyDialogState::is_open() noexcept {
    std::lock_guard<std::mutex> lk(g_state_mu);
    return g_open;
}

HostKeyDialogState::Display HostKeyDialogState::snapshot() {
    std::lock_guard<std::mutex> lk(g_state_mu);
    return g_display;
}

HostKeyDialogState::Decision HostKeyDialogState::open_and_wait(
    Mode mode,
    std::string host, int port,
    std::string key_type,
    std::string sha256_b64,
    std::string md5_hex,
    std::function<bool()> should_cancel,
    int timeout_secs) {

    LOG_INFO(std::string{"HostKey dialog open_and_wait: "} + host + ":"
              + std::to_string(port));

    std::unique_lock<std::mutex> serial_lk(g_serial_mu);

    {
        std::lock_guard<std::mutex> lk(g_state_mu);
        g_open = true;
        g_display.mode = mode;
        g_display.host = std::move(host);
        g_display.port = port;
        g_display.key_type = std::move(key_type);
        g_display.sha256_b64 = std::move(sha256_b64);
        g_display.md5_hex = std::move(md5_hex);
        g_result.reset();
    }
    emit_on_ui_thread();

    // 短超时循环(500ms)+ 每次唤醒检查 should_cancel,让 SshSession 析构
    // 能 timely 唤醒 worker。固定 30s wait_for 在用户关 tab 后会让 worker
    // 卡到 30s 超时,期间若程序退出 → 全局 mutex/cv 析构时 worker 还持锁
    // → undefined behavior / abort。
    Decision result = Decision::Reject;
    const auto deadline = std::chrono::steady_clock::now()
                        + std::chrono::seconds(timeout_secs);
    bool canceled = false;
    bool timed_out = false;
    {
        std::unique_lock<std::mutex> lk(g_state_mu);
        while (true) {
            if (g_result.has_value()) {
                result = *g_result;
                break;
            }
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline) {
                timed_out = true;
                break;
            }
            const auto remaining = deadline - now;
            const auto step = std::min<std::chrono::steady_clock::duration>(
                remaining, std::chrono::milliseconds(500));
            g_state_cv.wait_for(lk, step);
            if (should_cancel && should_cancel()) {
                canceled = true;
                break;
            }
        }
        g_open = false;
        g_display = {};
        g_result.reset();
    }

    if (canceled) {
        LOG_INFO("HostKey dialog canceled by SshSession (tab closing)");
    } else if (timed_out) {
        LOG_WARN("HostKey dialog timed out (30s) — defaulting to Reject");
    } else {
        LOG_INFO(std::string{"HostKey dialog resolved: decision="}
                  + std::to_string(static_cast<int>(result)));
    }
    emit_on_ui_thread();

    return result;
}

void HostKeyDialogState::resolve(Decision d) {
    {
        std::lock_guard<std::mutex> lk(g_state_mu);
        if (!g_open) return;  // 没打开 / 已被 abort,忽略
        g_result = d;
    }
    g_state_cv.notify_all();
    // 不在这里 emit signal — open_and_wait 在 worker 线程会自己关 state
    // 后 emit。这里 emit 反而会让 UI 看到一个"还在 open 但 result 已 set"
    // 的中间态(短暂),没必要。
}

void HostKeyDialogState::abort_all() {
    {
        std::lock_guard<std::mutex> lk(g_state_mu);
        if (!g_open) return;
        g_result = Decision::Reject;
    }
    g_state_cv.notify_all();
}

jtui::Signal<>& HostKeyDialogState::on_changed() noexcept {
    return g_signal;
}

}  // namespace jtcli
