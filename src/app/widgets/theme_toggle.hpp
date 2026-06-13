#pragma once

#include <algorithm>
#include <cmath>
#include <functional>

#include "jtui/jtui.hpp"

namespace jtcli {

// Self-drawn theme toggle. PaintContext has no SVG support, so we render the
// two glyphs (sun / moon) directly with primitives. Picking the icon at
// paint time means a theme change reflects immediately on the next frame
// without rebuilding the widget.
//
// Sun  = stroked centre circle + 8 short rays via line()
// Moon = two filled ellipses: a white disc with an offset bg-coloured disc
//        punched out, leaving a crescent. We avoid draw_bezier because in
//        practice it tessellates the curve into a triangle strip that
//        renders as long horizontal "horns" across the title bar when the
//        control points sit close to the start/end on one axis.
class ThemeToggleIcon : public jtui::Widget {
public:
    [[nodiscard]] std::string_view type_name() const noexcept override {
        return "ThemeToggleIcon";
    }

    void on_click(jtui::PointF) override {
        if (on_clicked_) {
            on_clicked_();
        }
    }

    void set_on_clicked(std::function<void()> cb) {
        on_clicked_ = std::move(cb);
    }

    void paint(jtui::PaintContext& ctx) const override {
        const auto& c = jtui::theme::colors();
        const bool is_dark = jtui::theme::Theme::mode() == jtui::theme::ThemeMode::Dark;
        const jtui::RectF f = frame();

        // Always paint our own background so the moon's punch-out disc has a
        // known colour to match. Sits on the TitleBar's bg_raised when idle
        // (visually transparent because TitleBar shares the same token),
        // field_bg_hover under the cursor.
        const jtui::Color my_bg = hovered() ? c.field_bg_hover : c.bg_raised;
        ctx.fill_rounded_rect(f, my_bg, 6.0F);

        const float cx = f.x + f.width * 0.5F;
        const float cy = f.y + f.height * 0.5F;
        // 图标半径 = 按钮短边的一半,所有 silhouette 参数都按这个 r 等比缩
        // (原来硬编码 9/8/4.5/12.5 假定按钮 30px,缩到 28px 后偏大;改成等
        //  比后跟 SettingsButton 一样可随 frame 自适应)。
        const float r = std::min(f.width, f.height) * 0.5F;
        const jtui::Color icon_color = c.text_primary;

        if (is_dark) {
            paint_moon(ctx, cx, cy, icon_color, my_bg, r);
        } else {
            paint_sun(ctx, cx, cy, icon_color, r);
        }
    }

private:
    static void paint_sun(jtui::PaintContext& ctx, float cx, float cy,
                          jtui::Color stroke, float r) {
        // 太阳几何 — 中心圆 + 8 条短光线,所有半径 / 厚度按按钮 r 等比:
        //   core   = r * 0.35  (28 按钮 -> ~4.9px)
        //   inner  = r * 0.55  (光线起点)
        //   outer  = r * 0.78  (光线终点,比原 0.83 收一档,显得更紧凑)
        //   thick  = r * 0.16  (28 按钮 -> ~2.2px,跟原硬编码一致)
        const float core_radius = r * 0.35F;
        const float ray_inner   = r * 0.55F;
        const float ray_outer   = r * 0.78F;
        const float thickness   = std::max(1.4F, r * 0.16F);

        ctx.stroke_ellipse(
            jtui::RectF{cx - core_radius, cy - core_radius,
                        core_radius * 2.0F, core_radius * 2.0F},
            stroke, thickness);

        constexpr float pi = 3.14159265358979F;
        for (int i = 0; i < 8; ++i) {
            const float angle = (static_cast<float>(i) / 8.0F) * 2.0F * pi;
            const float dx = std::cos(angle);
            const float dy = std::sin(angle);
            ctx.line(
                jtui::PointF{cx + dx * ray_inner, cy + dy * ray_inner},
                jtui::PointF{cx + dx * ray_outer, cy + dy * ray_outer},
                stroke, thickness);
        }
    }

    static void paint_moon(jtui::PaintContext& ctx, float cx, float cy,
                           jtui::Color disc, jtui::Color punch, float r) {
        // 月亮几何 — outer disc + 右上方偏移的 punch disc 挖出月牙,所有
        // 参数按 r 等比 (原 9/8/4.5/-1.5 假定 r=15;新比例对 r=14 -> 7.3 /
        //  6.5 / 3.6 / -1.2,月亮直径约占按钮 52%,跟设置齿轮视觉权重齐)。
        const float r_outer = r * 0.52F;
        const float r_punch = r * 0.46F;
        const float dx      = r * 0.26F;
        const float dy      = r * -0.09F;

        ctx.fill_ellipse(
            jtui::RectF{cx - r_outer, cy - r_outer, r_outer * 2.0F, r_outer * 2.0F},
            disc);

        // Punch-out disc offset right + slightly up — yields a crescent that
        // opens to the lower-right, the conventional "moon" silhouette.
        ctx.fill_ellipse(
            jtui::RectF{cx - r_punch + dx, cy - r_punch + dy,
                        r_punch * 2.0F, r_punch * 2.0F},
            punch);
    }

    std::function<void()> on_clicked_{};
};

}  // namespace jtcli
