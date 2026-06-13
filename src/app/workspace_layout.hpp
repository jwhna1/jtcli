// Copyright 2026 jtcli authors. All rights reserved.
//
// 全局 workspace 布局状态 — 跨 rebuild / 跨 tab 共享,**运行期内存持久化**,
// 不写盘。重启 jtcli 恢复出厂默认。
//
// 设计:用 process-wide 单例 + atomic / mutex 保护。jtcli 同一时刻只画
// 一个主窗,Splitter 拖拽都在 UI 线程,单线程访问足够。仍然用 atomic 写
// float 是因为 RemoteMonitor / 其它后台 worker 可能间接读 ratio 算自己
// 的尺寸(目前未发生,留个余量)。

#pragma once

#include <algorithm>
#include <atomic>

#include "jtui/jtui.hpp"

namespace jtcli {

class WorkspaceLayout {
public:
    // ── 终端 / 文件管理器 垂直分割 ──
    // 终端高度占可用高度的比例 (0..1)。clamp 到 [0.15, 0.85] 避免某一侧
    // 被拖没。
    static constexpr float kDefaultTermFilesRatio = 0.6F;
    static constexpr float kMinTermFilesRatio     = 0.15F;
    static constexpr float kMaxTermFilesRatio     = 0.85F;

    [[nodiscard]] static float term_files_ratio() noexcept {
        return term_files_ratio_.load(std::memory_order_relaxed);
    }
    // 注意:set_term_files_ratio 也不 emit on_changed signal — 终端/文件
    // splitter 同 FileBrowser tree/list splitter 一样走「live 直改 frame」
    // 路径(build_session_view 里 splitter on_drag 直接 set_frame on
    // terminal+files widget)。emit signal 触发 rebuild 会清 jtUI press
    // capture 中断拖拽。仅写值持久化跨 rebuild,其它非拖拽路径(主题/语言
    // 切换)走自己的 rebuild 信号,在 build_session_view 重读 ratio。
    static void set_term_files_ratio(float ratio) noexcept {
        const float clamped =
            std::clamp(ratio, kMinTermFilesRatio, kMaxTermFilesRatio);
        term_files_ratio_.store(clamped, std::memory_order_relaxed);
    }
    static void reset_term_files_ratio() noexcept {
        set_term_files_ratio(kDefaultTermFilesRatio);
    }

    // ── FileBrowser tree / list 水平分割 ──
    // tree 栏宽度(像素)。clamp 到 [120, 500] 避免 tree 缩没 / 占满。
    static constexpr float kDefaultTreeListWidth = 220.0F;
    static constexpr float kMinTreeListWidth     = 120.0F;
    static constexpr float kMaxTreeListWidth     = 500.0F;

    [[nodiscard]] static float tree_list_width() noexcept {
        return tree_list_width_.load(std::memory_order_relaxed);
    }
    // 注意:tree_list_width 不 emit on_changed signal — FileBrowser 是
    // 它的唯一消费者,widget 内部 paint 路径动态读 tree_width_(),配合
    // 自己 mark_dirty(Paint) 走「列宽模式」实时反馈。emit signal 会触发
    // 整窗 rebuild,清掉 jtUI press capture 导致拖拽中断。
    static void set_tree_list_width(float w) noexcept {
        const float clamped =
            std::clamp(w, kMinTreeListWidth, kMaxTreeListWidth);
        tree_list_width_.store(clamped, std::memory_order_relaxed);
    }
    static void reset_tree_list_width() noexcept {
        set_tree_list_width(kDefaultTreeListWidth);
    }

    // 任意 splitter 状态变化 → emit。main.cpp connect 到 rebuild lambda,
    // 让 widget tree 用新值重 layout。emit 在 UI 线程(Splitter 的 on_drag
    // callback 走 dispatcher 路径,本就 UI 线程),Signal::emit 安全。
    [[nodiscard]] static jtui::Signal<>& on_changed() noexcept {
        return on_changed_signal_();
    }

private:
    static jtui::Signal<>& on_changed_signal_() noexcept {
        static jtui::Signal<> s;
        return s;
    }

    static inline std::atomic<float> term_files_ratio_ {kDefaultTermFilesRatio};
    static inline std::atomic<float> tree_list_width_ {kDefaultTreeListWidth};
};

}  // namespace jtcli
