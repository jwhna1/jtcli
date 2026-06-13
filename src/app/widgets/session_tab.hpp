#pragma once

#include <functional>
#include <string>
#include <utility>

#include "jtui/jtui.hpp"

namespace jtcli {

// One server-session tab in the top tab strip. Visual model after Windows
// Terminal: active tab gets a raised face + a 2px accent bar across the top
// (the strongest "you are here" signal in the strip), inactive tabs are
// fully transparent so they don't compete for attention — only on hover do
// they pick up a subtle field_bg_hover tint. A small accent dot on the left
// signals "connected"; a close (×) icon on the right disconnects / removes
// the tab. Click anywhere except on the close glyph activates the tab.
//
// 历史:之前 active 用 bg_surface(workspace 内容区底色)想"跟下方融合",
// 但终端内容区有独立的绿色圆角边框,融合从未生效,反而让 active 看起来
// 凹陷,inactive 胶囊更抢眼 → 用户分不清当前在哪个 tab。反转视觉权重后
// active 凸起、inactive 平铺,识别度最高(2026-05-17)。
//
// Phase 1 only ever shows one tab at a time (single-session backend), but
// the widget is designed to scale to N tabs once SshSession becomes
// per-session — the only state it owns is its title + flags + callbacks.
class SessionTab : public jtui::Widget {
public:
    SessionTab(std::string title,
               bool connected,
               bool active,
               std::function<void()> on_activate,
               std::function<void()> on_close)
        : title_{std::move(title)},
          connected_{connected},
          active_{active},
          on_activate_{std::move(on_activate)},
          on_close_{std::move(on_close)} {}

    [[nodiscard]] std::string_view type_name() const noexcept override {
        return "SessionTab";
    }

    void on_click(jtui::PointF p) override {
        if (close_rect().contains(p)) {
            if (on_close_) on_close_();
            return;
        }
        if (on_activate_ && !active_) {
            on_activate_();
        }
    }

    void paint(jtui::PaintContext& ctx) const override {
        const auto& c = jtui::theme::colors();
        const jtui::RectF f = frame();
        constexpr float kRadius = 6.0F;

        const jtui::Color accent =
            jtui::theme::color_for(jtui::theme::Tone::Accent);

        if (active_) {
            // Active: bg_raised face + 顶部 2px accent 高亮条。bg_raised
            // 比父容器(标题栏背景)亮一档,圆角凸起;顶部 accent 条是
            // Windows Terminal "you are here" 的招牌信号。
            ctx.fill_rounded_rect(f, c.bg_raised, kRadius);
            // accent 条左右各内缩 kBarInset,跟 kRadius 圆角对齐,避免
            // 条端伸到圆角弧形外侧露出锯齿。fill_rect 不圆角,但因为内缩
            // 后两端落在圆弧的内切矩形里,视觉无突出。
            constexpr float kBarH = 3.0F;
            constexpr float kBarInset = 6.0F;
            ctx.fill_rect(
                jtui::RectF{f.x + kBarInset, f.y,
                             f.width - kBarInset * 2.0F, kBarH},
                accent);
        } else if (hovered()) {
            // Inactive hover: 极弱底色提示交互可点,不抢 active 风头。
            ctx.fill_rounded_rect(f, c.field_bg_hover, kRadius);
        }
        // 非 active 非 hover: 完全透明,平铺在标题栏背景上。

        // Connected dot — accent green, left-anchored. Drawn for both
        // active and inactive tabs because connection state isn't tied to
        // active state.
        const float dot_d = 8.0F;
        const float dot_y = f.y + (f.height - dot_d) * 0.5F;
        const float dot_x = f.x + 12.0F;
        const jtui::Color dot_color = connected_ ? accent : c.text_muted;
        ctx.fill_ellipse(
            jtui::RectF{dot_x, dot_y, dot_d, dot_d}, dot_color);

        // Title — between dot and close icon.
        const float title_x = dot_x + dot_d + 8.0F;
        const jtui::RectF cr = close_rect();
        const float title_w = cr.x - title_x - 6.0F;
        if (title_w > 0.0F) {
            ctx.draw_text(
                jtui::RectF{title_x, f.y + (f.height - 18.0F) * 0.5F,
                             title_w, 18.0F},
                title_,
                active_ ? c.text_primary : c.text_secondary,
                jtui::TextAlignment::Leading,
                13.5F,
                /*bold=*/active_);
        }

        // Close button: active / hover 时 primary 色,平时 muted。inactive
        // 平铺态用 muted 让 X 也不抢戏。
        const jtui::Color stroke = (active_ || hovered())
            ? c.text_primary
            : c.text_muted;
        const float pad = 5.0F;
        ctx.line(
            jtui::PointF{cr.x + pad,                cr.y + pad},
            jtui::PointF{cr.x + cr.width - pad,     cr.y + cr.height - pad},
            stroke, 1.4F);
        ctx.line(
            jtui::PointF{cr.x + cr.width - pad,     cr.y + pad},
            jtui::PointF{cr.x + pad,                cr.y + cr.height - pad},
            stroke, 1.4F);
    }

private:
    [[nodiscard]] jtui::RectF close_rect() const noexcept {
        const jtui::RectF f = frame();
        constexpr float kSize = 18.0F;
        const float x = f.x + f.width - kSize - 8.0F;
        const float y = f.y + (f.height - kSize) * 0.5F;
        return jtui::RectF{x, y, kSize, kSize};
    }

    std::string title_;
    bool connected_;
    bool active_;
    std::function<void()> on_activate_;
    std::function<void()> on_close_;
};

}  // namespace jtcli
