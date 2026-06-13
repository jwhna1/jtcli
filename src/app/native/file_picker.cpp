#include "app/native/file_picker.hpp"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <commdlg.h>
#include <shellapi.h>
#endif

#include <filesystem>
#include <string>
#include <system_error>
#include <vector>

namespace jtcli {

#if defined(_WIN32)

std::string pick_file_open() {
    wchar_t buffer[MAX_PATH] = L"";

    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = nullptr;
    ofn.lpstrFile = buffer;
    ofn.nMaxFile = MAX_PATH;
    // No filter — keys can be in any extension (id_rsa, id_ed25519, .pem, …).
    ofn.lpstrFilter = L"All files\0*.*\0";
    ofn.nFilterIndex = 1;
    ofn.Flags = OFN_EXPLORER | OFN_FILEMUSTEXIST | OFN_HIDEREADONLY |
                OFN_NOCHANGEDIR;

    if (GetOpenFileNameW(&ofn) == 0) {
        return {};  // user cancelled or error — silently empty
    }

    const int needed = WideCharToMultiByte(
        CP_UTF8, 0, buffer, -1, nullptr, 0, nullptr, nullptr);
    if (needed <= 1) return {};
    std::vector<char> utf8(static_cast<std::size_t>(needed));
    WideCharToMultiByte(CP_UTF8, 0, buffer, -1, utf8.data(), needed, nullptr, nullptr);
    return std::string(utf8.data(), static_cast<std::size_t>(needed - 1));
}

std::string pick_file_save(const std::string& default_name) {
    wchar_t buffer[MAX_PATH] = L"";
    // Seed the filename buffer with default_name (UTF-8 → UTF-16). The OS
    // dialog uses this as the initial value of the "File name" field.
    if (!default_name.empty()) {
        const int wlen = MultiByteToWideChar(
            CP_UTF8, 0, default_name.c_str(), -1, nullptr, 0);
        if (wlen > 0 && wlen <= MAX_PATH) {
            MultiByteToWideChar(CP_UTF8, 0, default_name.c_str(), -1,
                                buffer, wlen);
        }
    }

    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = nullptr;
    ofn.lpstrFile = buffer;
    ofn.nMaxFile = MAX_PATH;
    ofn.lpstrFilter = L"All files\0*.*\0";
    ofn.nFilterIndex = 1;
    // OVERWRITEPROMPT: OS prompts before clobbering an existing file —
    // the standard "Save As" experience.
    ofn.Flags = OFN_EXPLORER | OFN_OVERWRITEPROMPT | OFN_HIDEREADONLY |
                OFN_NOCHANGEDIR;

    if (GetSaveFileNameW(&ofn) == 0) {
        return {};
    }

    const int needed = WideCharToMultiByte(
        CP_UTF8, 0, buffer, -1, nullptr, 0, nullptr, nullptr);
    if (needed <= 1) return {};
    std::vector<char> utf8(static_cast<std::size_t>(needed));
    WideCharToMultiByte(CP_UTF8, 0, buffer, -1, utf8.data(), needed, nullptr, nullptr);
    return std::string(utf8.data(), static_cast<std::size_t>(needed - 1));
}

// ShellExecuteW 包装 — 远端文件「打开」走这条路径:文件下载到 temp 后
// 调用 ShellExecuteW verb=open 让 Windows 找关联程序(.txt → notepad,
// .py → 用户配的 IDE 等)。这是 jtcli 不自研 TextArea 前的过渡方案,
// 让用户能立刻闭环编辑;后续 M3 上线 EditorView 后再切换。
bool shell_open_file(const std::string& path) {
    const int wlen = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
    if (wlen <= 0) return false;
    std::vector<wchar_t> wpath(static_cast<std::size_t>(wlen));
    MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, wpath.data(), wlen);

    HINSTANCE rc = ShellExecuteW(
        nullptr, L"open", wpath.data(), nullptr, nullptr, SW_SHOWNORMAL);
    // ShellExecute 返回 > 32 = 成功,否则为错误码。
    return reinterpret_cast<INT_PTR>(rc) > 32;
}

std::string temp_dir_for_jtcli() {
    wchar_t buf[MAX_PATH];
    DWORD n = GetTempPathW(MAX_PATH, buf);
    if (n == 0 || n >= MAX_PATH) return {};
    std::wstring dir(buf, n);
    dir += L"jtcli\\";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    if (ec) return {};

    const int needed = WideCharToMultiByte(
        CP_UTF8, 0, dir.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (needed <= 1) return {};
    std::vector<char> utf8(static_cast<std::size_t>(needed));
    WideCharToMultiByte(CP_UTF8, 0, dir.c_str(), -1, utf8.data(), needed,
                        nullptr, nullptr);
    return std::string(utf8.data(), static_cast<std::size_t>(needed - 1));
}

#else

std::string pick_file_open() { return {}; }
std::string pick_file_save(const std::string& /*default_name*/) { return {}; }
bool shell_open_file(const std::string& /*path*/) { return false; }
std::string temp_dir_for_jtcli() { return {}; }

#endif

}  // namespace jtcli
