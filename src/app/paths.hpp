#pragma once

#include <filesystem>

namespace jtcli {

// `<exe-dir>/config`. Portable layout — config + connections live next to the
// executable, not in %APPDATA% / XDG. The directory is not created here;
// callers that write into it should `create_directories` themselves.
[[nodiscard]] std::filesystem::path config_dir();

// `<exe-dir>/config/known_hosts`。OpenSSH 兼容格式,可以跟系统 SSH 共享条
// 目(用户也能手动粘贴 ssh-keyscan 输出)。SshSession 在 handshake 之后
// 用它做 hostkey 校验,首次连接 / 指纹变化都会弹模态对话框让用户决定。
[[nodiscard]] std::filesystem::path known_hosts_path();

}  // namespace jtcli
