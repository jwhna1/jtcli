#pragma once

#include <algorithm>
#include <functional>
#include <string>
#include <utility>
#include <vector>

#include "jtui/jtui.hpp"

namespace jtcli {

// One row in a context menu. label + optional shortcut hint (right-aligned)
// + action callback. `enabled = false` rows render dim and don't fire on
// click. `separator = true` ignores label / on_click and just paints a
// 1px divider.
//
// 二级子菜单: sub_items 非空时本 item 不调 on_click,hover / 点击展开
// 右侧第二个 panel 显示 sub_items 列表。label 右侧自动显示 "▸" 指示符。
// checked = true 让该 leaf item 左侧显示 ✓ 勾,用于表达"当前选中态"
// (如"打开方式 ▸ 系统默认 ✓ / jtcli 编辑器")。
struct MenuItem {
    std::string label;
    std::string shortcut;
    std::function<void()> on_click;
    bool enabled {true};
    bool separator {false};
    std::vector<MenuItem> sub_items {};
    bool checked {false};
};

// Floating context-menu widget. Composed of a transparent scrim covering
// the whole window (catches outside clicks → close) plus a rounded panel
// at `position` listing menu items. Use append_context_menu(...) to add
// to a root panel — it must be appended LAST under the root so the
// rbegin hit-test lets its rows / scrim win against earlier siblings.
class ContextMenu : public jtui::Widget {
public:
    ContextMenu(jtui::PointF position,
                 std::vector<MenuItem> items,
                 std::function<void()> on_dismiss)
        : position_{position},
          items_{std::move(items)},
          on_dismiss_{std::move(on_dismiss)} {}

    [[nodiscard]] std::string_view type_name() const noexcept override {
        return "ContextMenu";
    }

    void on_click(jtui::PointF p) override {
        const auto main_r = main_panel_rect();
        const bool in_main = main_r.contains(p);
        const bool has_sub = expanded_idx_ >= 0
            && static_cast<std::size_t>(expanded_idx_) < items_.size()
            && !items_[expanded_idx_].sub_items.empty();
        const jtui::RectF sub_r =
            has_sub ? sub_panel_rect(expanded_idx_) : jtui::RectF{};
        const bool in_sub = has_sub && sub_r.contains(p);

        if (!in_main && !in_sub) {
            // 完全在两个 panel 外 = dismiss。
            if (on_dismiss_) on_dismiss_();
            return;
        }

        if (in_sub) {
            // 二级 panel 点击: 定位 sub_items 内被点中的 leaf item。
            const auto& sub = items_[expanded_idx_].sub_items;
            float y = sub_r.y + kPad;
            for (std::size_t i = 0; i < sub.size(); ++i) {
                const float h = sub[i].separator ? kSepH : kRowH;
                if (p.y >= y && p.y < y + h) {
                    if (!sub[i].separator && sub[i].enabled && sub[i].on_click) {
                        auto cb = sub[i].on_click;
                        if (on_dismiss_) on_dismiss_();
                        // 同主面板 — cb 必须 deferred 跑,避免 ContextMenu UAF
                        // ([[architecture_rules]] §3.15)。
                        if (auto* app = jtui::Application::instance()) {
                            app->post(std::move(cb));
                        } else {
                            cb();
                        }
                    }
                    return;
                }
                y += h;
            }
            return;
        }

        // 主 panel 点击。
        float y = main_r.y + kPad;
        for (std::size_t i = 0; i < items_.size(); ++i) {
            const float h = items_[i].separator ? kSepH : kRowH;
            if (p.y >= y && p.y < y + h) {
                if (items_[i].separator || !items_[i].enabled) return;
                // 带 sub_items 的项点击 = 展开二级(等价于 hover 展开)。
                // 不调 on_click,即使有也忽略。
                if (!items_[i].sub_items.empty()) {
                    expanded_idx_ = static_cast<int>(i);
                    sub_hover_idx_ = -1;
                    mark_dirty(jtui::DirtyFlags::Paint);
                    return;
                }
                if (items_[i].on_click) {
                    auto cb = items_[i].on_click;
                    if (on_dismiss_) on_dismiss_();
                    if (auto* app = jtui::Application::instance()) {
                        app->post(std::move(cb));
                    } else {
                        cb();
                    }
                }
                return;
            }
            y += h;
        }
    }

    bool tick(float /*delta*/) override { return true; }

