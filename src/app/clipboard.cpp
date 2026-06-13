#include "app/clipboard.hpp"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include <string>
#include <vector>

namespace jtcli {

#if defined(_WIN32)

std::string read_clipboard_text() {
    if (!OpenClipboard(nullptr)) return {};

    std::string out;
    if (HANDLE handle = GetClipboardData(CF_UNICODETEXT); handle != nullptr) {
        if (const auto* wide = static_cast<const wchar_t*>(GlobalLock(handle));
            wide != nullptr) {
            const int needed = WideCharToMultiByte(
                CP_UTF8, 0, wide, -1, nullptr, 0, nullptr, nullptr);
            if (needed > 1) {
                std::vector<char> buf(static_cast<std::size_t>(needed));
                WideCharToMultiByte(
                    CP_UTF8, 0, wide, -1, buf.data(), needed, nullptr, nullptr);
                // -1 to drop the trailing NUL that WideCharToMultiByte emits.
                out.assign(buf.data(), static_cast<std::size_t>(needed - 1));
            }
            GlobalUnlock(handle);
        }
    }
    CloseClipboard();
    return out;
}

void write_clipboard_text(const std::string& utf8) {
    // Compute wide length first (includes terminating NUL).
    const int wide_len = MultiByteToWideChar(
        CP_UTF8, 0, utf8.c_str(), -1, nullptr, 0);
    if (wide_len <= 0) return;

    if (!OpenClipboard(nullptr)) return;
    EmptyClipboard();

    // GMEM_MOVEABLE is required by SetClipboardData per docs; ownership
    // passes to the clipboard on success.
    HGLOBAL handle = GlobalAlloc(
        GMEM_MOVEABLE,
        static_cast<SIZE_T>(wide_len) * sizeof(wchar_t));
    if (handle != nullptr) {
        if (auto* dst = static_cast<wchar_t*>(GlobalLock(handle));
            dst != nullptr) {
            MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), -1, dst, wide_len);
            GlobalUnlock(handle);
            if (SetClipboardData(CF_UNICODETEXT, handle) == nullptr) {
                // SetClipboardData failed — we still own the memory.
                GlobalFree(handle);
            }
        } else {
            GlobalFree(handle);
        }
    }
    CloseClipboard();
}

#else

std::string read_clipboard_text() { return {}; }
void write_clipboard_text(const std::string& /*utf8*/) {}

#endif

}  // namespace jtcli
