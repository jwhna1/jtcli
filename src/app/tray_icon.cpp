#include "app/tray_icon.hpp"

#if defined(_WIN32)

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>

namespace jtcli {

// 前向声明 — anon ns 内的 tray_wndproc 要回调外部命名空间这个函数。
void show_main_window();

namespace {

// WM_APP 起步是给应用自定义消息保留的范围,Shell_NotifyIcon 把这个值
// 当作 callback 消息回吐到我们 message-only window 的 wndproc。
constexpr UINT kTrayCallbackMsg = WM_APP + 1;
constexpr UINT kTrayIconId = 1;

// 右键菜单项 id。
constexpr UINT kMenuShow = 1001;
constexpr UINT kMenuQuit = 1002;

HWND g_msg_hwnd {nullptr};
NOTIFYICONDATAW g_nid {};
HMENU g_popup_menu {nullptr};
bool g_active {false};

// EnumThreadWindows 回调:把 jtUI.Window restore + 提前面。lparam 不用。
BOOL CALLBACK bring_jtui_to_front(HWND hwnd, LPARAM /*lparam*/) {
    wchar_t cls[64] = {};
    GetClassNameW(hwnd, cls, 64);
    if (wcscmp(cls, L"jtUI.Window") == 0) {
        if (IsIconic(hwnd)) {
            ShowWindow(hwnd, SW_RESTORE);
        } else {
            ShowWindow(hwnd, SW_SHOW);
        }
        // SetForegroundWindow 在另一个进程刚刚 alt-tab 走的时候会被
        // Win 拒绝(防止焦点抢夺),AttachThreadInput 是公认的 workaround:
        // 把目标窗口的 GUI 输入队列短暂跟自己挂上,SetForegroundWindow
        // 就能成功。
        DWORD fg_thread = GetWindowThreadProcessId(GetForegroundWindow(), nullptr);
        DWORD this_thread = GetCurrentThreadId();
        if (fg_thread != 0 && fg_thread != this_thread) {
            AttachThreadInput(this_thread, fg_thread, TRUE);
            SetForegroundWindow(hwnd);
            AttachThreadInput(this_thread, fg_thread, FALSE);
        } else {
            SetForegroundWindow(hwnd);
        }
        BringWindowToTop(hwnd);
    }
    return TRUE;
}

LRESULT CALLBACK tray_wndproc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    if (msg == kTrayCallbackMsg) {
        const UINT event = LOWORD(lparam);
        switch (event) {
        case WM_LBUTTONUP:
        case NIN_SELECT:
        case NIN_KEYSELECT:
            show_main_window();
            return 0;
        case WM_RBUTTONUP:
        case WM_CONTEXTMENU: {
            POINT pt;
            GetCursorPos(&pt);
            // SetForegroundWindow 让 TrackPopupMenu 的"点别处自动关闭"
            // 行为生效,否则菜单弹出后点托盘外不会关。msdn KB:135788。
            SetForegroundWindow(hwnd);
            const UINT cmd = TrackPopupMenu(
                g_popup_menu,
                TPM_RIGHTBUTTON | TPM_RETURNCMD | TPM_NONOTIFY,
                pt.x, pt.y, 0, hwnd, nullptr);
            PostMessageW(hwnd, WM_NULL, 0, 0);  // KB135788 的 dummy 消息
            if (cmd == kMenuShow) {
                show_main_window();
            } else if (cmd == kMenuQuit) {
                // 让主消息泵收到 WM_QUIT 退出 — Application::run 会
                // return,然后 destroy_tray_icon 在 main 内被调用。
                PostQuitMessage(0);
            }
            return 0;
        }
        default:
            break;
        }
    }
    // 处理 explorer.exe 重启后的图标重建消息。Win 会向所有 top-level
    // 窗口广播 "TaskbarCreated";message-only 窗口默认不在广播范围内,
    // 不过即使收到了,我们 NIM_ADD 重新添加也无害。
    static const UINT kTaskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
    if (msg == kTaskbarCreated && g_active) {
        Shell_NotifyIconW(NIM_ADD, &g_nid);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wparam, lparam);
}

bool register_msg_class() {
    static bool registered = false;
    if (registered) return true;
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = tray_wndproc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"jtcli.TrayMsg";
    if (RegisterClassExW(&wc) == 0) {
        if (GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
            return false;
        }
    }
    registered = true;
    return true;
}

}  // namespace

void show_main_window() {
    EnumThreadWindows(GetCurrentThreadId(), bring_jtui_to_front, 0);
}

void init_tray_icon() {
    if (g_active) return;
    if (!register_msg_class()) return;

    g_msg_hwnd = CreateWindowExW(
        0, L"jtcli.TrayMsg", L"", 0,
        0, 0, 0, 0,
        HWND_MESSAGE, nullptr,
        GetModuleHandleW(nullptr), nullptr);
    if (g_msg_hwnd == nullptr) return;

    g_popup_menu = CreatePopupMenu();
    if (g_popup_menu != nullptr) {
        AppendMenuW(g_popup_menu, MF_STRING, kMenuShow, L"显示 JTcli");
        AppendMenuW(g_popup_menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(g_popup_menu, MF_STRING, kMenuQuit, L"退出 JTcli");
    }

    g_nid = NOTIFYICONDATAW{};
    g_nid.cbSize = sizeof(g_nid);
    g_nid.hWnd = g_msg_hwnd;
    g_nid.uID = kTrayIconId;
    g_nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    g_nid.uCallbackMessage = kTrayCallbackMsg;
    g_nid.hIcon = reinterpret_cast<HICON>(LoadImageW(
        GetModuleHandleW(nullptr), MAKEINTRESOURCEW(1), IMAGE_ICON,
        GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON),
        LR_DEFAULTCOLOR | LR_SHARED));
    // szTip 是 wchar_t[128]; wcsncpy_s 比 wcscpy_s 更稳,避免越界。
    const wchar_t kTip[] = L"JTcli";
    wcsncpy_s(g_nid.szTip, sizeof(g_nid.szTip) / sizeof(wchar_t),
               kTip, _TRUNCATE);

    if (Shell_NotifyIconW(NIM_ADD, &g_nid) != FALSE) {
        // 切到 V4 行为(支持 NIN_SELECT 而不只是 WM_LBUTTONUP)。
        g_nid.uVersion = NOTIFYICON_VERSION_4;
        Shell_NotifyIconW(NIM_SETVERSION, &g_nid);
        g_active = true;
    }
}

void destroy_tray_icon() {
    if (!g_active) return;
    Shell_NotifyIconW(NIM_DELETE, &g_nid);
    if (g_popup_menu != nullptr) {
        DestroyMenu(g_popup_menu);
        g_popup_menu = nullptr;
    }
    if (g_msg_hwnd != nullptr) {
        DestroyWindow(g_msg_hwnd);
        g_msg_hwnd = nullptr;
    }
    g_active = false;
}

}  // namespace jtcli

#else  // !_WIN32

namespace jtcli {
void init_tray_icon() {}
void destroy_tray_icon() {}
void show_main_window() {}
}

#endif
