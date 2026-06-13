#pragma once

#include "jtui/jtui.hpp"

namespace jtcli {

// 「设置」模态状态。集中切换主题 / 语言 / 默认打开方式 / 自动回传。
// 内容现挂在 Manager 单例 (Theme / LocaleManager / DefaultOpenModeManager /
// AutoUploadManager),Dialog 只是渲染层 + 转发点击 → Manager::set。
class SettingsDialogState {
public:
    [[nodiscard]] static bool is_open() noexcept;
    static void open();
    static void close();
    [[nodiscard]] static jtui::Signal<>& on_changed() noexcept;

    SettingsDialogState() = delete;
};

}  // namespace jtcli
