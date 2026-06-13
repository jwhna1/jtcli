#pragma once

#include <functional>
#include <string>

#include "jtui/jtui.hpp"

namespace jtcli {

// Generic single-line prompt-input modal. Used by the file browser for
// "新建文件夹" / "重命名" and any future flow that just needs a name from
// the user. Process-scope singleton so main.cpp can wire on_changed to
// the window rebuild before we know who'll open it.
//
// Lifecycle:
//   open(title, label, initial, on_confirm)
//     → emits on_changed → main.cpp posts a window rebuild
//     → PromptDialog widget mounts (centered card)
//   user types → confirms (Enter / OK button)
//     → callback runs with the entered text
//     → callback is responsible for closing on success (it might want to
//       keep the dialog open on validation error, e.g. empty name)
//   user cancels (Esc / Cancel / scrim click) → close()
//
// The on_confirm callback receives the trimmed text. v1 has no inline
// error display — callbacks that want to communicate failure can call
// set_error(...) and skip close(); the next paint shows the error band
// under the input.
class PromptDialogState {
public:
    using ConfirmCallback = std::function<void(const std::string&)>;

    [[nodiscard]] static bool is_open() noexcept;
    [[nodiscard]] static const std::string& title() noexcept;
    [[nodiscard]] static const std::string& label() noexcept;
    [[nodiscard]] static const std::string& initial_value() noexcept;
    [[nodiscard]] static const std::string& error() noexcept;
    // true 时 PromptDialog 给 TextInput 调 set_password,字符显示成 dot —
    // 给"密码错误重输"这种敏感字段用。
    [[nodiscard]] static bool is_password() noexcept;
    [[nodiscard]] static const ConfirmCallback& on_confirm_callback() noexcept;

    static void open(std::string title, std::string label,
                      std::string initial, ConfirmCallback on_confirm);
    // 密码模式版 — 跟 open() 同语义,只是 TextInput 走密码遮蔽。
    static void open_password(std::string title, std::string label,
                                std::string initial, ConfirmCallback on_confirm);
    // Set inline error band (e.g. "directory exists"). Dialog stays open.
    static void set_error(std::string err);
    static void close();

    [[nodiscard]] static jtui::Signal<>& on_changed() noexcept;

    PromptDialogState() = delete;
};

}  // namespace jtcli
