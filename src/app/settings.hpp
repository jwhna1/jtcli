#pragma once

#include "app/i18n.hpp"
#include "jtui/jtui.hpp"

namespace jtcli {

// 双击远端文件时的默认打开方式。System = 下载 temp + Windows 关联程序
// (ShellExecute open);Editor = 内置 EditorView (sftp 直接读写,不下载本地)。
// 用户通过 FileBrowser 右键菜单「打开方式 ▸」二级子菜单切换。
enum class DefaultOpenMode {
    System,
    Editor,
};

struct Settings {
    jtui::theme::ThemeMode theme {jtui::theme::ThemeMode::Dark};
    Locale locale {Locale::ZhCN};
    DefaultOpenMode default_open_mode {DefaultOpenMode::System};
    // 系统默认编辑器打开远端文件后,后台 watcher 监听本地 temp 文件 mtime/size,
    // 改动时静默 sftp_upload 回传覆盖远端。默认开启。
    bool auto_upload_after_save {true};
};

[[nodiscard]] Settings load_settings();
void save_settings(const Settings& s);

}  // namespace jtcli
