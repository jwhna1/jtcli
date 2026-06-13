#pragma once

#include <string>

namespace jtcli {

// Modal "open file" picker. Returns the selected path as UTF-8, or an empty
// string on cancel / failure / unsupported platform. Windows-only impl;
// other platforms (mingw-cross) return empty so the dialog button is a
// safe no-op in dev builds.
[[nodiscard]] std::string pick_file_open();

// Modal "save file" picker. `default_name` seeds the filename field —
// downloads pre-fill with the remote file's leaf name so the user can
// just hit Save. Returns the chosen full path as UTF-8, or empty on
// cancel / unsupported platform.
[[nodiscard]] std::string pick_file_save(const std::string& default_name);

// 用系统默认关联程序打开一个文件 (Win32 ShellExecuteW verb=open)。
// 返回 true 表示已发出打开请求 (实际编辑器会在用户机器上启动)。
bool shell_open_file(const std::string& path);

// 取系统临时目录路径 (UTF-8),典型 C:\Users\X\AppData\Local\Temp\jtcli\。
// 不存在自动创建。失败 / 非 Win32 返回空字符串。
[[nodiscard]] std::string temp_dir_for_jtcli();

}  // namespace jtcli
