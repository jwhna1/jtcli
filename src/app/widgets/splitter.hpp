// Copyright 2026 jtcli authors. All rights reserved.
//
// Splitter — 通用拖拽分割条 widget。
//
// 用法:
//   父级布局两个 pane (Pane A / Pane B) + 中间夹一个 Splitter,自己 set_frame
//   按当前分割位置算 frame。Splitter 把鼠标 drag 累计的位移通过 on_drag
//   callback 通知父级,父级更新分割状态 + 触发 rebuild()(整窗 layout)
//   或 mark_dirty(局部 repaint)。双击 → on_double_click callback 重置默认。
//
// 设计要点:
//   - hit area 跟 visual 同区(set_frame 给的 rect 就是命中区);用户对 6px
//     宽度的 splitter 已经够准 — VSCode / IDEA 也是 4-6px 视觉宽度。
//   - on_mouse_move 走 jtUI dispatcher 的 "press capture" 模式 — 按下后即便
//     鼠标移出 frame 仍然由本 widget 接收 move 事件,到 mouse-up 才释放
//     (见 jtUI ARCHITECTURE.md 「Press capture」)。完全够用,无需自管
//     capture 状态。
//   - 不持任何业务状态(分割比例 / 像素位置),完全由父级管。Splitter 只
//     emit "delta" 让父级累加。
//
// 两种模式:
//   - **live 模式**(默认):每帧 mouse-move 调 on_drag(delta),父级立即
//     写状态 + mark_dirty。**前提**:写状态后不能触发整窗 rebuild
//     (会清 press capture 中断拖拽)。适合 widget 内部分割,父级 paint
//     路径动态读状态。
//   - **preview 模式**:每帧 mouse-move 时 splitter 自己 set_frame 偏移
//     到鼠标位置(视觉跟手),累计 delta;mouse-up 时一次性 on_drag_release
//     (total_delta) 通知父级。**前提**:父级在 mouse-up 时才更新状态/
//     触发 rebuild。适合跨 widget 边界分割,sibling widget 拖动期间不动,
//     松手才整体重排。

#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <string_view>
#include <utility>

#include "app/native/cursor.hpp"
#include "jtui/jtui.hpp"

namespace jtcli {

class Splitter : public jtui::Widget {
public:
    enum class Orientation {
        Horizontal,  // 一条横线,垂直拖动(分上下两块,delta = Δy,正值=往下)
        Vertical,    // 一条竖线,水平拖动(分左右两块,delta = Δx,正值=往右)
    };

    explicit Splitter(Orientation orient) : orient_{orient} {}

    [[nodiscard]] std::string_view type_name() const noexcept override {
        return "Splitter";
    }

    // 切换模式。默认 live。false = preview(拖动期 splitter 自己跟手)。
    void set_live_mode(bool live) noexcept { live_mode_ = live; }

    // live 模式:每帧 mouse-move 时调,delta = 本帧相对上帧增量(像素)。
    // preview 模式:不调本回调,父级用 on_drag_release 拿总位移。
    void set_on_drag(std::function<void(float)> cb) {
        on_drag_ = std::move(cb);
    }

    // preview 模式:mouse-up 时调,total_delta = 整个 drag 期间累计位移。
    // live 模式下:也调,total_delta 主要给父级做"是否有效拖动"判断
    // (= 0 表示纯单击没拖)。
    void set_on_drag_release(std::function<void(float)> cb) {
        on_drag_release_ = std::move(cb);
    }

    // 双击 → 重置默认。父级负责实际写回默认值。
    void set_on_double_click(std::function<void()> cb) {
        on_double_click_ = std::move(cb);
    }

    // preview 模式拖动范围(沿拖动方向的绝对坐标 min/max):
    //   - Horizontal splitter:y 方向 → splitter.y 在 [min, max] 内
    //   - Vertical splitter:x 方向 → splitter.x 在 [min, max] 内
    // 不设置 → 不限制(可能拖到父容器外,如标题栏)。**preview 模式必须设**。
    void set_drag_range(float min_v, float max_v) noexcept {
        drag_range_min_ = min_v;
        drag_range_max_ = max_v;
        drag_range_set_ = true;
    }

