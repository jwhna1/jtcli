#pragma once

#include <cstdint>
#include <functional>
#include <string>

#include "jtui/jtui.hpp"

namespace jtcli {

// 文件权限编辑模态(chmod)。结构跟 PromptDialogState / ConfirmDialogState
// 同款进程级单例 + signal,但承载的状态是 owner/group/other × rwx 9 个
// 复选位 + 文本框可编辑数字 mode (0644 这种),两边互绑。
//
// 设计:
//   - mode_ 用 unsigned 存 12 个 bit (低 9 = rwx,高 3 = setuid/setgid/sticky
//     先不暴露,保留)。callback 拿 mode 做 sftp_chmod。
//   - title / target_label 给对话框显示「正在修改:/path/to/file」。
//   - 所有 callback capture by value (§3.11):dialog 关闭会 rebuild,
//     widget 可能已死。
class PermissionDialogState {
public:
    using ConfirmCallback = std::function<void(unsigned int /*mode*/)>;

    [[nodiscard]] static bool is_open() noexcept;
    [[nodiscard]] static const std::string& title() noexcept;
    [[nodiscard]] static const std::string& target_label() noexcept;
    [[nodiscard]] static unsigned int mode() noexcept;
    [[nodiscard]] static const std::string& error() noexcept;
    [[nodiscard]] static const ConfirmCallback& on_confirm_callback() noexcept;

    static void open(std::string title, std::string target_label,
                      unsigned int initial_mode, ConfirmCallback on_confirm);
    static void close();
    static void set_mode(unsigned int mode);
    static void set_error(std::string err);

    [[nodiscard]] static jtui::Signal<>& on_changed() noexcept;

    PermissionDialogState() = delete;
};

}  // namespace jtcli
