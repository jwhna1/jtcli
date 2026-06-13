#include "app/deploy_catalog_state.hpp"

namespace jtcli {

namespace {
bool g_open {false};
jtui::Signal<> g_signal {};
}  // namespace

bool DeployCatalogState::is_open() noexcept { return g_open; }

void DeployCatalogState::open() {
    if (g_open) return;
    g_open = true;
    g_signal.emit();
}

void DeployCatalogState::close() {
    if (!g_open) return;
    g_open = false;
    g_signal.emit();
}

jtui::Signal<>& DeployCatalogState::on_changed() noexcept { return g_signal; }

}  // namespace jtcli