    // live 模式 + 跨 widget 边界用:声明本 widget 触发的 dirty 范围 = 整个
    // 兄弟 pane 区域(不是 splitter 自己 1px 线那么小)。
    //
    // 为什么需要:jtUI dirty bounds 取 widget.effective_paint_bounds(),默认
    // = frame_。splitter on_drag 调 sibling.set_frame() 自动 mark_dirty,
    // sibling 的 dirty bounds = sibling 新 frame —— 但 sibling 旧 frame 区
    // 没人标 dirty,渲染层不重绘那块,旧画面残留 = "残影"。
    //
    // 解法:让本 splitter 的 dirty bounds 覆盖整个可拖区(terminal + splitter
    // + files),splitter 自身 set_frame 触发 dirty 时,jtUI invalidate 这片
    // 大矩形 → 整片重绘,sibling 旧位置自然被擦。
    void set_expanded_paint_bounds(jtui::RectF rect) noexcept {
        expanded_paint_bounds_ = rect;
        has_expanded_bounds_ = true;
    }

    [[nodiscard]] jtui::RectF effective_paint_bounds() const noexcept override {
        return has_expanded_bounds_ ? expanded_paint_bounds_ : frame();
    }

    void paint(jtui::PaintContext& ctx) const override {
        const auto& c = jtui::theme::colors();
        // 视觉:仅画 frame 中线 1px(border 色,跟周围 panel 边线融合)。
        // hit area 仍是整个 frame (kSplitterH/W = 6px) 保证用户好命中。
        // preview 模式下 splitter 移动时,原位置只剩 1px 空隙(panel surface
        // 色),跟 sibling 背景反差极小,几乎看不出"粗线残留"。
        // 不做 hover/drag 高亮 — 跟列宽拖动一致,cursor 形状已经够提示。
        const auto f = frame();
        constexpr float kLineThick = 1.0F;
        if (orient_ == Orientation::Horizontal) {
            ctx.fill_rect(jtui::RectF{
                f.x, f.y + (f.height - kLineThick) * 0.5F,
                f.width, kLineThick}, c.border);
        } else {
            ctx.fill_rect(jtui::RectF{
                f.x + (f.width - kLineThick) * 0.5F, f.y,
                kLineThick, f.height}, c.border);
        }
    }

    // cursor 形状切换:cursor.hpp 的 set_*_resize_cursor 在 widget 内每次
    // WM_MOUSEMOVE 重新设,鼠标移出后 DefWindowProc 自动复位箭头。所以
    // 这里 hover/press 期 set true,leave / mouse-up 后 set false。
    // - Vertical splitter(竖线,左右拖) → 水平双向箭头 (↔ SIZEWE)
    // - Horizontal splitter(横线,上下拖) → 垂直双向箭头 (↕ SIZENS)
    void apply_resize_cursor_(bool on) const noexcept {
        if (orient_ == Orientation::Vertical) {
            set_horizontal_resize_cursor(on);
        } else {
            set_vertical_resize_cursor(on);
        }
    }

