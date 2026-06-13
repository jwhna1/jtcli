#include "app/native/cursor.hpp"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace jtcli {

#if defined(_WIN32)

void set_horizontal_resize_cursor(bool on) {
    // LoadCursor 拿系统 cursor 是免费的(系统 share 句柄,不需要 DestroyCursor)。
    // 每次 WM_MOUSEMOVE 都 LoadCursor + SetCursor 在 Win32 标准做法里完全 OK,
    // 性能可忽略 — Win32 内部 LoadCursor(NULL, IDC_*) 走预加载缓存。
    HCURSOR cur = ::LoadCursor(nullptr, on ? IDC_SIZEWE : IDC_ARROW);
    if (cur != nullptr) {
        ::SetCursor(cur);
    }
}

void set_vertical_resize_cursor(bool on) {
    HCURSOR cur = ::LoadCursor(nullptr, on ? IDC_SIZENS : IDC_ARROW);
    if (cur != nullptr) {
        ::SetCursor(cur);
    }
}

#else

void set_horizontal_resize_cursor(bool /*on*/) {}
void set_vertical_resize_cursor(bool /*on*/) {}

#endif

}  // namespace jtcli
