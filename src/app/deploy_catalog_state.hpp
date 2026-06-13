#pragma once

// "全部部署项" 列表 modal 的开/关状态。
// 点击 sidebar 的「查看全部」时打开,modal 列出所有 recipe 卡片。
// 用户在 modal 内点单张卡的部署按钮 → 关 catalog → 走 DeployWizardState::open。
// Author: 曾能混 <jwhna1@gmail.com>

#include "jtui/jtui.hpp"

namespace jtcli {

class DeployCatalogState {
public:
    [[nodiscard]] static bool is_open() noexcept;
    static void open();
    static void close();
    [[nodiscard]] static jtui::Signal<>& on_changed() noexcept;

    DeployCatalogState() = delete;
};

}  // namespace jtcli
