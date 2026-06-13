#include "app/default_open_mode.hpp"

namespace jtcli {

namespace {

DefaultOpenMode g_current {DefaultOpenMode::System};
jtui::Signal<DefaultOpenMode> g_signal;

}  // namespace

DefaultOpenMode DefaultOpenModeManager::current() noexcept {
    return g_current;
}

void DefaultOpenModeManager::set(DefaultOpenMode mode) {
    if (g_current == mode) {
        return;
    }
    g_current = mode;
    g_signal.emit(mode);
}

jtui::Signal<DefaultOpenMode>& DefaultOpenModeManager::on_changed() noexcept {
    return g_signal;
}

}  // namespace jtcli