    void on_mouse_move(jtui::PointF p) override {
        const auto main_r = main_panel_rect();
        const bool has_sub = expanded_idx_ >= 0
            && static_cast<std::size_t>(expanded_idx_) < items_.size()
            && !items_[expanded_idx_].sub_items.empty();
        const jtui::RectF sub_r =
            has_sub ? sub_panel_rect(expanded_idx_) : jtui::RectF{};
        const bool in_main = main_r.contains(p);
        const bool in_sub = has_sub && sub_r.contains(p);

        int new_hover = -1;
        int new_sub_hover = -1;
        int new_expanded = expanded_idx_;

        if (in_main) {
            float y = main_r.y + kPad;
            for (std::size_t i = 0; i < items_.size(); ++i) {
                const float h = items_[i].separator ? kSepH : kRowH;
                if (p.y >= y && p.y < y + h && !items_[i].separator
                    && items_[i].enabled) {
                    new_hover = static_cast<int>(i);
                    // 切到主面板别的项:有 sub_items 跟随展开,无则收起。
                    if (!items_[i].sub_items.empty()) {
                        new_expanded = static_cast<int>(i);
                    } else {
                        new_expanded = -1;
                    }
                    break;
                }
                y += h;
            }
            // 鼠标在主面板但落在 separator / disabled 行间隙:expanded 保持,
            // 避免主面板项之间空隙抖动收起二级。但 hover_idx_ = -1。
        } else if (in_sub) {
            // 在二级面板内:expanded 保持,主面板 hover 视觉保持 (绑 expanded)。
            float y = sub_r.y + kPad;
            const auto& sub = items_[expanded_idx_].sub_items;
            for (std::size_t i = 0; i < sub.size(); ++i) {
                const float h = sub[i].separator ? kSepH : kRowH;
                if (p.y >= y && p.y < y + h && !sub[i].separator
                    && sub[i].enabled) {
                    new_sub_hover = static_cast<int>(i);
                    break;
                }
                y += h;
            }
        } else {
            // 完全在两个面板外 = 收起二级 + 清 hover。
            new_expanded = -1;
        }

        if (new_hover != hover_idx_ || new_sub_hover != sub_hover_idx_
            || new_expanded != expanded_idx_) {
            hover_idx_ = new_hover;
            sub_hover_idx_ = new_sub_hover;
            expanded_idx_ = new_expanded;
            mark_dirty(jtui::DirtyFlags::Paint);
        }
    }

    void paint(jtui::PaintContext& ctx) const override {
        const auto& c = jtui::theme::colors();
        const jtui::RectF f = frame();

        // Scrim — invisible click-trap.
        ctx.fill_rect(f, jtui::Color{0.0F, 0.0F, 0.0F, 0.0F});

        const auto main_r = main_panel_rect();

        // 主 panel。
        ctx.fill_rounded_rect(main_r, c.bg_raised, 6.0F);
        ctx.stroke_rounded_rect(main_r, c.border, 6.0F, 1.0F);

        float y = main_r.y + kPad;
        for (std::size_t i = 0; i < items_.size(); ++i) {
            const MenuItem& it = items_[i];
            if (it.separator) {
                ctx.fill_rect(
                    jtui::RectF{main_r.x + kPad, y + kSepH * 0.5F - 0.5F,
                                 main_r.width - 2.0F * kPad, 1.0F},
                    c.border);
                y += kSepH;
                continue;
            }
            // 高亮: 鼠标 hover 或 当前展开二级的 anchor item。
            const bool highlighted =
                (static_cast<int>(i) == hover_idx_)
                || (static_cast<int>(i) == expanded_idx_);
            if (highlighted) {
                ctx.fill_rounded_rect(
                    jtui::RectF{main_r.x + 4.0F, y, main_r.width - 8.0F, kRowH - 2.0F},
                    c.accent_soft, 4.0F);
            }
            const jtui::Color label_color = it.enabled
                ? c.text_primary : c.text_muted;
            ctx.draw_text(
                jtui::RectF{main_r.x + kPad + 8.0F, y,
                             main_r.width - 2.0F * kPad - 16.0F, kRowH},
                it.label, label_color,
                jtui::TextAlignment::Leading, 13.5F);
            // sub-menu 指示符: 右侧 ▸ (U+25B8)。绘制在 shortcut 字段同位置,
            // 跟有 shortcut 的项视觉位置一致。
            if (!it.sub_items.empty()) {
                ctx.draw_text(
                    jtui::RectF{main_r.x + kPad, y,
                                 main_r.width - 2.0F * kPad - 8.0F, kRowH},
                    "\xE2\x96\xB8", label_color,
                    jtui::TextAlignment::Trailing, 12.5F);
            } else if (!it.shortcut.empty()) {
                ctx.draw_text(
                    jtui::RectF{main_r.x + kPad, y,
                                 main_r.width - 2.0F * kPad - 8.0F, kRowH},
                    it.shortcut, c.text_muted,
                    jtui::TextAlignment::Trailing, 12.5F);
            }
            y += kRowH;
        }

        // 二级 panel。
        if (expanded_idx_ >= 0
            && static_cast<std::size_t>(expanded_idx_) < items_.size()
            && !items_[expanded_idx_].sub_items.empty()) {
            const jtui::RectF sub_r = sub_panel_rect(expanded_idx_);
            ctx.fill_rounded_rect(sub_r, c.bg_raised, 6.0F);
            ctx.stroke_rounded_rect(sub_r, c.border, 6.0F, 1.0F);

            const auto& sub = items_[expanded_idx_].sub_items;
            float sy = sub_r.y + kPad;
            for (std::size_t i = 0; i < sub.size(); ++i) {
                const MenuItem& it = sub[i];
                if (it.separator) {
                    ctx.fill_rect(
                        jtui::RectF{sub_r.x + kPad, sy + kSepH * 0.5F - 0.5F,
                                     sub_r.width - 2.0F * kPad, 1.0F},
                        c.border);
                    sy += kSepH;
                    continue;
                }
                if (static_cast<int>(i) == sub_hover_idx_) {
                    ctx.fill_rounded_rect(
                        jtui::RectF{sub_r.x + 4.0F, sy,
                                     sub_r.width - 8.0F, kRowH - 2.0F},
                        c.accent_soft, 4.0F);
                }
                const jtui::Color label_color = it.enabled
                    ? c.text_primary : c.text_muted;
                // checked = true 时左侧画 ✓ (U+2713),给 label 让出 16px 缩进。
                const float label_x = sub_r.x + kPad + 8.0F + (it.checked ? 16.0F : 0.0F);
                if (it.checked) {
                    ctx.draw_text(
                        jtui::RectF{sub_r.x + kPad + 4.0F, sy, 16.0F, kRowH},
                        "\xE2\x9C\x93",
                        jtui::theme::color_for(jtui::theme::Tone::Accent),
                        jtui::TextAlignment::Leading, 13.5F);
                }
                ctx.draw_text(
                    jtui::RectF{label_x, sy,
                                 sub_r.x + sub_r.width - label_x - kPad, kRowH},
                    it.label, label_color,
                    jtui::TextAlignment::Leading, 13.5F);
                sy += kRowH;
            }
        }
    }

private:
    [[nodiscard]] jtui::RectF main_panel_rect() const noexcept {
        const float w = compute_width_(items_);
        const float h = compute_height_(items_);
        const jtui::RectF f = frame();
        float x = position_.x;
        float y = position_.y;
        if (x + w > f.x + f.width) x = f.x + f.width - w - 4.0F;
        if (y + h > f.y + f.height) y = f.y + f.height - h - 4.0F;
        if (x < f.x) x = f.x + 4.0F;
        if (y < f.y) y = f.y + 4.0F;
        return jtui::RectF{x, y, w, h};
    }

