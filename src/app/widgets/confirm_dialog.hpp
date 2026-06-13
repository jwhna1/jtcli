#pragma once

#include "app/confirm_dialog_state.hpp"
#include "app/i18n.hpp"
#include "jtui/jtui.hpp"

namespace jtcli {

// 「危险操作确认」模态对话框 widget。比 PromptDialog 简单(没输入框,
// 只有 message + cancel/confirm 按钮)。同样的 scrim + 居中 card 模式,
// 同样接 ConfirmDialogState 的 on_changed 走 rebuild。
//
// 跟 PromptDialog 的差异:
//   - 没 TextInput child;
//   - 确定按钮按 dangerous flag 决定颜色:Danger 红色 / Accent 绿色;
//   - Esc / scrim click / Cancel 都直接 close,不调 on_confirm。
class ConfirmDialog : public jtui::Widget {
public:
    ConfirmDialog(float window_w, float window_h)
        : window_w_{window_w}, window_h_{window_h} {
        constexpr float kCardW = 480.0F;
        constexpr float kCardH = 190.0F;
        const float card_x = (window_w - kCardW) * 0.5F;
        const float card_y = (window_h - kCardH) * 0.4F;
        card_rect_ = jtui::RectF{card_x, card_y, kCardW, kCardH};
    }

    [[nodiscard]] std::string_view type_name() const noexcept override {
        return "ConfirmDialog";
    }

    void on_click(jtui::PointF p) override {
        if (!card_rect_.contains(p)) {
            // Scrim 外点击 → 取消(同 PromptDialog 行为)。
            ConfirmDialogState::close();
            return;
        }
        if (cancel_btn_rect_().contains(p)) {
            ConfirmDialogState::close();
            return;
        }
        if (confirm_btn_rect_().contains(p)) {
            do_confirm_();
            return;
        }
    }

    bool on_event(jtui::Event& ev) override {
        jtui::EventBase& base = jtui::event_base(ev);
        if (auto* key = std::get_if<jtui::KeyEvent>(&ev)) {
            if (key->kind == jtui::EventKind::KeyDown
                && (base.phase == jtui::EventPhase::Capture
                    || base.phase == jtui::EventPhase::Target
                    || base.phase == jtui::EventPhase::Bubble)) {
                if (key->key_code == 0x1B) {  // VK_ESCAPE
                    ConfirmDialogState::close();
                    base.handled = true;
                    return true;
                }
                if (key->key_code == 0x0D) {  // VK_RETURN
                    do_confirm_();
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

        // Card.
        ctx.fill_rounded_rect(card_rect_, c.bg_raised, 10.0F);
        ctx.stroke_rounded_rect(card_rect_, c.border, 10.0F, 1.0F);

        // Title。
        ctx.draw_text(
            jtui::RectF{card_rect_.x + kPad, card_rect_.y + kPad,
                         card_rect_.width - 2.0F * kPad, 24.0F},
            ConfirmDialogState::title(), c.text_primary,
            jtui::TextAlignment::Leading, 15.0F, /*bold=*/true);

        // Message body。多行显示用一个矩形 area 自动换行(jtUI 的
        // draw_text 默认会按 rect 宽度软换行)。
        ctx.draw_text(
            jtui::RectF{card_rect_.x + kPad,
                         card_rect_.y + kPad + 32.0F,
                         card_rect_.width - 2.0F * kPad,
                         card_rect_.height - kPad * 2.0F - 32.0F - kBtnH - 8.0F},
            ConfirmDialogState::message(), c.text_secondary,
            jtui::TextAlignment::Leading, 13.5F);

        // Buttons。
        const auto cancel_r = cancel_btn_rect_();
        ctx.stroke_rounded_rect(cancel_r, c.border, 6.0F, 1.0F);
        const std::string cancel_label = ConfirmDialogState::cancel_label().empty()
            ? tr("dialog.cancel") : ConfirmDialogState::cancel_label();
        ctx.draw_text(cancel_r, cancel_label, c.text_primary,
                      jtui::TextAlignment::Center, 13.5F);

        const auto confirm_r = confirm_btn_rect_();
        const jtui::Color confirm_bg = ConfirmDialogState::dangerous()
            ? jtui::theme::color_for(jtui::theme::Tone::Danger)
            : jtui::theme::color_for(jtui::theme::Tone::Accent);
        ctx.fill_rounded_rect(confirm_r, confirm_bg, 6.0F);
        const std::string confirm_label = ConfirmDialogState::confirm_label().empty()
            ? tr("dialog.confirm") : ConfirmDialogState::confirm_label();
        ctx.draw_text(confirm_r, confirm_label,
                      jtui::Color{1.0F, 1.0F, 1.0F, 1.0F},
                      jtui::TextAlignment::Center, 13.5F, /*bold=*/true);
    }

private:
    void do_confirm_() {
        // 必须**先**取 callback 副本再 close ——close() 会清 g_on_confirm,
        // 之后 cb 调用会变成空函数。callback 内部如果想自己 close 就让它
        // close;我们这里默认在调 cb 前就 close。
        auto cb = ConfirmDialogState::on_confirm_callback();
        ConfirmDialogState::close();
        if (cb) cb();
    }

    [[nodiscard]] jtui::RectF cancel_btn_rect_() const noexcept {
        const float btn_y = card_rect_.y + card_rect_.height - kPad - kBtnH;
        const float confirm_x = card_rect_.x + card_rect_.width - kPad - kBtnW;
        const float cancel_x = confirm_x - kBtnGap - kBtnW;
        return jtui::RectF{cancel_x, btn_y, kBtnW, kBtnH};
    }

    [[nodiscard]] jtui::RectF confirm_btn_rect_() const noexcept {
        const float btn_y = card_rect_.y + card_rect_.height - kPad - kBtnH;
        const float confirm_x = card_rect_.x + card_rect_.width - kPad - kBtnW;
        return jtui::RectF{confirm_x, btn_y, kBtnW, kBtnH};
    }

    static constexpr float kPad    = 20.0F;
    static constexpr float kBtnH   = 32.0F;
    static constexpr float kBtnW   = 120.0F;
    static constexpr float kBtnGap = 12.0F;

    float window_w_;
    float window_h_;
    jtui::RectF card_rect_;
};

}  // namespace jtcli
