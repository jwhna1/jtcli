#pragma once

#include "app/settings.hpp"
#include "jtui/jtui.hpp"

namespace jtcli {

// 进程级"默认打开方式"偏好。承载 Settings::default_open_mode 的运行时
// 状态 + on_changed 信号,供 FileBrowser 双击逻辑 / 右键菜单二级 sub-menu
// 共同读写。set 时不持久化(由 main.cpp 接 on_changed → save_settings)。
class DefaultOpenModeManager {
public:
    [[nodiscard]] static DefaultOpenMode current() noexcept;
    static void set(DefaultOpenMode mode);

    [[nodiscard]] static jtui::Signal<DefaultOpenMode>& on_changed() noexcept;

    DefaultOpenModeManager() = delete;
};

}  // namespace jtcli
