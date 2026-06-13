#pragma once

#include <optional>
#include <string>

#include "app/connection_store.hpp"
#include "jtui/jtui.hpp"

namespace jtcli {

// Open / close + mode state for the connection modal. Same dialog renders
// either as "新建连接" (create new) or "编辑连接" (edit existing) — the only
// difference is the title, the field pre-fill, and the confirm path
// (ConnectionStore::add vs update). Lives at process scope because main.cpp
// wires its on_changed signal to a window rebuild before build_main_window
// has any way to know about it.
class NewConnectionDialogState {
public:
    // 左侧 section list 4 类。Ssh = 现有 General + Auth 内容,Proxy = 全局
    // 代理库选择 + 增删改, Terminal / Tunnel 暂为 placeholder (v1.1.0)。
    enum class Section { Ssh, Terminal, Proxy, Tunnel };

    [[nodiscard]] static bool is_open() noexcept;
    [[nodiscard]] static bool is_editing() noexcept;
    [[nodiscard]] static const std::optional<Connection>& editing() noexcept;

    static void open();
    static void open_for_edit(Connection existing);
    static void close();

    // selected_section: dialog 期间唯一的"哪个 panel 当前显示"。setter 不
    // emit signal,因为 panel 切换走 widget set_visible 而非整 dialog rebuild
    // —— 重建会让所有 TextInput 重置,用户已填字段全部丢失。
    [[nodiscard]] static Section selected_section() noexcept;
    static void set_selected_section(Section s) noexcept;

    // staged_proxy_id: 用户在代理 panel 选了"使用某代理"但还没点最外层确定
    // 之前的临时选择。confirm 时写入 Connection.proxy_id, cancel 时丢弃。
    // dialog open 时初始化为 editing.proxy_id (edit 模式) 或 "" (new 模式)。
    [[nodiscard]] static const std::string& staged_proxy_id() noexcept;
    static void set_staged_proxy_id(std::string id) noexcept;

    [[nodiscard]] static jtui::Signal<>& on_changed() noexcept;

    NewConnectionDialogState() = delete;
};

// Append the modal layer (scrim + card + form + buttons) to `root` if the
// state says it's open. No-op otherwise. Always called from build_main_window
// AFTER all the regular page widgets so the modal sits on top in z-order.
void append_new_connection_modal(jtui::Panel& root, float win_w, float win_h);

}  // namespace jtcli
