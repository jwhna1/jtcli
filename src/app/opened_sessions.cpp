#include "app/opened_sessions.hpp"

#include <cstddef>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "app/connection_store.hpp"
#include "app/i18n.hpp"
#include "app/native/file_watcher.hpp"
#include "app/prompt_dialog_state.hpp"
#include "app/session.hpp"
#include "app/ssh/session.hpp"
#include "jtui/jtui.hpp"

namespace jtcli {

namespace {

std::vector<OpenedSessions::Entry> g_tabs{OpenedSessions::Entry{}};
std::size_t g_active{0};
jtui::Signal<> g_signal{};
jtui::Application* g_app{nullptr};

const std::string& empty_string() noexcept {
    static const std::string s;
    return s;
}

// 占位字串里 {user} / {host} 替换 — i18n 表用花括号占位,这里现场替换
// 一次成最终展示文本。出现多次也都替掉。
std::string substitute_two(std::string s,
                            std::string_view k1, std::string_view v1,
                            std::string_view k2, std::string_view v2) {
    auto replace_all = [&](std::string_view key, std::string_view val) {
        std::size_t pos = 0;
        while ((pos = s.find(key, pos)) != std::string::npos) {
            s.replace(pos, key.size(), val);
            pos += val.size();
        }
    };
    replace_all(k1, v1);
    replace_all(k2, v2);
    return s;
}

// 密码错误时把"重新输入密码"对话框拉起来 — 用户填新密码 → 写回
// ConnectionStore → reconnect_active。其它失败分类(DNS/网络/握手/通道)
// 不触发本路径,placeholder 仍走"按 Enter 重连"。
void maybe_prompt_password_for_auth_failed(const std::shared_ptr<Session>& sess) {
    if (sess == nullptr) return;
    if (sess->ssh().state() != SshState::Failed) return;
    if (sess->ssh().error_kind() != SshErrorKind::AuthFailed) return;
    if (sess->connected_auth() != AuthMethod::Password) return;

    const std::string conn_id = sess->conn_id();
    const std::string user = sess->connected_user();
    const std::string host = sess->connected_host();
    const std::string title = tr("ssh.auth.password_prompt.title");
    const std::string label = substitute_two(
        tr("ssh.auth.password_prompt.label"),
        "{user}", user, "{host}", host);

    PromptDialogState::open_password(
        title, label, /*initial=*/"",
        [conn_id](const std::string& new_password) {
            if (new_password.empty()) {
                // 空密码大概率是误确认,让用户继续输入而不是直接重连。
                // tr() 现场取,避免捕获本地化字符串的"瞬时副本"过期。
                PromptDialogState::set_error(tr("ssh.error.auth_failed"));
                return;
            }
            // ConnectionStore::update 按 id 替换。同一 id 找不到(用户期间
            // 删了 connection)→ 静默不重连,占位区保留 Failed 状态。
            const std::vector<Connection>& all = ConnectionStore::all();
            const Connection* found = nullptr;
            for (const auto& c : all) {
                if (c.id == conn_id) { found = &c; break; }
            }
            if (found == nullptr) {
                PromptDialogState::close();
                return;
            }
            Connection updated = *found;
            updated.password = new_password;
            ConnectionStore::update(std::move(updated));
            PromptDialogState::close();
            OpenedSessions::reconnect_active();
        });
}

// Hooks the per-Session SshSession on_state_changed signal so any remote
// state transition (Connecting → Connected, Failed, ...) bubbles up to a
// window rebuild. The closure captures a weak_ptr — if the Session has
// been closed by the time the signal fires, the weak_ptr is empty and we
// skip the work.
void wire_state_change_signal(const std::shared_ptr<Session>& session) {
    std::weak_ptr<Session> wp = session;
    session->ssh().on_state_changed().connect([wp]() {
        auto sess = wp.lock();
        if (sess == nullptr) return;  // session closed mid-flight
        // 失败 + 密码错误时自动弹密码窗(签到点比 g_signal.emit 早,保证用户
        // 看到的下一帧已经带上对话框,不会先闪一下"按 Enter 重连"占位)。
        maybe_prompt_password_for_auth_failed(sess);
        g_signal.emit();
    });
}

}  // namespace

const std::vector<OpenedSessions::Entry>& OpenedSessions::tabs() noexcept {
    return g_tabs;
}

std::size_t OpenedSessions::active_idx() noexcept {
    return g_active;
}

const std::string& OpenedSessions::active_conn_id() noexcept {
    if (g_active >= g_tabs.size()) return empty_string();
    return g_tabs[g_active].conn_id;
}

std::shared_ptr<Session> OpenedSessions::active_session() noexcept {
    if (g_active >= g_tabs.size()) return nullptr;
    return g_tabs[g_active].session;
}

void OpenedSessions::attach(jtui::Application& app) noexcept {
    g_app = &app;
}

void OpenedSessions::add_empty_tab() {
    g_tabs.push_back(Entry{});
    g_active = g_tabs.size() - 1;
    g_signal.emit();
}

void OpenedSessions::open_or_focus(const Connection& conn) {
    if (g_app == nullptr) return;  // attach() never called — refuse

    // 行为改变 (2026-05-12):去掉了"同 conn_id 聚焦已有 tab"的 dedup 路径。
    // 主流 SSH 客户端允许同一台远程主机并行多 tab — 实际运维场景
    // 一个 tab 看实时日志、另一个 tab 做维护操作。OpenedSessions 不再为
    // 用户做"已经开过就别再开"决策,允许多 tab 同 conn_id 共存,每个 tab
    // 是独立 Session(独立 channel + 独立 TerminalState + 独立 RemoteMonitor)。

    // Build a Session for the connection — constructor immediately kicks
    // off the connect on a worker thread.
    auto session = std::make_shared<Session>(*g_app, conn);
    wire_state_change_signal(session);

    // 1) Reuse the active tab if it's still an unfilled landing — 减少
    //    "先点 + 再点 connection"两步流程的视觉跳动。
    if (g_active < g_tabs.size() && g_tabs[g_active].conn_id.empty()) {
        g_tabs[g_active].conn_id = conn.id;
        g_tabs[g_active].session = std::move(session);
        g_signal.emit();
        return;
    }

    // 2) Otherwise append a new server tab and activate it.
    g_tabs.push_back(Entry{conn.id, std::move(session)});
    g_active = g_tabs.size() - 1;
    g_signal.emit();
}

void OpenedSessions::reconnect_active() {
    if (g_app == nullptr) return;
    if (g_active >= g_tabs.size()) return;
    const std::string conn_id = g_tabs[g_active].conn_id;
    if (conn_id.empty()) return;  // empty landing,没东西可重连

    // 从 ConnectionStore 找回 Connection 信息。如果用户在断线期间把这条
    // connection 从列表里删了 → 找不到,放弃重连(老 session 仍在,Failed
    // 占位继续显示)。
    const Connection* found = nullptr;
    for (const auto& c : ConnectionStore::all()) {
        if (c.id == conn_id) { found = &c; break; }
    }
    if (found == nullptr) return;

    // 销毁老 Session 通过 shared_ptr 替换 — 析构会触发 teardown_locked +
    // worker 线程退出(可能短暂 hang 在 OS recv 上,跟原 close 路径一致)。
    // 然后 new Session 立刻拉起新连接,占用同 tab 位置 + 同 conn_id。
    // 终端历史 / 监控数据自然丢(底层 channel 已经断,旧数据本就过时)。
    auto session = std::make_shared<Session>(*g_app, *found);
    wire_state_change_signal(session);
    g_tabs[g_active].session = std::move(session);
    g_signal.emit();
}

void OpenedSessions::activate(std::size_t idx) {
    if (idx >= g_tabs.size() || idx == g_active) return;
    g_active = idx;
    g_signal.emit();
}

void OpenedSessions::close(std::size_t idx) {
    if (idx >= g_tabs.size()) return;
    // 关 tab 前先通知 FileWatcher 清掉该 session 名下所有监听条目,
    // 避免 watcher 拿失效 weak_ptr 在 1s 内多空转一轮 (weak_ptr.expired
    // 也能兜底 GC,但主动清更及时)。empty session entry 的 conn_id 是空串
    // 不会误清别人的。
    if (auto& sess = g_tabs[idx].session) {
        FileWatcher::unregister_session(sess->conn_id());
    }
    const bool was_active = (idx == g_active);
    g_tabs.erase(g_tabs.begin() + static_cast<std::ptrdiff_t>(idx));

    if (g_tabs.empty()) {
        g_tabs.push_back(Entry{});
        g_active = 0;
    } else if (was_active) {
        g_active = (idx < g_tabs.size()) ? idx : (g_tabs.size() - 1);
    } else if (idx < g_active) {
        --g_active;
    }
    g_signal.emit();
}

jtui::Signal<>& OpenedSessions::on_changed() noexcept {
    return g_signal;
}

}  // namespace jtcli
