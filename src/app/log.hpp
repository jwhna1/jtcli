#pragma once

#include <string>
#include <string_view>

namespace jtcli {

// Lightweight thread-safe file logger. Writes to
// `<exe>/config/logs/jtcli-YYYY-MM-DD.log`. Each line:
//   "HH:MM:SS.mmm [LEVEL] T<thread-id> | <message>"
// Flushed after every line so a crash leaves the last entry on disk.
//
// Goal: diagnose hard crashes (SFTP transfer disappearing the process)
// where we'd otherwise have no idea what code path was active when the
// access violation hit. Sprinkle LOG_INFO at lock acquire/release,
// before/after each libssh2 call, on signal emit, etc.; reproduce the
// crash; read the log to see which line printed last.

void log_init();
void log_shutdown();
void log_line(std::string_view level, std::string_view msg);

#define LOG_INFO(msg)  ::jtcli::log_line("INFO ", (msg))
#define LOG_WARN(msg)  ::jtcli::log_line("WARN ", (msg))
#define LOG_ERROR(msg) ::jtcli::log_line("ERROR", (msg))

}  // namespace jtcli
