#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "jtui/jtui.hpp"

namespace jtcli {

class Session;

// Process-wide state for the terminal find bar (Ctrl+Shift+F / right-click
// "查找"). Single instance because at any moment only one find session is
// open in the active terminal — mirrors the right-click ContextMenu state
// pattern.
//
// Two-tier change notification:
//   - on_open_changed() fires only on open() / close(); main.cpp wires it
//     to a window rebuild so the FindBar widget actually mounts / unmounts.
//   - generation() is bumped on EVERY internal mutation (query / matches /
//     case toggle / current index). FindBar + TerminalView poll it in tick()
//     and only mark_dirty(Paint) — keeps the TextInput focused while the
//     user types and avoids the high-freq rebuild trap (§3.2).
//
// scroll target: next() / prev() write the desired logical row into the
// active session via Session::set_scroll_target_logical_row(). The
// TerminalView reads it on tick and adjusts its scrollback_offset_ to
// bring the row into view, then resets the target.
class TerminalFindState {
public:
    struct Match {
        // Row index in the unified scrollback ++ live-grid logical stream.
        // 0 .. scrollback_lines-1 = scrollback, scrollback_lines .. = live.
        int logical_row {0};
        // Cell-grid column where the match starts (left edge).
        int col {0};
        // Inclusive cell-grid column for the right edge of the last
        // codepoint in the match. Wide chars span 2 cells, so this is
        // computed from the actual cells touched, not codepoint count.
        int end_col {0};
    };

    [[nodiscard]] static bool is_open() noexcept;

    [[nodiscard]] static const std::string& query() noexcept;
    [[nodiscard]] static bool case_sensitive() noexcept;
    [[nodiscard]] static const std::vector<Match>& matches() noexcept;
    [[nodiscard]] static int current_idx() noexcept;
    [[nodiscard]] static std::uint64_t generation() noexcept;

    // Open without a query. Triggers on_open_changed → window rebuild so
    // the FindBar widget mounts. The bar's TextInput then drives set_query.
    static void open();
    static void close();

    // Set the search string. Bumps generation, recomputes matches against
    // the OpenedSessions::active_session() at call time. Empty query ⇒
    // matches cleared, current_idx = -1.
    static void set_query(std::string q);

    static void set_case_sensitive(bool cs);

    // Move current_idx to next / prev (wrap around). Pokes the active
    // session's scroll_target so TerminalView brings the match into view.
    // No-op if matches empty.
    static void next();
    static void prev();

    // Force a rerun of the search against the current active session.
    // Useful when user explicitly hits Enter to re-search after the
    // terminal has produced new output.
    static void recompute();

    [[nodiscard]] static jtui::Signal<>& on_open_changed() noexcept;

    TerminalFindState() = delete;
};

}  // namespace jtcli