    // 二级 panel 矩形: 默认贴主 panel 右侧 0 间隙(鼠标平移不会"离开两 panel"
    // 触发收起),右侧空间不够时翻到主 panel 左侧。垂直方向跟 anchor item
    // 顶部对齐,溢出底部时上抬。
    [[nodiscard]] jtui::RectF sub_panel_rect(int anchor_idx) const noexcept {
        if (anchor_idx < 0
            || static_cast<std::size_t>(anchor_idx) >= items_.size()) {
            return jtui::RectF{};
        }
        const auto& sub_items = items_[anchor_idx].sub_items;
        const float w = compute_width_(sub_items);
        const float h = compute_height_(sub_items);
        const auto main_r = main_panel_rect();
        const jtui::RectF f = frame();

        // 计算 anchor item 顶部 y。
        float anchor_y = main_r.y + kPad;
        for (int i = 0; i < anchor_idx; ++i) {
            anchor_y += items_[static_cast<std::size_t>(i)].separator
                ? kSepH : kRowH;
        }

        float x = main_r.x + main_r.width;  // 默认贴右
        if (x + w > f.x + f.width) {
            // 右侧空间不够 → 翻到左侧。
            x = main_r.x - w;
            if (x < f.x) x = f.x + 4.0F;  // 实在不够也得显示
        }
        float y = anchor_y - kPad;
        if (y + h > f.y + f.height) y = f.y + f.height - h - 4.0F;
        if (y < f.y) y = f.y + 4.0F;
        return jtui::RectF{x, y, w, h};
    }

    [[nodiscard]] static float compute_width_(
            const std::vector<MenuItem>& items) noexcept {
        std::size_t max_label = 0;
        std::size_t max_shortcut = 0;
        bool has_sub = false;
        bool has_check = false;
        for (const auto& it : items) {
            if (it.separator) continue;
            max_label = (std::max)(max_label, it.label.size());
            max_shortcut = (std::max)(max_shortcut, it.shortcut.size());
            if (!it.sub_items.empty()) has_sub = true;
            if (it.checked) has_check = true;
        }
        float w = static_cast<float>(max_label) * 8.0F
            + static_cast<float>(max_shortcut) * 8.0F + 48.0F;
        if (has_sub) w += 16.0F;     // ▸ 留位
        if (has_check) w += 16.0F;   // ✓ 缩进
        return std::clamp(w, 180.0F, 320.0F);
    }

    [[nodiscard]] static float compute_height_(
            const std::vector<MenuItem>& items) noexcept {
        float h = 2.0F * kPad;
        for (const auto& it : items) {
            h += it.separator ? kSepH : kRowH;
        }
        return h;
    }

    static constexpr float kPad   = 6.0F;
    static constexpr float kRowH  = 30.0F;
    static constexpr float kSepH  = 9.0F;

    jtui::PointF position_;
    std::vector<MenuItem> items_;
    std::function<void()> on_dismiss_;
    mutable int hover_idx_ {-1};
    mutable int expanded_idx_ {-1};
    mutable int sub_hover_idx_ {-1};
};

}  // namespace jtcli
