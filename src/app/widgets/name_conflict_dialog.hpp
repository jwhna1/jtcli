#pragma once

#include "app/i18n.hpp"
#include "app/name_conflict_dialog_state.hpp"
#include "jtui/jtui.hpp"

namespace jtcli {

// 「目标已存在」冲突模态对话框 widget。沿用 ConfirmDialog 的 scrim + 居中
// card 模式;按钮布局:
//   row 1 (主操作 4 按钮,左对齐): 覆盖 跳过 全部覆盖 全部跳过
//   row 2 (取消,右下角)         :                            取消
// 取消单独一行刻意拉远距离,避免用户从"覆盖"惯性扫向右侧误点退出整批。
//
// 任何关闭路径都走 NameConflictDialogState::dismiss(Choice) — dismiss 内部
// 调 callback + 清状态,语义保证 transfer worker 的 std::promise 必定被
// 填一次(否则 worker 永远卡 fut.wait)。
class NameConflictDialog : public jtui::Widget {
public:
    NameConflictDialog(float window_w, float window_h)
        : window_w_{window_w}, window_h_{window_h} {
        constexpr float kCardW = 540.0F;
        constexpr float kCardH = 220.0F;
        const float card_x = (window_w - kCardW) * 0.5F;
        const float card_y = (window_h - kCardH) * 0.4F;
        card_rect_ = jtui::RectF{card_x, card_y, kCardW, kCardH};
    }

    [[nodiscard]] std::string_view type_name() const noexcept override {
        return "NameConflictDialog";
    }

    void on_click(jtui::PointF p) override {
        if (!card_rect_.contains(p)) {
            // Scrim 外点击 → 取消整批。
            NameConflictDialogState::dismiss(
                NameConflictDialogState::Choice::Cancel);
            return;
        }
        using C = NameConflictDialogState::Choice;
        if (btn_overwrite_rect_().contains(p))       { dismiss_(C::Overwrite); return; }
        if (btn_skip_rect_().contains(p))            { dismiss_(C::Skip); return; }
        if (btn_overwrite_all_rect_().contains(p))   { dismiss_(C::OverwriteAll); return; }
        if (btn_skip_all_rect_().contains(p))        { dismiss_(C::SkipAll); return; }
        if (btn_cancel_rect_().contains(p))          { dismiss_(C::Cancel); return; }
    }

    bool on_event(jtui::Event& ev) override {
        jtui::EventBase& base = jtui::event_base(ev);
        if (auto* key = std::get_if<jtui::KeyEvent>(&ev)) {
            if (key->kind == jtui::EventKind::KeyDown) {
                if (key->key_code == 0x1B) {  // VK_ESCAPE
                    dismiss_(NameConflictDialogState::Choice::Cancel);
                    base.handled = true;
                    return true;
                }
                if (key->key_code == 0x0D) {  // VK_RETURN — 默认覆盖(主操作)
                    dismiss_(NameConflictDialogState::Choice::Overwrite);
                    base.handled = true;
                    return true;
                }
            }
        }
        return jtui::Widget::on_event(ev);
    }

