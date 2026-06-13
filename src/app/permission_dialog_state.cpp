#include "app/permission_dialog_state.hpp"

#include <utility>

namespace jtcli {

namespace {

bool g_open {false};
std::string g_title;
std::string g_target_label;
unsigned int g_mode {0};
std::string g_error;
PermissionDialogState::ConfirmCallback g_on_confirm;
jtui::Signal<> g_signal;

}  // namespace

bool PermissionDialogState::is_open() noexcept { return g_open; }
const std::string& PermissionDialogState::title() noexcept { return g_title; }
const std::string& PermissionDialogState::target_label() noexcept { return g_target_label; }
unsigned int PermissionDialogState::mode() noexcept { return g_mode; }
const std::string& PermissionDialogState::error() noexcept { return g_error; }
const PermissionDialogState::ConfirmCallback&
PermissionDialogState::on_confirm_callback() noexcept { return g_on_confirm; }

void PermissionDialogState::open(std::string title, std::string target_label,
                                  unsigned int initial_mode,
                                  ConfirmCallback on_confirm) {
    g_open = true;
    g_title = std::move(title);
    g_target_label = std::move(target_label);
    g_mode = initial_mode & 07777u;
    g_error.clear();
    g_on_confirm = std::move(on_confirm);
    g_signal.emit();
}

void PermissionDialogState::close() {
    if (!g_open) return;
    g_open = false;
    g_title.clear();
    g_target_label.clear();
    g_mode = 0;
    g_error.clear();
    g_on_confirm = nullptr;
    g_signal.emit();
}

void PermissionDialogState::set_mode(unsigned int mode) {
    const unsigned int masked = mode & 07777u;
    if (g_mode == masked) return;
    g_mode = masked;
    g_signal.emit();
}

void PermissionDialogState::set_error(std::string err) {
    if (g_error == err) return;
    g_error = std::move(err);
    g_signal.emit();
}

jtui::Signal<>& PermissionDialogState::on_changed() noexcept { return g_signal; }

}  // namespace jtcli
