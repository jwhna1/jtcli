#pragma once

#include <vector>

#include "app/widgets/context_menu.hpp"
#include "jtui/jtui.hpp"

namespace jtcli {

// Process-wide state for the right-click context menu. Shared between
// terminal and file browser (and any future widget needing a context
// menu) — only one menu is shown at a time, so a single singleton is the
// natural fit. Lives at process scope because main.cpp wires its
// on_changed signal to a window rebuild before build_main_window has any
// way to know about it.
//
// open(pos, items) records the click position + items + emits signal so
// main.cpp can rebuild the window with the menu layer appended. close()
// drops the state + emits signal.
class ContextMenuState {
public:
    [[nodiscard]] static bool is_open() noexcept;
    [[nodiscard]] static jtui::PointF position() noexcept;
    [[nodiscard]] static const std::vector<MenuItem>& items() noexcept;

    static void open(jtui::PointF pos, std::vector<MenuItem> items);
    static void close();

    [[nodiscard]] static jtui::Signal<>& on_changed() noexcept;

    ContextMenuState() = delete;
};

}  // namespace jtcli
