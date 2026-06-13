#pragma once

#include <memory>
#include <string>
#include <utility>

#include "app/i18n.hpp"
#include "app/prompt_dialog_state.hpp"
#include "jtui/jtui.hpp"

namespace jtcli {

// Modal "name input" dialog widget. Reads its content from the
// PromptDialogState singleton; a fresh PromptDialog is mounted on every
// state change (open / close / error). Centered card with title, single
// TextInput, optional error band, and Cancel / OK buttons.
//
// Append last to the root panel so its scrim (full-window) wins over the
// hit-test of the underlying widgets — same pattern as the new-connection
// modal and the context menu (§3.4).
class PromptDialog : public jtui::Widget {
public:
    PromptDialog(float window_w, float window_h)
        : window_w_{window_w}, window_h_{window_h} {
        // Card layout — kept compact (single TextInput is the only field).
        constexpr float kCardW = 420.0F;
        constexpr float kCardH = 200.0F;
        const float card_x = (window_w - kCardW) * 0.5F;
        const float card_y = (window_h - kCardH) * 0.4F;
        card_rect_ = jtui::RectF{card_x, card_y, kCardW, kCardH};

        // TextInput child — we own the raw pointer for read access in the
        // confirm path. The Widget child list owns the unique_ptr。
        // 密码模式(open_password 触发)走 set_password(true),字符遮蔽,
        // 给"重新输入密码"这种敏感场景用。
        auto input = std::make_unique<jtui::TextInput>("");
        input->set_text(PromptDialogState::initial_value());
        if (PromptDialogState::is_password()) {
            input->set_password(true);
        }
        input->set_frame(jtui::RectF{
            card_x + kPad,
            card_y + kCardH - kPad - kBtnH - kRowGap - kRowH,
            kCardW - 2.0F * kPad, kRowH});
        input_ = input.get();
        append_child(std::move(input));
    }

    [[nodiscard]] std::string_view type_name() const noexcept override {
        return "PromptDialog";
    }

    void on_click(jtui::PointF p) override {
        if (!card_rect_.contains(p)) {
            // Scrim click → cancel. Same convention as the context menu's
            // outside-click dismiss.
            PromptDialogState::close();
            return;
        }
        if (cancel_btn_rect_().contains(p)) {
            PromptDialogState::close();
            return;
        }
        if (confirm_btn_rect_().contains(p)) {
            do_confirm_();
            return;
        }
    }

    // Capture-phase Enter / Escape so the focused TextInput child doesn't
    // swallow them — TextInput's handle_key_down does nothing for these
    // (same trick as FindBar / FileBrowser path bar).
    bool on_event(jtui::Event& ev) override {
        jtui::EventBase& base = jtui::event_base(ev);
        if (auto* key = std::get_if<jtui::KeyEvent>(&ev)) {
            if (key->kind == jtui::EventKind::KeyDown
                && (base.phase == jtui::EventPhase::Capture
                    || base.phase == jtui::EventPhase::Target
                    || base.phase == jtui::EventPhase::Bubble)) {
                if (key->key_code == 0x1B) {  // VK_ESCAPE
                    PromptDialogState::close();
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

        // Scrim — full-window dim that absorbs background clicks.
        ctx.fill_rect(jtui::RectF{0.0F, 0.0F, window_w_, window_h_},
                      c.bg_overlay);

        // Card.
        ctx.fill_rounded_rect(card_rect_, c.bg_raised, 10.0F);
        ctx.stroke_rounded_rect(card_rect_, c.border, 10.0F, 1.0F);

        // Title.
        ctx.draw_text(
            jtui::RectF{card_rect_.x + kPad, card_rect_.y + kPad,
                         card_rect_.width - 2.0F * kPad, 24.0F},
            PromptDialogState::title(), c.text_primary,
            jtui::TextAlignment::Leading, 15.0F, /*bold=*/true);

        // Label above the input.
        ctx.draw_text(
            jtui::RectF{card_rect_.x + kPad, card_rect_.y + kPad + 28.0F,
                         card_rect_.width - 2.0F * kPad, 18.0F},
            PromptDialogState::label(), c.text_secondary,
            jtui::TextAlignment::Leading, 13.0F);

        // Error band — only painted when state has one.
        const std::string& err = PromptDialogState::error();
        if (!err.empty()) {
            const float err_y = card_rect_.y + card_rect_.height
                              - kPad - kBtnH - kRowGap - 18.0F;
            ctx.draw_text(
                jtui::RectF{card_rect_.x + kPad, err_y,
                             card_rect_.width - 2.0F * kPad, 16.0F},
                err, jtui::theme::color_for(jtui::theme::Tone::Danger),
                jtui::TextAlignment::Leading, 12.5F);
        }

        // Buttons — drawn manually as text + rect since we don't own the
        // jtui::Button instances (they'd be children too). Hit-test is
        // done in on_click via the same rects.
        const auto cancel_r = cancel_btn_rect_();
        ctx.stroke_rounded_rect(cancel_r, c.border, 6.0F, 1.0F);
        ctx.draw_text(cancel_r, tr("dialog.cancel"), c.text_primary,
                      jtui::TextAlignment::Center, 13.5F);

        const auto confirm_r = confirm_btn_rect_();
        ctx.fill_rounded_rect(
            confirm_r, jtui::theme::color_for(jtui::theme::Tone::Accent),
            6.0F);
        ctx.draw_text(confirm_r, tr("dialog.confirm"),
                      jtui::Color{1.0F, 1.0F, 1.0F, 1.0F},
                      jtui::TextAlignment::Center, 13.5F, /*bold=*/true);
    }

private:
    void do_confirm_() {
        if (input_ == nullptr) return;
        std::string text = input_->text();
        // 密码模式禁用 trim — 真实密码可能含首尾空格,trim 会改变内容导致
        // 永远登录不上。文件名 / 普通文本场景才走 trim(防"newdir " 类
        // sftp_mkdir 出怪 entries)。
        if (!PromptDialogState::is_password()) {
            while (!text.empty() && (text.back() == ' ' || text.back() == '\t')) {
                text.pop_back();
            }
            std::size_t lead = 0;
            while (lead < text.size() && (text[lead] == ' ' || text[lead] == '\t')) {
                ++lead;
            }
            text.erase(0, lead);
        }
        const auto& cb = PromptDialogState::on_confirm_callback();
        if (cb) cb(text);
        // Dialog stays open if the callback called set_error(); otherwise
        // it should have called close() itself.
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
    static constexpr float kRowH   = 32.0F;
    static constexpr float kRowGap = 12.0F;
    static constexpr float kBtnH   = 32.0F;
    static constexpr float kBtnW   = 80.0F;
    static constexpr float kBtnGap = 10.0F;

    float window_w_;
    float window_h_;
    jtui::RectF card_rect_;
    jtui::TextInput* input_ {nullptr};
};

}  // namespace jtcli
