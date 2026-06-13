#include "app/paths.hpp"

#include <filesystem>
#include <system_error>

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

namespace {

namespace fs = std::filesystem;

// Resolves the directory the running executable lives in, regardless of the
// process's current working directory (which can differ when launched from
// shortcuts, IDE debuggers, etc.).
fs::path exe_dir() {
#if defined(_WIN32)
    wchar_t buf[MAX_PATH] = {};
    const DWORD len = GetModuleFileNameW(nullptr, buf, MAX_PATH);
    if (len == 0 || len == MAX_PATH) {
        // Either the call failed or the path was longer than MAX_PATH (rare —
        // long-path support requires manifest opt-in). Fall back to CWD so the
        // app still starts.
        return fs::current_path();
    }
    return fs::path{buf}.parent_path();
#else
    std::error_code ec;
    const fs::path resolved = fs::read_symlink("/proc/self/exe", ec);
    if (ec) {
        return fs::current_path();
    }
    return resolved.parent_path();
#endif
}

}  // namespace

fs::path config_dir() {
    // Portable layout: settings + connections sit next to the exe, not in
    // %APPDATA%. Lets the user copy the whole folder to a USB stick / move
    // installs without losing state.
    return exe_dir() / "config";
}

fs::path known_hosts_path() {
    return config_dir() / "known_hosts";
}

}  // namespace jtcli
