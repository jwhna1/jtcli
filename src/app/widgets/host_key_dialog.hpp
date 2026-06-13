#pragma once

#include <string>

#include "app/host_key_dialog_state.hpp"
#include "app/i18n.hpp"
#include "jtui/jtui.hpp"

namespace jtcli {

// 服务器主机指纹校验弹窗。SshSession worker thread 在 SSH handshake 后调
// HostKeyDialogState::open_and_wait 阻塞,这个 widget 在 UI 线程渲染并
// 把用户决定通过 HostKeyDialogState::resolve 唤醒 worker。
//
// 两种 mode:
//   FirstTime — 三按钮 [拒绝] [仅本次] [信任并保存]。按钮统一 outlined
//                样式,"信任并保存" 文字 accent 色暗示推荐。
//   Mismatch  — 二按钮 [拒绝(推荐)] [接受新指纹]。Title + "接受新指纹"
//                文字均 Danger 色,警告 MITM 风险。
// 两种 mode 都用 outlined 按钮,不填充 — 跟系统按钮 hover 行为对齐
// (常态 outline,鼠标悬停加浅底色)。
//
// hover 反馈:鼠标悬停的按钮加 field_bg_hover 浅底,通过 hover_btn_id_
// + on_mouse_move + on_mouse_leave 跟踪 + mark_dirty(Paint)。
class HostKeyDialog : public jtui::Widget {
public:
    HostKeyDialog(float window_w, float window_h)
        : window_w_{window_w}, window_h_{window_h} {
        // 卡片高度按 mode 动态:Mismatch 多两行警告 hint,需要更高。
        // FirstTime 则收紧 — 字段 + 按钮没空白拉抻。
        const bool is_mismatch =
            HostKeyDialogState::is_open()
            && HostKeyDialogState::snapshot().mode
                   == HostKeyDialogState::Mode::Mismatch;
        constexpr float kCardW = 540.0F;
        const float card_h = is_mismatch ? 290.0F : 240.0F;
        const float card_x = (window_w - kCardW) * 0.5F;
        const float card_y = (window_h - card_h) * 0.4F;
        card_rect_ = jtui::RectF{card_x, card_y, kCardW, card_h};
    }

    [[nodiscard]] std::string_view type_name() const noexcept override {
        return "HostKeyDialog";
    }

    void on_click(jtui::PointF p) override {
        if (!card_rect_.contains(p)) {
            // scrim 点击:走默认安全选项 = 拒绝。Esc 同款。
            HostKeyDialogState::resolve(HostKeyDialogState::Decision::Reject);
            return;
        }
        const auto display = HostKeyDialogState::snapshot();
        if (display.mode == HostKeyDialogState::Mode::FirstTime) {
            if (btn_rect_(BtnSlot::Reject, display.mode).contains(p)) {
                HostKeyDialogState::resolve(HostKeyDialogState::Decision::Reject);
                return;
            }
            if (btn_rect_(BtnSlot::AcceptOnce, display.mode).contains(p)) {
                HostKeyDialogState::resolve(HostKeyDialogState::Decision::AcceptOnce);
                return;
            }
            if (btn_rect_(BtnSlot::AcceptSave, display.mode).contains(p)) {
                HostKeyDialogState::resolve(HostKeyDialogState::Decision::AcceptAndSave);
                return;
            }
        } else {
            if (btn_rect_(BtnSlot::Reject, display.mode).contains(p)) {
                HostKeyDialogState::resolve(HostKeyDialogState::Decision::Reject);
                return;
            }
            if (btn_rect_(BtnSlot::AcceptSave, display.mode).contains(p)) {
                HostKeyDialogState::resolve(HostKeyDialogState::Decision::AcceptAndSave);
                return;
            }
        }
    }

    bool on_event(jtui::Event& ev) override {
        jtui::EventBase& base = jtui::event_base(ev);
        if (auto* key = std::get_if<jtui::KeyEvent>(&ev)) {
            if (key->kind == jtui::EventKind::KeyDown
                && (base.phase == jtui::EventPhase::Capture
                    || base.phase == jtui::EventPhase::Target
                    || base.phase == jtui::EventPhase::Bubble)) {
                if (key->key_code == 0x1B) {  // VK_ESCAPE → 拒绝(默认安全)
                    HostKeyDialogState::resolve(HostKeyDialogState::Decision::Reject);
                    base.handled = true;
                    return true;
                }
                // 不绑 Enter:三选项的"信任并保存"和 Mismatch 的"接受新指纹"
                // 都有副作用,要求用户显式点击 — 防止误触盲按 Enter。
            }
        }
        return jtui::Widget::on_event(ev);
    }

