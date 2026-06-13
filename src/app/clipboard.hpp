#pragma once

#include <string>

namespace jtcli {

// Returns the clipboard's text content as UTF-8. Empty when the clipboard is
// empty / not text / inaccessible. Windows-only impl right now; non-Windows
// builds return an empty string (so Ctrl+V harmlessly does nothing on Linux).
[[nodiscard]] std::string read_clipboard_text();

// Writes UTF-8 text to the clipboard as CF_UNICODETEXT (Windows). No-op on
// non-Windows builds. Caller's string is NOT modified; failure is silent
// (typical use is "Ctrl+Shift+C copy succeeded?" UI doesn't need to know).
void write_clipboard_text(const std::string& utf8);

}  // namespace jtcli
