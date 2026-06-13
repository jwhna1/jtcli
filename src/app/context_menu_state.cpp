#include "app/context_menu_state.hpp"

#include <utility>
#include <vector>

namespace jtcli {

namespace {

bool g_open {false};
jtui::PointF g_position {};
std::vector<MenuItem> g_items {};
jtui::Signal<> g_signal {};

}  // namespace

bool ContextMenuState::is_open() noexcept {
    return g_open;
}

jtui::PointF ContextMenuState::position() noexcept {
    return g_position;
}

const std::vector<MenuItem>& ContextMenuState::items() noexcept {
    return g_items;
}

void ContextMenuState::open(jtui::PointF pos,
                              std::vector<MenuItem> items) {
    g_open = true;
    g_position = pos;
    g_items = std::move(items);
    g_signal.emit();
}

void ContextMenuState::close() {
    if (!g_open) return;
    g_open = false;
    g_items.clear();
    g_signal.emit();
}

jtui::Signal<>& ContextMenuState::on_changed() noexcept {
    return g_signal;
}

}  // namespace jtcli