    // jtui 框架对 hovered widget 派发 on_mouse_move,跟 dropdown 同款 hover
    // tracking 模式。我们检测 cursor 命中哪个按钮 rect,更新 hover_btn_id_,
    // 触发 paint 给该按钮加浅底。
    void on_mouse_move(jtui::PointF p) override {
        const int new_id = hit_test_btn_(p);
        if (new_id != hover_btn_id_) {
            hover_btn_id_ = new_id;
            mark_dirty(jtui::DirtyFlags::Paint);
        }
    }

    void on_mouse_leave() override {
        if (hover_btn_id_ != 0) {
            hover_btn_id_ = 0;
            mark_dirty(jtui::DirtyFlags::Paint);
        }
    }

    void paint(jtui::PaintContext& ctx) const override {
        const auto& c = jtui::theme::colors();
        const auto display = HostKeyDialogState::snapshot();

        // Scrim
        ctx.fill_rect(jtui::RectF{0.0F, 0.0F, window_w_, window_h_},
                      c.bg_overlay);
        // Card
        ctx.fill_rounded_rect(card_rect_, c.bg_raised, 10.0F);
        ctx.stroke_rounded_rect(card_rect_, c.border, 10.0F, 1.0F);

        const bool is_mismatch =
            display.mode == HostKeyDialogState::Mode::Mismatch;

        // Title
        const std::string title = is_mismatch
            ? tr("security.hostkey.title.mismatch")
            : tr("security.hostkey.title.first_time");
        const jtui::Color title_color = is_mismatch
            ? jtui::theme::color_for(jtui::theme::Tone::Danger)
            : c.text_primary;
        ctx.draw_text(
            jtui::RectF{card_rect_.x + kPad, card_rect_.y + kPad,
                         card_rect_.width - 2.0F * kPad, 24.0F},
            title, title_color, jtui::TextAlignment::Leading,
            15.0F, /*bold=*/true);

        // Fields
        const float content_x = card_rect_.x + kPad;
        const float content_w = card_rect_.width - 2.0F * kPad;
        constexpr float kRow = 24.0F;
        constexpr float kFontSize = 13.5F;
        float y = card_rect_.y + kPad + 32.0F;

        // host[:port],跟 OpenSSH 风格保持一致(22 端口省略)
        std::string host_value = display.host;
        if (display.port > 0 && display.port != 22) {
            host_value.push_back(':');
            host_value += std::to_string(display.port);
        }
        draw_field_(ctx, content_x, content_w, y, kRow, kFontSize,
                     tr("security.hostkey.host"), host_value, c);
        y += kRow;
        draw_field_(ctx, content_x, content_w, y, kRow, kFontSize,
                     tr("security.hostkey.key_type"), display.key_type, c);
        y += kRow;
        draw_field_(ctx, content_x, content_w, y, kRow, kFontSize,
                     "SHA256", display.sha256_b64, c);
        y += kRow;
        draw_field_(ctx, content_x, content_w, y, kRow, kFontSize,
                     "MD5", display.md5_hex, c);

        // Mismatch 特有:警告 hint(占两行)
        if (is_mismatch) {
            y += kRow + 4.0F;
            const float warn_h = kRow * 2.0F;
            ctx.draw_text(
                jtui::RectF{content_x, y, content_w, warn_h},
                tr("security.hostkey.mismatch_hint"),
                jtui::theme::color_for(jtui::theme::Tone::Warning),
                jtui::TextAlignment::Leading, kFontSize);
        }

        // Buttons — 统一 outlined 风格,hover 时加浅底色。
        if (is_mismatch) {
            const auto reject_r = btn_rect_(BtnSlot::Reject, display.mode);
            const auto accept_r = btn_rect_(BtnSlot::AcceptSave, display.mode);
            paint_outlined_btn_(ctx, reject_r, hover_btn_id_ == 1,
                                 tr("security.hostkey.btn.reject_recommended"),
                                 c.text_primary, c);
            // "接受新指纹" — danger 色文字,hover 仍用中性浅底(不用 danger
            // 实色填充,避免视觉太抢且按下时反差更明显)。
            paint_outlined_btn_(ctx, accept_r, hover_btn_id_ == 3,
                                 tr("security.hostkey.btn.accept_new"),
                                 jtui::theme::color_for(jtui::theme::Tone::Danger), c);
        } else {
            const auto reject_r = btn_rect_(BtnSlot::Reject, display.mode);
            const auto once_r   = btn_rect_(BtnSlot::AcceptOnce, display.mode);
            const auto save_r   = btn_rect_(BtnSlot::AcceptSave, display.mode);
            paint_outlined_btn_(ctx, reject_r, hover_btn_id_ == 1,
                                 tr("security.hostkey.btn.reject"),
                                 c.text_primary, c);
            paint_outlined_btn_(ctx, once_r, hover_btn_id_ == 2,
                                 tr("security.hostkey.btn.accept_once"),
                                 c.text_primary, c);
            // "信任并保存" — accent 色文字,推荐操作的视觉提示。
            paint_outlined_btn_(ctx, save_r, hover_btn_id_ == 3,
                                 tr("security.hostkey.btn.accept_save"),
                                 jtui::theme::color_for(jtui::theme::Tone::Accent), c);
        }
    }

private:
    static constexpr float kPad = 20.0F;
    static constexpr float kBtnH = 32.0F;
    static constexpr float kBtnGap = 10.0F;

