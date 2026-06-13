#pragma once

#include "jtui/jtui.hpp"

namespace jtcli {

// 拿到嵌入的 APPICON_PNG (512x512 RGBA) 解码后的像素缓冲。
// 第一次调用走 GDI+ 解码 + cache,后续 O(1) 返回同一份 shared_ptr。
// 解码失败(资源缺失 / GDI+ 未初始化)返回空 PixelBuffer; 调用方画一个
// 占位色块即可。
const jtui::PixelBuffer& app_icon_pixels();

}  // namespace jtcli
