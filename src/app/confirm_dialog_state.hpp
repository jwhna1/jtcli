#pragma once

#include <functional>
#include <string>

#include "jtui/jtui.hpp"

namespace jtcli {

// 通用「危险操作确认」模态状态。FileBrowser 删除/快速删除/未来的
// chmod 等都用这个。结构跟 PromptDialogState 类似(进程级单例 + signal),
// 但没有输入框,只有 message + 取消/确定。
//
// 设计原则:
//   - on_confirm 只在用户点「确定」时调,不会被 close() 触发。
//   - 取消/Esc/scrim click → 直接 close,不调 callback。
//   - dangerous flag:确定按钮用 danger 色而不是 accent,提醒不可逆。
//   - 所有 callback 必须 capture by value(同 §3.11);ConfirmDialog 关闭走
//     window rebuild,触发 open 的 widget 可能已死。
class ConfirmDialogState {
public:
    using ConfirmCallback = std::function<void()>;

    [[nodiscard]] static bool is_open() noexcept;
    [[nodiscard]] static const std::string& title() noexcept;
    [[nodiscard]] static const std::string& message() noexcept;
    [[nodiscard]] static const std::string& confirm_label() noexcept;
    [[nodiscard]] static const std::string& cancel_label() noexcept;
    [[nodiscard]] static bool dangerous() noexcept;
    [[nodiscard]] static const ConfirmCallback& on_confirm_callback() noexcept;

    static void open(std::string title, std::string message,
                      std::string confirm_label, std::string cancel_label,
                      bool dangerous, ConfirmCallback on_confirm);
    static void close();

    [[nodiscard]] static jtui::Signal<>& on_changed() noexcept;

    ConfirmDialogState() = delete;
};

}  // namespace jtcli