    // 字段行: 左 90px 标签副色,右剩余宽度值主色。
    void draw_field_(jtui::PaintContext& ctx, float x, float w, float y,
                      float row, float font_size,
                      const std::string& label, const std::string& value,
                      const jtui::theme::SemanticColor& c) const {
        constexpr float kLabelW = 90.0F;
        ctx.draw_text(jtui::RectF{x, y, kLabelW, row}, label, c.text_secondary,
                      jtui::TextAlignment::Leading, font_size);
        ctx.draw_text(jtui::RectF{x + kLabelW, y, w - kLabelW, row},
                      value, c.text_primary,
                      jtui::TextAlignment::Leading, font_size);
    }

    // 统一 outlined 按钮:常态描边 + 文字色 (label_color);hover 时加 1px
    // 浅底色 + 描边变实。所有按钮同款,只 label_color 区分语义(中性 /
    // accent 推荐 / danger 警告)。
    void paint_outlined_btn_(jtui::PaintContext& ctx, const jtui::RectF& r,
                              bool is_hovered,
                              const std::string& label,
                              const jtui::Color& label_color,
                              const jtui::theme::SemanticColor& c) const {
        if (is_hovered) {
            ctx.fill_rounded_rect(r, c.field_bg_hover, 6.0F);
        }
        ctx.stroke_rounded_rect(
            r, is_hovered ? c.border_strong : c.border, 6.0F, 1.0F);
        ctx.draw_text(r, label, label_color,
                      jtui::TextAlignment::Center, 13.5F);
    }

    // 按钮槽位 → rect。按钮宽度统一(让三按钮等宽更整齐),从右往左排。
    enum class BtnSlot { Reject, AcceptOnce, AcceptSave };
    [[nodiscard]] jtui::RectF btn_rect_(BtnSlot slot,
                                          HostKeyDialogState::Mode mode) const {
        constexpr float kBtnW = 120.0F;
        const float btn_y = card_rect_.y + card_rect_.height - kPad - kBtnH;
        const float right_x = card_rect_.x + card_rect_.width - kPad;
        // FirstTime 三按钮:从右到左 [Save][Once][Reject]
        // Mismatch 二按钮:从右到左 [Save(=AcceptNew)][Reject]
        if (mode == HostKeyDialogState::Mode::FirstTime) {
            switch (slot) {
            case BtnSlot::AcceptSave:
                return jtui::RectF{right_x - kBtnW, btn_y, kBtnW, kBtnH};
            case BtnSlot::AcceptOnce:
                return jtui::RectF{right_x - kBtnW * 2.0F - kBtnGap,
                                     btn_y, kBtnW, kBtnH};
            case BtnSlot::Reject:
                return jtui::RectF{right_x - kBtnW * 3.0F - kBtnGap * 2.0F,
                                     btn_y, kBtnW, kBtnH};
            }
        } else {
            switch (slot) {
            case BtnSlot::AcceptSave:
                return jtui::RectF{right_x - kBtnW, btn_y, kBtnW, kBtnH};
            case BtnSlot::Reject:
                return jtui::RectF{right_x - kBtnW * 2.0F - kBtnGap,
                                     btn_y, kBtnW, kBtnH};
            case BtnSlot::AcceptOnce:
                break;  // Mismatch 模式没有这个槽
            }
        }
        return jtui::RectF{0.0F, 0.0F, 0.0F, 0.0F};
    }

    // 根据 cursor 位置返回 hover 中的按钮 id(0=none / 1=Reject / 2=Once /
    // 3=Save)。on_mouse_move 调用,paint 据此画 hover 底色。
    [[nodiscard]] int hit_test_btn_(jtui::PointF p) const {
        const auto display = HostKeyDialogState::snapshot();
        if (btn_rect_(BtnSlot::Reject, display.mode).contains(p)) return 1;
        if (display.mode == HostKeyDialogState::Mode::FirstTime
            && btn_rect_(BtnSlot::AcceptOnce, display.mode).contains(p)) {
            return 2;
        }
        if (btn_rect_(BtnSlot::AcceptSave, display.mode).contains(p)) return 3;
        return 0;
    }

    float window_w_;
    float window_h_;
    jtui::RectF card_rect_;
    int hover_btn_id_ {0};  // 0=none, 1=Reject, 2=Once, 3=Save
};

}  // namespace jtcli
