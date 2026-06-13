#pragma once

#include <cstdio>
#include <memory>
#include <string>
#include <utility>

#include "app/i18n.hpp"
#include "app/permission_dialog_state.hpp"
#include "jtui/jtui.hpp"

namespace jtcli {

// chmod 权限对话框 — owner / group / other 三组 r/w/x 复选框 + 数字
// mode TextInput,两侧互绑 (任意一边变更同步到 state.mode,paint 时
// 从 state.mode 读回再渲染)。同 PromptDialog/ConfirmDialog 是单例
// state + signal 驱动的 modal,append 在 root 末尾保证 hit-test 优先。
//
// 布局 (480 × 320):
//   ┌── 标题 ──────────────────────────────────┐
//   │ 修改 /path/to/file 的权限                  │
//   │                                            │
//   │ ┌─ owner ─┐ ┌─ group ─┐ ┌─ other ─┐         │
//   │ │ □r □w □x │ │ □r □w □x │ │ □r □w □x │         │
//   │ └─────────┘ └─────────┘ └─────────┘         │
//   │                                            │
//   │ 数字 mode: [0644____]                      │
//   │ 错误带:                                    │
//   │                            [取消] [确定]   │
//   └────────────────────────────────────────────┘
class PermissionDialog : public jtui::Widget {
public:
    PermissionDialog(float window_w, float window_h)
        : window_w_{window_w}, window_h_{window_h} {
        constexpr float kCardW = 520.0F;
        constexpr float kCardH = 300.0F;
        const float card_x = (window_w - kCardW) * 0.5F;
        const float card_y = (window_h - kCardH) * 0.4F;
        card_rect_ = jtui::RectF{card_x, card_y, kCardW, kCardH};

        // mode TextInput child — 用户可直接键入 0644 之类。tick / state
        // 变化时把它跟 state.mode 双向同步。
        char buf[8];
        std::snprintf(buf, sizeof(buf), "%04o", PermissionDialogState::mode());
        auto input = std::make_unique<jtui::TextInput>("");
        input->set_text(buf);
        input->set_frame(mode_input_rect_());
        input_ = input.get();
        last_synced_mode_ = PermissionDialogState::mode();
        append_child(std::move(input));
    }

    [[nodiscard]] std::string_view type_name() const noexcept override {
        return "PermissionDialog";
    }

    bool tick(float /*delta*/) override {
        // input 文本 → state.mode (用户键入)
        // state.mode → input 文本 (复选框点击改 state)
        // 用 last_synced_mode_ 区分谁更新的。
        if (input_ == nullptr) return true;
        input_->set_frame(mode_input_rect_());

        const std::string& text = input_->text();
        unsigned int parsed = 0;
        bool valid = false;
        if (!text.empty()) {
            // 接受 8 进制 (0644 / 644 都行) 12 位以内。
            unsigned int v = 0;
            bool ok = true;
            for (char ch : text) {
                if (ch < '0' || ch > '7') { ok = false; break; }
                v = v * 8u + static_cast<unsigned int>(ch - '0');
                if (v > 07777u) { ok = false; break; }
            }
            if (ok) {
                parsed = v;
                valid = true;
            }
        }
        const unsigned int state_mode = PermissionDialogState::mode();
        if (valid && parsed != last_synced_mode_ && parsed != state_mode) {
            // 用户改了 input,推到 state。
            PermissionDialogState::set_mode(parsed);
            last_synced_mode_ = parsed;
        } else if (state_mode != last_synced_mode_) {
            // 复选框改了 state,推到 input。
            char buf[8];
            std::snprintf(buf, sizeof(buf), "%04o", state_mode);
            input_->set_text(buf);
            last_synced_mode_ = state_mode;
        }
        return true;
    }

