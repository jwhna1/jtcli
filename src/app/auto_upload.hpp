#pragma once

#include "jtui/jtui.hpp"

namespace jtcli {

// 进程级"保存后自动回传"偏好。承载 Settings::auto_upload_after_save 的
// 运行时状态 + on_changed 信号,FileWatcher 每次检测到本地 mtime 变化前
// 都会读一次 current() 决定是否上传。set 时不持久化(由 main.cpp 接
// on_changed → save_settings)。
class AutoUploadManager {
public:
    [[nodiscard]] static bool current() noexcept;
    static void set(bool enabled);

    [[nodiscard]] static jtui::Signal<bool>& on_changed() noexcept;

    AutoUploadManager() = delete;
};

}  // namespace jtcli
