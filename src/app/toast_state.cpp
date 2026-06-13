#include "app/toast_state.hpp"

#include <mutex>
#include <utility>

namespace jtcli {

namespace {

std::mutex g_mu {};
std::shared_ptr<ToastHandle> g_current {};
jtui::Signal<> g_signal {};

}  // namespace

std::shared_ptr<ToastHandle> ToastState::current() noexcept {
    std::lock_guard<std::mutex> lk(g_mu);
    return g_current;
}

jtui::Signal<>& ToastState::on_changed() noexcept {
    return g_signal;
}

void ToastState::show(ToastHandle::Tone tone, std::string msg, int duration_ms) {
    auto h = std::make_shared<ToastHandle>();
    h->tone = tone;
    h->message = std::move(msg);
    h->expire_at = std::chrono::steady_clock::now()
        + std::chrono::milliseconds(duration_ms);
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_current = std::move(h);
    }
    g_signal.emit();
}

void ToastState::info(std::string msg, int duration_ms) {
    show(ToastHandle::Tone::Info, std::move(msg), duration_ms);
}

void ToastState::success(std::string msg, int duration_ms) {
    show(ToastHandle::Tone::Success, std::move(msg), duration_ms);
}

void ToastState::error(std::string msg, int duration_ms) {
    show(ToastHandle::Tone::Danger, std::move(msg), duration_ms);
}

void ToastState::clear() {
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (!g_current) return;
        g_current.reset();
    }
    g_signal.emit();
}

}  // namespace jtcli
