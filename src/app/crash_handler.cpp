#include "app/crash_handler.hpp"

#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <exception>
#include <string>

#include "app/log.hpp"
#include "app/version.hpp"

#if defined(_WIN32)

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <dbghelp.h>
#include <crtdbg.h>
#include <filesystem>

#include "app/paths.hpp"

namespace jtcli {
namespace {

// 多线程同时塌房时只让第一个去落 dump,后续直接 _exit — 否则 SymInitialize /
// MiniDumpWriteDump 自身也可能 reentrant 出问题。InterlockedExchange 比
// std::atomic 在 CRT 已经不稳定的状态下更可靠。
LONG g_crash_in_progress = 0;

// 一次性 SymInitialize。SymInitialize 不是线程安全,但崩溃时间点已经被
// g_crash_in_progress 单点化,这里 CompareExchange 仅作保险。
LONG g_sym_initialized = 0;

void ensure_sym_init() {
    if (InterlockedCompareExchange(&g_sym_initialized, 1, 0) == 0) {
        SymSetOptions(SYMOPT_LOAD_LINES | SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS);
        SymInitialize(GetCurrentProcess(), nullptr, TRUE);
    }
}

// wstring → UTF-8(简化版,只为了把路径写进 log 文本)。完整路径里有中文目录
// 也走得通(BMP 内字符全覆盖)。
std::string wide_to_utf8(const std::wstring& w) {
    std::string out;
    out.reserve(w.size() * 3);
    for (wchar_t wc : w) {
        const auto u = static_cast<std::uint32_t>(wc);
        if (u < 0x80) {
            out.push_back(static_cast<char>(u));
        } else if (u < 0x800) {
            out.push_back(static_cast<char>(0xC0 | (u >> 6)));
            out.push_back(static_cast<char>(0x80 | (u & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xE0 | (u >> 12)));
            out.push_back(static_cast<char>(0x80 | ((u >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (u & 0x3F)));
        }
    }
    return out;
}

std::wstring make_dump_path() {
    namespace fs = std::filesystem;
    fs::path dir = config_dir() / "logs";
    std::error_code ec;
    fs::create_directories(dir, ec);

    SYSTEMTIME st;
    GetLocalTime(&st);
    wchar_t name[64];
    std::swprintf(name, 64,
        L"jtcli-crash-%04u%02u%02u-%02u%02u%02u.dmp",
        st.wYear, st.wMonth, st.wDay,
        st.wHour, st.wMinute, st.wSecond);
    return (dir / name).wstring();
}

void log_stack_(const char* tag) {
    constexpr int kMaxFrames = 64;
    void* frames[kMaxFrames];
    USHORT count = CaptureStackBackTrace(0, kMaxFrames, frames, nullptr);

    ensure_sym_init();
    HANDLE proc = GetCurrentProcess();

    // SYMBOL_INFO + 容纳 256 字节名字的尾部空间。
    char sym_buf[sizeof(SYMBOL_INFO) + 256] = {};
    auto* sym = reinterpret_cast<SYMBOL_INFO*>(sym_buf);
    sym->SizeOfStruct = sizeof(SYMBOL_INFO);
    sym->MaxNameLen   = 255;

    // 第一行带版本信息 — 跨 build 比对 crash log 时能直接看出是哪个版本。
    // 用户上报 dump 时也不用再问 "你用的哪个版本"。 channel 区分 dev/beta/stable。
    // 用 %.*s 配 string_view (data, size) 避免 c_str/null-termination 假设。
    char ver_hdr[200];
    std::snprintf(ver_hdr, sizeof(ver_hdr),
        "CRASH %s: jtcli v%.*s build=%.*s date=%.*s channel=%.*s",
        tag,
        static_cast<int>(version::String.size()),    version::String.data(),
        static_cast<int>(version::GitCommit.size()), version::GitCommit.data(),
        static_cast<int>(version::BuildDate.size()), version::BuildDate.data(),
        static_cast<int>(version::Channel.size()),   version::Channel.data());
    log_line("FATAL", ver_hdr);

    char hdr[128];
    std::snprintf(hdr, sizeof(hdr),
        "CRASH %s: stack trace (%u frames):", tag, count);
    log_line("FATAL", hdr);

    for (USHORT i = 0; i < count; ++i) {
        DWORD64 disp = 0;
        char line[512];
        if (SymFromAddr(proc, reinterpret_cast<DWORD64>(frames[i]),
                        &disp, sym) != FALSE) {
            // 顺便拿文件 / 行号(SymGetLineFromAddr64 在 SYMOPT_LOAD_LINES
            // 加载完 .pdb line table 后有效)。
            IMAGEHLP_LINE64 ln{};
            ln.SizeOfStruct = sizeof(IMAGEHLP_LINE64);
            DWORD ln_disp = 0;
            if (SymGetLineFromAddr64(proc,
                    reinterpret_cast<DWORD64>(frames[i]),
                    &ln_disp, &ln) != FALSE) {
                std::snprintf(line, sizeof(line),
                    "  #%02u %p  %s+0x%llx  (%s:%lu)",
                    i, frames[i], sym->Name,
                    static_cast<unsigned long long>(disp),
                    ln.FileName ? ln.FileName : "?",
                    ln.LineNumber);
            } else {
                std::snprintf(line, sizeof(line),
                    "  #%02u %p  %s+0x%llx",
                    i, frames[i], sym->Name,
                    static_cast<unsigned long long>(disp));
            }
        } else {
            std::snprintf(line, sizeof(line),
                "  #%02u %p  (no symbol)", i, frames[i]);
        }
        log_line("FATAL", line);
    }
}

void write_minidump_(EXCEPTION_POINTERS* ep, const char* tag) {
    std::wstring path = make_dump_path();
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr,
        CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        char err[64];
        std::snprintf(err, sizeof(err),
            "MiniDump: CreateFile failed (err=%lu)", GetLastError());
        log_line("FATAL", err);
        return;
    }

    MINIDUMP_EXCEPTION_INFORMATION mei{};
    mei.ThreadId          = GetCurrentThreadId();
    mei.ExceptionPointers = ep;
    mei.ClientPointers    = FALSE;

    // WithDataSegs + ProcessThreadData + HandleData + IndirectlyReferencedMemory
    // ≈ 3-30MB,够 VS 看完整栈 + 关键局部变量。不上 FullMemory 避免 1GB+。
    const MINIDUMP_TYPE flags = static_cast<MINIDUMP_TYPE>(
        MiniDumpWithDataSegs |
        MiniDumpWithProcessThreadData |
        MiniDumpWithHandleData |
        MiniDumpWithIndirectlyReferencedMemory);

    BOOL ok = MiniDumpWriteDump(GetCurrentProcess(),
        GetCurrentProcessId(), h, flags,
        ep != nullptr ? &mei : nullptr, nullptr, nullptr);
    CloseHandle(h);

    if (ok != FALSE) {
        log_line("FATAL",
            std::string("MINIDUMP written: ") + wide_to_utf8(path));
    } else {
        char err[64];
        std::snprintf(err, sizeof(err),
            "MiniDumpWriteDump failed: %lu", GetLastError());
        log_line("FATAL", err);
    }
    (void)tag;
}

// 收尾:写栈 + 落 dump + _exit。多线程并发时只让第一个完整跑,后续 spin 后
// _exit — 保证日志不会被半截覆写,dump 文件不会被多线程同时写崩。
[[noreturn]] void finalize_(EXCEPTION_POINTERS* ep, const char* tag) {
    if (InterlockedExchange(&g_crash_in_progress, 1) != 0) {
        // 已有人在 dump,本线程睡一小会让对方写完,然后强退。
        Sleep(2000);
        _exit(3);
    }
    log_stack_(tag);
    write_minidump_(ep, tag);
    log_line("FATAL", "process terminating (_exit 3)");
    _exit(3);
}

LONG WINAPI on_seh_(EXCEPTION_POINTERS* info) {
    char buf[128];
    if (info != nullptr && info->ExceptionRecord != nullptr) {
        std::snprintf(buf, sizeof(buf),
            "SEH code=0x%08lx addr=%p",
            info->ExceptionRecord->ExceptionCode,
            info->ExceptionRecord->ExceptionAddress);
    } else {
        std::snprintf(buf, sizeof(buf), "SEH (no info)");
    }
    log_line("FATAL", buf);
    finalize_(info, "SEH");
    return EXCEPTION_EXECUTE_HANDLER;  // unreachable
}

void on_abort_(int) {
    log_line("FATAL", "SIGABRT received");
    finalize_(nullptr, "SIGABRT");
}

[[noreturn]] void on_terminate_() {
    log_line("FATAL", "std::terminate called (uncaught exception?)");
    finalize_(nullptr, "TERMINATE");
}

void on_invalid_parameter_(const wchar_t* expr, const wchar_t* func,
                             const wchar_t* file, unsigned line,
                             std::uintptr_t /*reserved*/) {
    auto dump = [](const wchar_t* w, char* dst, int max) {
        if (w == nullptr) { dst[0] = 0; return; }
        int i = 0;
        for (; i < max - 1 && w[i]; ++i) {
            dst[i] = static_cast<char>(w[i] & 0xFF);
        }
        dst[i] = 0;
    };
    char e[160], f[128], fl[256];
    dump(expr, e, sizeof(e));
    dump(func, f, sizeof(f));
    dump(file, fl, sizeof(fl));
    char buf[768];
    std::snprintf(buf, sizeof(buf),
        "CRT invalid param: expr=\"%s\" func=%s file=%s:%u",
        e, f, fl, line);
    log_line("FATAL", buf);
    finalize_(nullptr, "INVALID_PARAM");
}

void install_crt_quiet_() {
    // Debug CRT 默认走 _CrtSetReport 模态对话框("Debug Error!")。重定向到
    // stderr / debug output,进程不再阻塞在弹窗上,我们的 handler 接手 dump。
#if defined(_DEBUG)
    _CrtSetReportMode(_CRT_WARN,   _CRTDBG_MODE_FILE);
    _CrtSetReportMode(_CRT_ERROR,  _CRTDBG_MODE_FILE);
    _CrtSetReportMode(_CRT_ASSERT, _CRTDBG_MODE_FILE);
    _CrtSetReportFile(_CRT_WARN,   _CRTDBG_FILE_STDERR);
    _CrtSetReportFile(_CRT_ERROR,  _CRTDBG_FILE_STDERR);
    _CrtSetReportFile(_CRT_ASSERT, _CRTDBG_FILE_STDERR);
#endif
    // abort() 不弹 Watson 报错对话框,直接调到 SIGABRT handler。
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
}

}  // namespace

void install_crash_handlers() {
    install_crt_quiet_();
    SetUnhandledExceptionFilter(on_seh_);
    std::signal(SIGABRT, on_abort_);
    std::set_terminate(on_terminate_);
    _set_invalid_parameter_handler(on_invalid_parameter_);
}

}  // namespace jtcli

#else  // !_WIN32 — Linux mingw-cross stub 用,本机不实际运行

namespace jtcli {

void install_crash_handlers() {}

}  // namespace jtcli

#endif
