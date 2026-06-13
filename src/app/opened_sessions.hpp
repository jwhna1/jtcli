#pragma once

#include <cstddef>
#include <memory>
#include <string>
#include <vector>

#include "app/connection_store.hpp"
#include "jtui/jtui.hpp"

namespace jtcli {

class Session;

// Multi-tab session model — one entry per tab in the SessionTabBar at the top
// of the workspace. Each Entry holds a shared_ptr<Session> for tabs that are
// connected to a remote host; the pointer is null for empty "new tab"
// landings. Sessions live as long as the tab does, with full backend
// independence: each one runs its own SshSession + TerminalState +
// RemoteMonitor on its own threads, so switching tabs doesn't tear anything
// down.
//
// Lifetime invariants:
//   - close(idx) drops the Entry (and its shared_ptr<Session>); if no other
//     Entry holds a ref (and the user code doesn't either) Session is
//     destroyed synchronously, which signals its threads to exit.
//   - The tab list is never empty — close-of-last auto-inserts a fresh
//     empty Entry, matching browser-tab behavior.
class OpenedSessions {
public:
    struct Entry {
        std::string conn_id;                  // empty = new-tab landing
        std::shared_ptr<Session> session;     // null when conn_id is empty
    };

    [[nodiscard]] static const std::vector<Entry>& tabs() noexcept;
    [[nodiscard]] static std::size_t active_idx() noexcept;

    // The active tab's conn_id, or "" if the active tab is an unfilled
    // new-tab landing.
    [[nodiscard]] static const std::string& active_conn_id() noexcept;

    // The active tab's Session, or nullptr if the active tab is empty.
    // Used by widgets to read live data from the right per-tab state.
    [[nodiscard]] static std::shared_ptr<Session> active_session() noexcept;

    // Bind the process-wide Application reference. Call once early in
    // main() — Session construction (kicked off by open_or_focus) needs
    // it to schedule worker-thread wake-ups. Without attach() the first
    // open_or_focus is a no-op.
    static void attach(jtui::Application& app) noexcept;

    // Mutations. Each emits on_changed exactly once after settling.

    // Append a new empty tab and make it active. Browser "+ tab" gesture —
    // never disturbs any other tab's session.
    static void add_empty_tab();

    // Open a connection in a tab. Resolution order:
    //   1. If the active tab is empty, fill it with a new Session for
    //      this conn (constructor begins the connect on a worker thread).
    //   2. Otherwise append a fresh server tab and activate it.
    // No dedup by conn_id — same host can have multiple concurrent tabs,
    // each its own independent Session (channel + terminal + monitor).
    // Requires attach() to have been called first.
    static void open_or_focus(const Connection& conn);

    // 重新连接当前 active tab。用 active tab 的 conn_id 从 ConnectionStore
    // 取回 Connection,销毁旧 Session,在原 tab 位置上 new Session 启动新
    // 一轮 do_real_connect。终端历史 / 监控数据自然丢(底层连接断了,旧
    // 数据过时)。用户从断线占位 widget 按 Enter 触发。
    // active tab 是 empty landing(无 conn_id)/ ConnectionStore 里没找到
    // 对应 conn_id → no-op。
    static void reconnect_active();

    // Switch active tab. Out-of-range = no-op.
    static void activate(std::size_t idx);

    // Close tab at idx. If it was active, focus shifts to the right
    // neighbour (or the new last tab if idx was last). If the list becomes
    // empty an empty Entry is auto-inserted.
    static void close(std::size_t idx);

    [[nodiscard]] static jtui::Signal<>& on_changed() noexcept;

    OpenedSessions() = delete;
};

}  // namespace jtcli
