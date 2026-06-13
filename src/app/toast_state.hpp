#pragma once

#include <chrono>
#include <memory>
#include <string>

#include "jtui/jtui.hpp"

namespace jtcli {

// 进程级 Toast 提示状态。同一时刻只挂一条 — 新 toast 直接覆盖旧的(配
// VSCode 通用语义)。配套 widget 是 ToastOverlay,定位
// 右下角错位避开 TransferOverlay 的传输 chip。
//
// 三种 tone:
//   Info     普通提示(默认)
//   Success  操作成功(用 theme::Tone::Accent 视觉)
//   Danger   错误/失败(用 theme::Tone::Danger 视觉)
//
// 生存周期由 ToastOverlay tick 里轮询 expire_at 触发 clear(),信号
// on_changed() 给 main.cpp 接 rebuild 让 overlay 挂/卸载。
struct ToastHandle {
    enum class Tone { Info, Success, Danger };

    Tone tone {Tone::Info};
    std::string message;
    std::chrono::steady_clock::time_point expire_at {};
};

class ToastState {
public:
    [[nodiscard]] static std::shared_ptr<ToastHandle> current() noexcept;

    // 显示一条提示。msg 已是 i18n 后的最终文案,调用方负责翻译。
    // duration_ms 默认 3500ms,长文案/错误可以传更长。
    static void show(ToastHandle::Tone tone, std::string msg,
                      int duration_ms = 3500);
    static void info(std::string msg, int duration_ms = 3500);
    static void success(std::string msg, int duration_ms = 3500);
    static void error(std::string msg, int duration_ms = 5000);

    // 立即清掉当前 toast(用户点击或自然过期)。
    static void clear();

    [[nodiscard]] static jtui::Signal<>& on_changed() noexcept;

    ToastState() = delete;
};

}  // namespace jtcli
