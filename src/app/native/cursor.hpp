#pragma once

namespace jtcli {

// 鼠标 cursor 形状切换。Win32 ::SetCursor 包装,跟 jtui 框架解耦 — jtui
// WM_MOUSEMOVE 路径没 hook WM_SETCURSOR,但 widget 在 on_mouse_move 里
// 直接调 ::SetCursor 在 Win32 上是合法做法:鼠标在 widget 内每次 mousemove
// 都会被设上,移出后 WM_SETCURSOR 由 DefWindowProc 自动复位到 window class
// 默认 cursor(箭头),无需我们清理。
//
// 暴露:水平双向箭头(列宽 / 纵向 splitter)+ 垂直双向箭头(横向 splitter)。
// 后续可加斜向 / hand 等按需扩展。非 Windows 平台 stub 无操作。

// true: cursor 切到 IDC_SIZEWE(↔ 双向横向箭头)。
// false: cursor 切回 IDC_ARROW(普通箭头)— 在 widget 内但不命中拖拽热区
//        时调,避免上一次 SIZEWE 残留。
void set_horizontal_resize_cursor(bool on);

// true: cursor 切到 IDC_SIZENS(↕ 双向纵向箭头)。给横向 splitter(上下拖)用。
// false: 切回 IDC_ARROW。
void set_vertical_resize_cursor(bool on);

}  // namespace jtcli
