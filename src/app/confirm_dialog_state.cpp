#include "app/confirm_dialog_state.hpp"

#include <utility>

namespace jtcli {

namespace {

bool g_open {false};
std::string g_title {};
std::string g_message {};
std::string g_confirm_label {};
std::string g_cancel_label {};
bool g_dangerous {false};
ConfirmDialogState::ConfirmCallback g_on_confirm {};
jtui::Signal<> g_signal {};

}  // namespace

bool ConfirmDialogState::is_open() noexcept { return g_open; }
const std::string& ConfirmDialogState::title() noexcept { return g_title; }
const std::string& ConfirmDialogState::message() noexcept { return g_message; }
const std::string& ConfirmDialogState::confirm_label() noexcept { return g_confirm_label; }
const std::string& ConfirmDialogState::cancel_label() noexcept { return g_cancel_label; }
bool ConfirmDialogState::dangerous() noexcept { return g_dangerous; }
const ConfirmDialogState::ConfirmCallback&
ConfirmDialogState::on_confirm_callback() noexcept { return g_on_confirm; }

void ConfirmDialogState::open(std::string title, std::string message,
                                std::string confirm_label,
                                std::string cancel_label,
                                bool dangerous,
                                ConfirmCallback on_confirm) {
    g_open = true;
    g_title = std::move(title);
    g_message = std::move(message);
    g_confirm_label = std::move(confirm_label);
    g_cancel_label = std::move(cancel_label);
    g_dangerous = dangerous;
    g_on_confirm = std::move(on_confirm);
    g_signal.emit();
}

void ConfirmDialogState::close() {
    if (!g_open) return;
    g_open = false;
    g_title.clear();
    g_message.clear();
    g_confirm_label.clear();
    g_cancel_label.clear();
    g_dangerous = false;
    g_on_confirm = nullptr;
    g_signal.emit();
}

jtui::Signal<>& ConfirmDialogState::on_changed() noexcept { return g_signal; }

}  // namespace jtcli
