#pragma once

#include <string>

#include "jtui/jtui.hpp"

namespace jtcli {

// Windows shell association 文件图标 — 跟 Windows 资源管理器同款体验。
// SHGetFileInfoW + SHGFI_USEFILEATTRIBUTES 仅按扩展名查注册表
// 关联程序拿图标,不需要文件本地存在,所以 SFTP 远端文件也能用。
//
// 实现策略:
//   - SHGFI_SMALLICON 拿 16×16 标准小图标。
//   - GetIconInfo + GetDIBits 把 HICON 读成 BGRA buffer。
//   - 32-bit icon 自带 alpha;24-bit + mask 路径用 hbmMask 合成 alpha。
//   - 预乘 alpha → D2D PREMULTIPLIED mode,jtui::PixelBuffer 直接喂。
//   - 进程级 unordered_map<ext, PixelBuffer> 缓存,首次调拿一次后零成本。
//   - HICON 转换完立刻 DestroyIcon,不留 GDI 句柄泄漏(只留 BGRA buffer)。
//
// Linux / mingw-cross / 非 Win32:全部返回 nullptr,caller 走自绘 fallback。

// 当前平台是否支持系统图标(只在 Win32 build 下为 true)。
[[nodiscard]] bool native_file_icons_available() noexcept;

// 文件夹图标(系统统一一份,所有目录共用)。lazy 拿,失败返回 nullptr。
// 返回的 PixelBuffer 由进程级缓存持有,caller 不持有所有权。
[[nodiscard]] const jtui::PixelBuffer* native_folder_icon();

// 按扩展名(小写,不带点)拿文件图标。空字符串/未知 ext 也行 — Windows
// 会回落到默认"未知文件"图标。返回的 PixelBuffer 由进程级缓存持有。
[[nodiscard]] const jtui::PixelBuffer*
native_file_icon_for_ext(const std::string& ext_lc);

}  // namespace jtcli