    void on_click(jtui::PointF p) override {
        if (!card_rect_.contains(p)) {
            PermissionDialogState::close();
            return;
        }
        // 复选框 hit-test。
        for (int i = 0; i < 9; ++i) {
            if (cb_rect_(i).contains(p)) {
                const unsigned int bit = static_cast<unsigned int>(1u << (8 - i));
                const unsigned int cur = PermissionDialogState::mode();
                PermissionDialogState::set_mode(cur ^ bit);
                return;
            }
        }
        if (cancel_btn_rect_().contains(p)) {
            PermissionDialogState::close();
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
                if (key->key_code == 0x1B) {
                    PermissionDialogState::close();
                    base.handled = true;
                    return true;
                }
                if (key->key_code == 0x0D) {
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

        // Scrim
        ctx.fill_rect(jtui::RectF{0.0F, 0.0F, window_w_, window_h_},
                      c.bg_overlay);

        // Card
        ctx.fill_rounded_rect(card_rect_, c.bg_raised, 10.0F);
        ctx.stroke_rounded_rect(card_rect_, c.border, 10.0F, 1.0F);

        // Title
        ctx.draw_text(
            jtui::RectF{card_rect_.x + kPad, card_rect_.y + kPad,
                         card_rect_.width - 2.0F * kPad, 24.0F},
            PermissionDialogState::title(), c.text_primary,
            jtui::TextAlignment::Leading, 15.0F, /*bold=*/true);

        // Target path
        ctx.draw_text(
            jtui::RectF{card_rect_.x + kPad, card_rect_.y + kPad + 26.0F,
                         card_rect_.width - 2.0F * kPad, 18.0F},
            PermissionDialogState::target_label(), c.text_secondary,
            jtui::TextAlignment::Leading, 12.5F);

        // 三组复选框,每组三个 (r w x),9 个 bit。
        const unsigned int mode = PermissionDialogState::mode();
        const char* group_labels[3] = {"owner", "group", "other"};
        const char* perm_labels[3] = {"r", "w", "x"};
        for (int g = 0; g < 3; ++g) {
            const float gx = group_x_(g);
            ctx.draw_text(
                jtui::RectF{gx, group_y_() - 22.0F, kGroupW, 18.0F},
                group_labels[g], c.text_secondary,
                jtui::TextAlignment::Leading, 12.5F, /*bold=*/true);
            for (int p = 0; p < 3; ++p) {
                const int idx = g * 3 + p;
                const auto r = cb_rect_(idx);
                ctx.stroke_rounded_rect(r, c.border, 3.0F, 1.0F);
                const unsigned int bit = static_cast<unsigned int>(1u << (8 - idx));
                const bool on = (mode & bit) != 0;
                if (on) {
                    jtui::RectF inner{r.x + 3.0F, r.y + 3.0F,
                                       r.width - 6.0F, r.height - 6.0F};
                    ctx.fill_rounded_rect(
                        inner,
                        jtui::theme::color_for(jtui::theme::Tone::Accent),
                        2.0F);
                }
                ctx.draw_text(
                    jtui::RectF{r.x + r.width + 4.0F, r.y - 2.0F, 14.0F, kCbSz + 4.0F},
                    perm_labels[p], c.text_primary,
                    jtui::TextAlignment::Leading, 13.0F);
            }
        }

        // 「数字 mode」label (TextInput 自己 paint)
        ctx.draw_text(
            jtui::RectF{card_rect_.x + kPad, mode_input_rect_().y - 18.0F,
                         200.0F, 16.0F},
            tr("perm.numeric_label"), c.text_secondary,
            jtui::TextAlignment::Leading, 12.5F);

        // Error
        const std::string& err = PermissionDialogState::error();
        if (!err.empty()) {
            const float err_y = card_rect_.y + card_rect_.height
                              - kPad - kBtnH - kRowGap - 18.0F;
            ctx.draw_text(
                jtui::RectF{card_rect_.x + kPad, err_y,
                             card_rect_.width - 2.0F * kPad, 16.0F},
                err, jtui::theme::color_for(jtui::theme::Tone::Danger),
                jtui::TextAlignment::Leading, 12.5F);
        }

        // Buttons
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
        const auto& cb = PermissionDialogState::on_confirm_callback();
        if (cb) cb(PermissionDialogState::mode());
    }

    [[nodiscard]] float group_y_() const noexcept {
        return card_rect_.y + kPad + 78.0F;
    }
    [[nodiscard]] float group_x_(int g) const noexcept {
        return card_rect_.x + kPad + static_cast<float>(g) * (kGroupW + kGroupGap);
    }
    [[nodiscard]] jtui::RectF cb_rect_(int idx) const noexcept {
        const int g = idx / 3;
        const int p = idx % 3;
        const float gx = group_x_(g);
        const float gy = group_y_();
        return jtui::RectF{
            gx + static_cast<float>(p) * (kCbSz + 24.0F),
            gy, kCbSz, kCbSz};
    }
    [[nodiscard]] jtui::RectF mode_input_rect_() const noexcept {
        return jtui::RectF{
            card_rect_.x + kPad,
            card_rect_.y + kPad + 78.0F + kCbSz + 26.0F,
            120.0F, 28.0F};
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
    static constexpr float kRowGap = 12.0F;
    static constexpr float kBtnH   = 32.0F;
    static constexpr float kBtnW   = 80.0F;
    static constexpr float kBtnGap = 10.0F;
    static constexpr float kCbSz   = 18.0F;
    static constexpr float kGroupW = 130.0F;
    static constexpr float kGroupGap = 8.0F;

    float window_w_;
    float window_h_;
    jtui::RectF card_rect_;
    jtui::TextInput* input_ {nullptr};
    unsigned int last_synced_mode_ {0};
};

}  // namespace jtcli
