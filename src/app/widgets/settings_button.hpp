#pragma once

#include <algorithm>
#include <cmath>
#include <functional>
#include <utility>
#include <vector>

#include "app/i18n.hpp"
#include "app/settings_dialog_state.hpp"
#include "jtui/jtui.hpp"

namespace jtcli {

// Sidebar 「设置」按钮 - 自绘 transparent 按钮 (跟 footer 关于 / 检查更新
// 同款 Text 风格), 左齿轮 icon, 右"设置"文本。hover 时 field_bg_hover
// 圆角矩形反馈,点击 SettingsDialogState::open。
//
// 自适应高度:paint() 根据 frame().height 缩放齿轮 icon + 文字大小,
// 24h footer 用 icon=14/text=12.5, 32h 大卡片用 icon=16/text=13.5。
//
// 齿轮画法:fill_polygon 一次画 8 齿 silhouette (32 顶点梯形齿,齿根
// 比齿尖宽,贴近真齿轮形态),中心 fill_ellipse 用当前底色挖空,得到
// 通用的"中空齿轮"轮廓,跟 Material / VSCode / Heroicons 设置图标
// 视觉一致。bg 颜色由 hover 状态决定 (raised 底 / hover 浅底),避免
// 挖空圆色与背景对不上的视觉断层。
class SettingsButton : public jtui::Widget {
public:
    [[nodiscard]] std::string_view type_name() const noexcept override {
        return "SettingsButton";
    }

    void on_click(jtui::PointF) override {
        SettingsDialogState::open();
    }

    void paint(jtui::PaintContext& ctx) const override {
        const auto& c = jtui::theme::colors();
        const jtui::RectF f = frame();

        if (hovered()) {
            ctx.fill_rounded_rect(f, c.field_bg_hover, 4.0F);
        }

        // 图标尺寸下调:h*0.55 钳到 [12, 16],比之前 h*0.7 / 上限 22 收敛
        // 一档,跟 footer 关于 / 检查更新文本按钮视觉权重对齐。
        const float icon_size = std::clamp(f.height * 0.55F, 12.0F, 16.0F);
        const float text_size = (f.height >= 30.0F) ? 13.5F : 12.5F;
        const float icon_gap = 6.0F;
        const float approx_text_w = text_size * 4.0F;
        const float group_w = icon_size + icon_gap + approx_text_w;
        const float group_x = f.x + (f.width - group_w) * 0.5F;
        const float icon_x = group_x;
        const float icon_y = f.y + (f.height - icon_size) * 0.5F;

        // 挖空中心孔的底色:hover 时跟 hover 矩形齐色,非 hover 时跟
        // sidebar (PanelRole::Raised) 齐色,确保齿轮中心圆与背景无缝。
        const jtui::Color bg_color = hovered() ? c.field_bg_hover : c.bg_raised;
        paint_gear_(ctx,
                     icon_x + icon_size * 0.5F,
                     icon_y + icon_size * 0.5F,
                     c.text_primary, bg_color, icon_size * 0.5F);

        const float text_x = icon_x + icon_size + icon_gap;
        ctx.draw_text(
            jtui::RectF{text_x, f.y, f.x + f.width - text_x, f.height},
            tr("sidebar.settings"),
            c.text_primary,
            jtui::TextAlignment::Leading, text_size);
    }

private:
    static void paint_gear_(jtui::PaintContext& ctx, float cx, float cy,
                             jtui::Color fg, jtui::Color bg, float r) {
        // 齿轮 silhouette 几何:
        //   - 齿数 n = 8 (Material / VSCode 通用齿数)
        //   - 齿尖外径 r_tip  = r * 0.92  (留少量边距避免抗锯齿被裁)
        //   - 齿根半径 r_root = r * 0.58
        //   - 齿尖角宽:占齿距 (45 度) 的 45%,即半角 ~10.13 度
        //   - 齿根角宽:占齿距 (45 度) 的 70%,即半角 ~15.75 度
        //     (齿根比齿尖宽 -> 梯形齿,贴近真齿轮)
        //   - 中心孔 r_hole = r * 0.32  (Material 设置图标比例)
        constexpr int kToothCount = 8;
        constexpr float kPi = 3.14159265358979F;
        constexpr float kStep = 2.0F * kPi / static_cast<float>(kToothCount);
        constexpr float kHalfTipAngle  = kStep * 0.5F * 0.45F;
        constexpr float kHalfRootAngle = kStep * 0.5F * 0.70F;
        const float r_tip  = r * 0.92F;
        const float r_root = r * 0.58F;
        const float r_hole = r * 0.32F;

        std::vector<jtui::PointF> verts;
        verts.reserve(static_cast<std::size_t>(kToothCount) * 4U);
        for (int i = 0; i < kToothCount; ++i) {
            const float a = static_cast<float>(i) * kStep - kPi * 0.5F;
            const float a_root_l = a - kHalfRootAngle;
            const float a_tip_l  = a - kHalfTipAngle;
            const float a_tip_r  = a + kHalfTipAngle;
            const float a_root_r = a + kHalfRootAngle;
            verts.push_back({cx + std::cos(a_root_l) * r_root,
                             cy + std::sin(a_root_l) * r_root});
            verts.push_back({cx + std::cos(a_tip_l)  * r_tip,
                             cy + std::sin(a_tip_l)  * r_tip});
            verts.push_back({cx + std::cos(a_tip_r)  * r_tip,
                             cy + std::sin(a_tip_r)  * r_tip});
            verts.push_back({cx + std::cos(a_root_r) * r_root,
                             cy + std::sin(a_root_r) * r_root});
        }
        ctx.fill_polygon(std::move(verts), fg);

        ctx.fill_ellipse(
            jtui::RectF{cx - r_hole, cy - r_hole, r_hole * 2.0F, r_hole * 2.0F},
            bg);
    }
};

}  // namespace jtcli
