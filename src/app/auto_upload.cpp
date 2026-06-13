#include "app/auto_upload.hpp"

namespace jtcli {

namespace {

bool g_enabled {true};
jtui::Signal<bool> g_signal;

}  // namespace

bool AutoUploadManager::current() noexcept {
    return g_enabled;
}

void AutoUploadManager::set(bool enabled) {
    if (g_enabled == enabled) {
        return;
    }
    g_enabled = enabled;
    g_signal.emit(enabled);
}

jtui::Signal<bool>& AutoUploadManager::on_changed() noexcept {
    return g_signal;
}

}  // namespace jtcli