    void paint(jtui::PaintContext& ctx) const override {
        const auto& c = jtui::theme::colors();

        // Scrim。
        ctx.fill_rect(jtui::RectF{0.0F, 0.0F, window_w_, window_h_},
                      c.bg_overlay);

        // Card。
        ctx.fill_rounded_rect(card_rect_, c.bg_raised, 10.0F);
        ctx.stroke_rounded_rect(card_rect_, c.border, 10.0F, 1.0F);

        // Title。
        ctx.draw_text(
            jtui::RectF{card_rect_.x + kPad, card_rect_.y + kPad,
                         card_rect_.width - 2.0F * kPad, 24.0F},
            NameConflictDialogState::title(), c.text_primary,
            jtui::TextAlignment::Leading, 15.0F, /*bold=*/true);

        // Message — 自动按 rect 宽度软换行。message 内嵌远端绝对路径,
        // 极长路径靠 jtUI 的 draw_text 内部 ellipsis 兜底,不再特殊处理。
        ctx.draw_text(
            jtui::RectF{card_rect_.x + kPad,
                         card_rect_.y + kPad + 32.0F,
                         card_rect_.width - 2.0F * kPad,
                         64.0F},
            NameConflictDialogState::message(), c.text_secondary,
            jtui::TextAlignment::Leading, 13.5F);

        // Row 1: 主操作 4 按钮。覆盖默认 Accent 强调(常见选项),跳过 outline,
        // 全部覆盖 / 全部跳过 都 outline 弱化(sticky 是次选,鼓励用户主动
        // 决策每个文件)。
        draw_solid_btn_(ctx, btn_overwrite_rect_(),
                         NameConflictDialogState::overwrite_label(),
                         jtui::theme::Tone::Accent);
        draw_outline_btn_(ctx, btn_skip_rect_(),
                           NameConflictDialogState::skip_label());
        draw_outline_btn_(ctx, btn_overwrite_all_rect_(),
                           NameConflictDialogState::overwrite_all_label());
        draw_outline_btn_(ctx, btn_skip_all_rect_(),
                           NameConflictDialogState::skip_all_label());

        // Row 2: 取消(危险色暗示"放弃整批")。
        const auto cn_r = btn_cancel_rect_();
        const jtui::Color cn_bg = jtui::theme::color_for(jtui::theme::Tone::Danger);
        ctx.fill_rounded_rect(cn_r, cn_bg, 6.0F);
        const std::string cn_label = NameConflictDialogState::cancel_label().empty()
            ? tr("dialog.cancel") : NameConflictDialogState::cancel_label();
        ctx.draw_text(cn_r, cn_label,
                      jtui::Color{1.0F, 1.0F, 1.0F, 1.0F},
                      jtui::TextAlignment::Center, 13.5F, /*bold=*/true);
    }

private:
    void dismiss_(NameConflictDialogState::Choice choice) {
        NameConflictDialogState::dismiss(choice);
    }

    void draw_solid_btn_(jtui::PaintContext& ctx, const jtui::RectF& r,
                          const std::string& label,
                          jtui::theme::Tone tone) const {
        const jtui::Color bg = jtui::theme::color_for(tone);
        ctx.fill_rounded_rect(r, bg, 6.0F);
        ctx.draw_text(r, label,
                      jtui::Color{1.0F, 1.0F, 1.0F, 1.0F},
                      jtui::TextAlignment::Center, 13.5F, /*bold=*/true);
    }

    void draw_outline_btn_(jtui::PaintContext& ctx, const jtui::RectF& r,
                            const std::string& label) const {
        const auto& c = jtui::theme::colors();
        ctx.stroke_rounded_rect(r, c.border, 6.0F, 1.0F);
        ctx.draw_text(r, label, c.text_primary,
                      jtui::TextAlignment::Center, 13.5F);
    }

    // 按钮 rect 计算。row1 4 按钮从 card 左侧 pad 起依次排,row2 单 cancel
    // 居右下。
    [[nodiscard]] jtui::RectF btn_row1_(int idx) const noexcept {
        const float row_y = card_rect_.y + card_rect_.height
            - kPad - kBtnH - 12.0F - kBtnH;
        const float x = card_rect_.x + kPad
            + static_cast<float>(idx) * (kBtnW + kBtnGap);
        return jtui::RectF{x, row_y, kBtnW, kBtnH};
    }
    [[nodiscard]] jtui::RectF btn_overwrite_rect_() const noexcept     { return btn_row1_(0); }
    [[nodiscard]] jtui::RectF btn_skip_rect_() const noexcept           { return btn_row1_(1); }
    [[nodiscard]] jtui::RectF btn_overwrite_all_rect_() const noexcept  { return btn_row1_(2); }
    [[nodiscard]] jtui::RectF btn_skip_all_rect_() const noexcept       { return btn_row1_(3); }
    [[nodiscard]] jtui::RectF btn_cancel_rect_() const noexcept {
        const float btn_y = card_rect_.y + card_rect_.height - kPad - kBtnH;
        const float btn_x = card_rect_.x + card_rect_.width - kPad - kBtnW;
        return jtui::RectF{btn_x, btn_y, kBtnW, kBtnH};
    }

    static constexpr float kPad    = 20.0F;
    static constexpr float kBtnH   = 32.0F;
    static constexpr float kBtnW   = 115.0F;
    static constexpr float kBtnGap = 8.0F;

    float window_w_;
    float window_h_;
    jtui::RectF card_rect_;
};

}  // namespace jtcli
