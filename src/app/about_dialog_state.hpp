#pragma once

#include "jtui/jtui.hpp"

namespace jtcli {

// 「关于」模态状态。只有 open / close 两态,内容(版本 / 作者 / 链接) 全部
// 编译期常量,不需要 setter。
class AboutDialogState {
public:
    [[nodiscard]] static bool is_open() noexcept;
    static void open();
    static void close();
    [[nodiscard]] static jtui::Signal<>& on_changed() noexcept;

    AboutDialogState() = delete;
};

}  // namespace jtcli
