#pragma once

#include <cstdint>
#include <functional>
#include <string>

#include "jtui/jtui.hpp"

namespace jtcli {

// 「目标已存在」冲突模态。批量上传 / 未来批量下载都用同一份状态。
//
// 设计方向无关:所有按钮文案 + message 都由调用方注入,本类不假定"远端"
// 还是"本地"。Worker thread(transfer 子线程)走 std::promise 同步等用户
// 决议 → 必须确保任何关闭路径都触发 on_choice 回调一次(否则 worker 永
// 远卡在 future.wait)。为此本类没有暴露独立的 close():
//   - 5 按钮路径 → dismiss(对应 Choice) 由 widget 内部触发
//   - Esc / scrim / 强制销毁 → dismiss(Choice::Cancel)
// dismiss 是 idempotent:重复调安全 (g_open=false 后直接返回,不再触发
// callback —— 防止"用户连点两次"导致 promise 二次 set_value)。
//
// 所有 callback 必须 capture by value(同 ConfirmDialogState 的 §3.11 规约),
// 关闭走 window rebuild,触发 open 的 widget 可能已死。
class NameConflictDialogState {
public:
    enum class Choice : std::uint8_t {
        Overwrite,        // 覆盖本次
        Skip,             // 跳过本次
        OverwriteAll,     // 之后所有冲突都覆盖
        SkipAll,          // 之后所有冲突都跳过
        Cancel,           // 取消整个批次(Esc / 取消按钮 / scrim 都走这条)
    };
    using ChoiceCallback = std::function<void(Choice)>;

    [[nodiscard]] static bool is_open() noexcept;
    [[nodiscard]] static const std::string& title() noexcept;
    [[nodiscard]] static const std::string& message() noexcept;
    [[nodiscard]] static const std::string& overwrite_label() noexcept;
    [[nodiscard]] static const std::string& skip_label() noexcept;
    [[nodiscard]] static const std::string& overwrite_all_label() noexcept;
    [[nodiscard]] static const std::string& skip_all_label() noexcept;
    [[nodiscard]] static const std::string& cancel_label() noexcept;
    [[nodiscard]] static const ChoiceCallback& on_choice_callback() noexcept;

    static void open(std::string title,
                      std::string message,
                      std::string overwrite_label,
                      std::string skip_label,
                      std::string overwrite_all_label,
                      std::string skip_all_label,
                      std::string cancel_label,
                      ChoiceCallback on_choice);

    // 关闭对话框 + 用 choice 调一次 on_choice 回调,再清空状态。Esc / scrim
    // 调 dismiss(Cancel),5 个按钮各自调对应 Choice。is_open()=false 时调用是
    // no-op(防 double-fire)。
    static void dismiss(Choice choice);

    [[nodiscard]] static jtui::Signal<>& on_changed() noexcept;

    NameConflictDialogState() = delete;
};

}  // namespace jtcli
