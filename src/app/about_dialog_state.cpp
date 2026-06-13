#include "app/about_dialog_state.hpp"

namespace jtcli {

namespace {

bool g_open {false};
jtui::Signal<> g_signal {};

}  // namespace

bool AboutDialogState::is_open() noexcept { return g_open; }

void AboutDialogState::open() {
    if (g_open) return;
    g_open = true;
    g_signal.emit();
}

void AboutDialogState::close() {
    if (!g_open) return;
    g_open = false;
    g_signal.emit();
}

jtui::Signal<>& AboutDialogState::on_changed() noexcept { return g_signal; }

}  // namespace jtcli
