#pragma once

#include <chrono>
#include <memory>
#include <string>

#include "app/toast_state.hpp"
#include "jtui/jtui.hpp"

namespace jtcli {

// 右下角悬浮 toast,挂在 main_window 根树的最顶层。新 toast 会替换旧
// 的(ToastState 单 slot 语义);过期由本 widget 在 tick 里轮询
// expire_at 主动 clear,clear 触发 ToastState::on_changed → main.cpp
// rebuild 卸掉本 widget。
//
// 视觉:320x48 圆角卡片,bg_raised 底,左侧 4px 竖条按 tone 染色
// (Accent / Success / Danger 三套配色,Success 走 Accent 的绿色变体
// 因为 jtUI theme 没单独定义 Success,Danger 走 theme::Tone::Danger)。
// 中间单行文案 bold,自动换行截到 1 行。
//
// 鼠标:点击 chip 主体立即 dismiss,chip 之外区域穿透到下层
// widget — 跟 TransferOverlay 同套 frame 缩到 chip rect 的策略,
// 不然会吞掉整个 root 区域的点击。
class ToastOverlay : public jtui::Widget {
public:
    // bottom_offset 给 TransferOverlay 让位 — main_window 检查
    // TransferState::current() 在就传 chip_h + gap,空就传 0。
    ToastOverlay(float window_w, float window_h, float bottom_offset)
        : window_w_{window_w},
          window_h_{window_h},
          bottom_offset_{bottom_offset} {}

    [[nodiscard]] std::string_view type_name() const noexcept override {
        return "ToastOverlay";
    }

    bool tick(float /*delta*/) override {
        auto h = ToastState::current();
        if (!h) return true;
        // 过期检查 — 到点就 clear,触发 main.cpp rebuild 卸载本 widget。
        const auto now = std::chrono::steady_clock::now();
        if (now >= h->expire_at) {
            ToastState::clear();
            return true;
        }
        // 文案 / tone 切换时重绘。指针比较即可,ToastState::show
        // 每次都换 shared_ptr 实例。
        if (h.get() != last_handle_ptr_) {
            last_handle_ptr_ = h.get();
            mark_dirty(jtui::DirtyFlags::Paint);
        }
        return true;
    }

    void on_click(jtui::PointF p) override {
        if (chip_rect_().contains(p)) {
            ToastState::clear();
        }
    }

    void paint(jtui::PaintContext& ctx) const override {
        auto h = ToastState::current();
        if (!h) return;

        const auto& c = jtui::theme::colors();
        const jtui::RectF r = chip_rect_();

        // 卡片底 + 1px 边框 — 跟 TransferOverlay / ContextMenu 同套
        // raised + border 视觉。
        ctx.fill_rounded_rect(r, c.bg_raised, 8.0F);
        ctx.stroke_rounded_rect(r, c.border, 8.0F, 1.0F);

        // tone 竖条 — 4px 宽,圆角内左侧贴边。Success / Info 走 Accent,
        // Danger 走 theme Danger。jtUI theme 当前没有独立 Success tone,
        // Accent 在配色规范里同时承担"正向操作"语义,跟 transfer 成功
        // 时的视觉一致。
        const jtui::Color bar_color = [&]() {
            switch (h->tone) {
            case ToastHandle::Tone::Danger:
                return jtui::theme::color_for(jtui::theme::Tone::Danger);
            case ToastHandle::Tone::Success:
            case ToastHandle::Tone::Info:
            default:
                return jtui::theme::color_for(jtui::theme::Tone::Accent);
            }
        }();
        ctx.fill_rounded_rect(
            jtui::RectF{r.x + 1.0F, r.y + 6.0F, 3.0F, r.height - 12.0F},
            bar_color, 1.5F);

        // 文案 — 单行 bold,左留 14px 给竖条 + padding。
        ctx.draw_text(
            jtui::RectF{r.x + 14.0F, r.y, r.width - 28.0F, r.height},
            h->message,
            c.text_primary,
            jtui::TextAlignment::Leading, 13.5F, /*bold=*/true);
    }

    // chip 的实际矩形 — main_window 拿来给 set_frame,确保点击 hit-test
    // 缩到 chip 区不吞下层事件。
    [[nodiscard]] jtui::RectF chip_rect_() const noexcept {
        constexpr float kW = 320.0F;
        constexpr float kH = 48.0F;
        constexpr float kMargin = 16.0F;
        return jtui::RectF{window_w_ - kW - kMargin,
                            window_h_ - kH - kMargin - bottom_offset_,
                            kW, kH};
    }

private:
    float window_w_;
    float window_h_;
    float bottom_offset_;

    // tick() 用来识别 toast 实例是否换了 — 换了就重绘。
    mutable const ToastHandle* last_handle_ptr_ {nullptr};
};

}  // namespace jtcli