    void on_mouse_move(jtui::PointF pos) override {
        if (!pressed()) {
            // 仅 hover — 每帧 mouse-move 重新设 resize cursor(WM_SETCURSOR
            // 会被 DefWindowProc 复位,需要持续设)。不再切 paint 色。
            hovered_ = true;
            apply_resize_cursor_(true);
            return;
        }
        // pressed — drag 中。delta = 当前帧相对上一帧的位移。
        apply_resize_cursor_(true);
        const float delta = (orient_ == Orientation::Horizontal)
            ? (pos.y - last_pos_.y) : (pos.x - last_pos_.x);
        last_pos_ = pos;
        if (delta == 0.0F) return;

        // 自己 set_frame 跟手(两模式都做),clamp 到 drag_range_。
        // effective_delta = 实际位移(超界时为 0),让父级 callback 跟可视
        // 同步,避免松手 ratio 跟看到的位置不一致。
        const jtui::RectF f = frame();
        float effective_delta = delta;
        if (orient_ == Orientation::Horizontal) {
            float new_y = f.y + delta;
            if (drag_range_set_) {
                new_y = std::clamp(new_y, drag_range_min_, drag_range_max_);
                effective_delta = new_y - f.y;
            }
            set_frame(jtui::RectF{f.x, new_y, f.width, f.height});
        } else {
            float new_x = f.x + delta;
            if (drag_range_set_) {
                new_x = std::clamp(new_x, drag_range_min_, drag_range_max_);
                effective_delta = new_x - f.x;
            }
            set_frame(jtui::RectF{new_x, f.y, f.width, f.height});
        }
        cumulative_drag_ += effective_delta;
        mark_dirty(jtui::DirtyFlags::Paint);

        // live 模式:每帧调 callback,父级立即 set_frame on sibling widgets
        // 实现 "高度/宽度跟随鼠标"。preview 模式:不调,父级在 mouseUp 拿
        // total_delta 一次性应用。
        if (live_mode_ && on_drag_) on_drag_(effective_delta);
    }

    void on_mouse_leave() override {
        hovered_ = false;
        // 鼠标离开 splitter 区域 → 复位箭头。jtUI 在 widget 间切换 hover
        // 时其它 widget 的 on_mouse_move 也会自己 SetCursor,但 splitter
        // 跟终端 / 文件列表交界处必须显式复位,避免上一次 SIZEWE/SIZENS
        // 残留。
        apply_resize_cursor_(false);
    }

    // 按下记录起点;后续 on_mouse_move(pressed=true) 用它算 delta。
    void on_press_changed(jtui::PointF pos, bool now_pressed) override {
        if (now_pressed) {
            last_pos_ = pos;
            cumulative_drag_ = 0.0F;
            // 双击检测 — jtUI 没原生 dblclick,这里靠 400ms 时间窗判定。
            // 第一次按下记 click_t,第二次按下时若时窗内且上一次没拖过
            // (cumulative_drag_ 在 mouse-up 时复位为 0)则触发 dblclick。
            const auto now = std::chrono::steady_clock::now();
            const auto since = std::chrono::duration_cast<
                std::chrono::milliseconds>(now - last_click_).count();
            if (since < 400) {
                if (on_double_click_) on_double_click_();
                last_click_ = std::chrono::steady_clock::time_point{};
            } else {
                last_click_ = now;
            }
        } else {
            // mouse-up:报最终 delta 给父级。preview 模式下父级在这里
            // 一次性应用 layout。live 模式下父级可以选择忽略(状态在
            // on_drag 已写完)或者借此机会做收尾(比如持久化到磁盘)。
            if (on_drag_release_) on_drag_release_(cumulative_drag_);
        }
    }

    void on_click(jtui::PointF /*pos*/) override {
        // Splitter 不响应单击 — 拖拽走 on_mouse_move,双击在 on_press_changed
        // 里处理。on_click 留空避免误触。
    }

private:
    Orientation orient_;
    bool live_mode_ {true};
    bool drag_range_set_ {false};
    float drag_range_min_ {0.0F};
    float drag_range_max_ {0.0F};
    bool has_expanded_bounds_ {false};
    jtui::RectF expanded_paint_bounds_ {};
    jtui::PointF last_pos_ {};
    float cumulative_drag_ {0.0F};
    bool hovered_ {false};
    std::chrono::steady_clock::time_point last_click_ {};
    std::function<void(float)> on_drag_;
    std::function<void(float)> on_drag_release_;
    std::function<void()> on_double_click_;
};

}  // namespace jtcli
