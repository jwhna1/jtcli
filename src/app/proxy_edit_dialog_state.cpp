#include "app/proxy_edit_dialog_state.hpp"

namespace jtcli {

namespace {

bool g_open {false};
std::string g_editing_id{};
jtui::Signal<> g_signal{};

}  // namespace

bool ProxyEditDialogState::is_open() noexcept { return g_open; }

void ProxyEditDialogState::open() {
    g_editing_id.clear();
    if (g_open) {
        g_signal.emit();
        return;
    }
    g_open = true;
    g_signal.emit();
}

void ProxyEditDialogState::open_for_edit(std::string proxy_id) {
    g_editing_id = std::move(proxy_id);
    if (g_open) {
        g_signal.emit();
        return;
    }
    g_open = true;
    g_signal.emit();
}

void ProxyEditDialogState::close() {
    if (!g_open) return;
    g_open = false;
    g_editing_id.clear();
    g_signal.emit();
}

const std::string& ProxyEditDialogState::editing_id() noexcept {
    return g_editing_id;
}

jtui::Signal<>& ProxyEditDialogState::on_changed() noexcept { return g_signal; }

}  // namespace jtcli
