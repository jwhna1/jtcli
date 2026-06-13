#include "app/settings_dialog_state.hpp"

namespace jtcli {

namespace {

bool g_open {false};
jtui::Signal<> g_signal {};

}  // namespace

bool SettingsDialogState::is_open() noexcept { return g_open; }

void SettingsDialogState::open() {
    if (g_open) return;
    g_open = true;
    g_signal.emit();
}

void SettingsDialogState::close() {
    if (!g_open) return;
    g_open = false;
    g_signal.emit();
}

jtui::Signal<>& SettingsDialogState::on_changed() noexcept { return g_signal; }

}  // namespace jtcli
