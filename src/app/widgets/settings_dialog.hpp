#pragma once

#include <string>

#include "app/auto_upload.hpp"
#include "app/default_open_mode.hpp"
#include "app/i18n.hpp"
#include "app/settings.hpp"
#include "app/settings_dialog_state.hpp"
#include "jtui/jtui.hpp"

namespace jtcli {

// 「设置」模态对话框。卡片居中,4 类设置 segmented 按钮切换:
//   外观:Theme  Dark / Light
//   语言:Locale 中文 / English
//   文件:DefaultOpenMode 系统默认 / jtcli 编辑器
//   传输:AutoUploadAfterSave 开 / 关
//
// 设置切换都走对应 Manager::set,触发 on_changed signal → main rebuild,
// 整窗(含本 dialog widget)重画,active 段位自动跟上;持久化由 main.cpp
// 的 on_changed connect 接 save_settings 完成。
//
// 关闭:点 scrim / 点关闭 X / 点底部「确定」 / Esc / Enter。
class SettingsDialog : public jtui::Widget {
public:
    SettingsDialog(float window_w, float window_h)
        : window_w_{window_w}, window_h_{window_h} {
        constexpr float kCardW = 560.0F;
        constexpr float kCardH = 500.0F;
        const float card_x = (window_w - kCardW) * 0.5F;
        const float card_y = (window_h - kCardH) * 0.42F;
        card_rect_ = jtui::RectF{card_x, card_y, kCardW, kCardH};
    }

    [[nodiscard]] std::string_view type_name() const noexcept override {
        return "SettingsDialog";
    }

    void on_click(jtui::PointF p) override {
        if (!card_rect_.contains(p)) {
            SettingsDialogState::close();
            return;
        }
        if (close_btn_rect_().contains(p) || confirm_btn_rect_().contains(p)) {
            SettingsDialogState::close();
            return;
        }
        // Theme: Dark / Light
        if (theme_dark_rect_().contains(p)) {
            jtui::theme::Theme::set(jtui::theme::ThemeMode::Dark);
            return;
        }
        if (theme_light_rect_().contains(p)) {
            jtui::theme::Theme::set(jtui::theme::ThemeMode::Light);
            return;
        }
        // Locale: zh / en
        if (locale_zh_rect_().contains(p)) {
            LocaleManager::set(Locale::ZhCN);
            return;
        }
        if (locale_en_rect_().contains(p)) {
            LocaleManager::set(Locale::EnUS);
            return;
        }
        // DefaultOpenMode: System / Editor
        if (open_system_rect_().contains(p)) {
            DefaultOpenModeManager::set(DefaultOpenMode::System);
            return;
        }
        if (open_editor_rect_().contains(p)) {
            DefaultOpenModeManager::set(DefaultOpenMode::Editor);
            return;
        }
        // AutoUpload: on / off
        if (auto_on_rect_().contains(p)) {
            AutoUploadManager::set(true);
            return;
        }
        if (auto_off_rect_().contains(p)) {
            AutoUploadManager::set(false);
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
                // Esc 关闭, Enter 也关闭(没有"取消"语义,改动已即时生效)
                if (key->key_code == 0x1B || key->key_code == 0x0D) {
                    SettingsDialogState::close();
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
        ctx.fill_rounded_rect(card_rect_, c.bg_raised, 12.0F);
        ctx.stroke_rounded_rect(card_rect_, c.border, 12.0F, 1.0F);

        // 标题栏:左 "设置" + 右 关闭 X
        const float title_x = card_rect_.x + 24.0F;
        const float title_y = card_rect_.y + 22.0F;
        ctx.draw_text(
            jtui::RectF{title_x, title_y, card_rect_.width - 100.0F, 28.0F},
            tr("settings.title"),
            c.text_primary,
            jtui::TextAlignment::Leading, 18.0F, /*bold=*/true);

        // 关闭 X — 用 16px "x" 文本简洁实现, hit-test rect 在 close_btn_rect_
        ctx.draw_text(close_btn_rect_(), "x",
                      c.text_secondary,
                      jtui::TextAlignment::Center, 16.0F);

        // 标题底分隔线
        const float div_y = card_rect_.y + 60.0F;
        ctx.fill_rect(
            jtui::RectF{card_rect_.x + 24.0F, div_y,
                         card_rect_.width - 48.0F, 1.0F},
            c.border);

        // === 外观 section ===
        float y = div_y + 18.0F;
        draw_section_title_(ctx, y, tr("settings.section.appearance"));
        y += 28.0F;

        // 主题
        draw_row_label_(ctx, y, tr("settings.theme"));
        {
            const bool dark = jtui::theme::Theme::mode()
                == jtui::theme::ThemeMode::Dark;
            draw_segment_(ctx, theme_dark_rect_(),
                          tr("settings.theme.dark"), dark);
            draw_segment_(ctx, theme_light_rect_(),
                          tr("settings.theme.light"), !dark);
        }
        y += 44.0F;

        // 语言
        draw_row_label_(ctx, y, tr("settings.locale"));
        {
            const bool zh = LocaleManager::current() == Locale::ZhCN;
            draw_segment_(ctx, locale_zh_rect_(),
                          tr("settings.locale.zh"), zh);
            draw_segment_(ctx, locale_en_rect_(),
                          tr("settings.locale.en"), !zh);
        }
        y += 44.0F;

        // section 分隔线
        y += 4.0F;
        ctx.fill_rect(
            jtui::RectF{card_rect_.x + 24.0F, y,
                         card_rect_.width - 48.0F, 1.0F},
            c.border);
        y += 18.0F;

        // === 文件 section ===
        draw_section_title_(ctx, y, tr("settings.section.file"));
        y += 28.0F;

        draw_row_label_(ctx, y, tr("settings.open_mode"));
        {
            const bool sys = DefaultOpenModeManager::current()
                == DefaultOpenMode::System;
            draw_segment_(ctx, open_system_rect_(),
                          tr("settings.open_mode.system"), sys);
            draw_segment_(ctx, open_editor_rect_(),
                          tr("settings.open_mode.editor"), !sys);
        }
        y += 44.0F;

        y += 4.0F;
        ctx.fill_rect(
            jtui::RectF{card_rect_.x + 24.0F, y,
                         card_rect_.width - 48.0F, 1.0F},
            c.border);
        y += 18.0F;

        // === 传输 section ===
        draw_section_title_(ctx, y, tr("settings.section.transfer"));
        y += 28.0F;

        draw_row_label_(ctx, y, tr("settings.auto_upload"));
        {
            const bool on = AutoUploadManager::current();
            draw_segment_(ctx, auto_on_rect_(),
                          tr("settings.toggle.on"), on);
            draw_segment_(ctx, auto_off_rect_(),
                          tr("settings.toggle.off"), !on);
        }
        // 副说明 (灰色小字)
        const float hint_y = y + 28.0F;
        ctx.draw_text(
            jtui::RectF{card_rect_.x + 24.0F, hint_y,
                         card_rect_.width - 48.0F, 18.0F},
            tr("settings.auto_upload.hint"),
            c.text_muted,
            jtui::TextAlignment::Leading, 12.0F);

        // 底部 「确定」
        const auto btn = confirm_btn_rect_();
        ctx.fill_rounded_rect(
            btn, jtui::theme::color_for(jtui::theme::Tone::Accent), 6.0F);
        ctx.draw_text(btn, tr("dialog.confirm"),
                      jtui::Color{1.0F, 1.0F, 1.0F, 1.0F},
                      jtui::TextAlignment::Center, 13.5F, /*bold=*/true);
    }

private:
    static constexpr float kLabelLeftPad = 24.0F;
    static constexpr float kLabelW       = 140.0F;
    static constexpr float kSegW         = 110.0F;
    static constexpr float kSegH         = 30.0F;
    static constexpr float kSegGap       = 8.0F;
    // y 起点(row 内 segment top)= row_y - (kSegH - row_label_h) * 0.5
    // 这里 row_label 视高近似 22,所以 segment 顶往上 4px 对齐 baseline
    static constexpr float kSegYOffset   = -4.0F;

    void draw_section_title_(jtui::PaintContext& ctx, float y,
                              const std::string& text) const {
        ctx.draw_text(
            jtui::RectF{card_rect_.x + kLabelLeftPad, y,
                         card_rect_.width - kLabelLeftPad * 2.0F, 22.0F},
            text,
            jtui::theme::color_for(jtui::theme::Tone::Accent),
            jtui::TextAlignment::Leading, 13.0F, /*bold=*/true);
    }

    void draw_row_label_(jtui::PaintContext& ctx, float y,
                          const std::string& text) const {
        const auto& c = jtui::theme::colors();
        ctx.draw_text(
            jtui::RectF{card_rect_.x + kLabelLeftPad, y, kLabelW, 22.0F},
            text, c.text_primary,
            jtui::TextAlignment::Leading, 13.5F);
    }

    void draw_segment_(jtui::PaintContext& ctx, const jtui::RectF& r,
                        const std::string& text, bool active) const {
        const auto& c = jtui::theme::colors();
        if (active) {
            ctx.fill_rounded_rect(
                r, jtui::theme::color_for(jtui::theme::Tone::Accent), 6.0F);
            ctx.draw_text(r, text,
                          jtui::Color{1.0F, 1.0F, 1.0F, 1.0F},
                          jtui::TextAlignment::Center, 13.0F, /*bold=*/true);
        } else {
            ctx.fill_rounded_rect(r, c.field_bg, 6.0F);
            ctx.stroke_rounded_rect(r, c.border, 6.0F, 1.0F);
            ctx.draw_text(r, text, c.text_primary,
                          jtui::TextAlignment::Center, 13.0F);
        }
    }

    [[nodiscard]] jtui::RectF close_btn_rect_() const noexcept {
        constexpr float kBtn = 28.0F;
        return jtui::RectF{
            card_rect_.x + card_rect_.width - 16.0F - kBtn,
            card_rect_.y + 16.0F, kBtn, kBtn};
    }

    [[nodiscard]] jtui::RectF confirm_btn_rect_() const noexcept {
        constexpr float kBtnW = 90.0F;
        constexpr float kBtnH = 32.0F;
        constexpr float kPad  = 20.0F;
        return jtui::RectF{
            card_rect_.x + card_rect_.width - kPad - kBtnW,
            card_rect_.y + card_rect_.height - kPad - kBtnH,
            kBtnW, kBtnH};
    }

    // Segmented 按钮位置:label 右侧起点 (x = card.x + kLabelLeftPad + kLabelW)
    // 两段排排坐,中间 kSegGap。row_y 跟 paint 内 y 同步(那里画 label 用 y,
    // 这边 hit-test 计算同一 y)。每个 row 标尺:
    //   row0 (主题) y = div_y(60) + 18 + 28(section title) = 106  (相对 card.y)
    //   row1 (语言) y = 106 + 44 = 150
    //   row2 (打开) y = 150 + 44 + 4 + 1 + 18 + 28 = 245
    //   row3 (回传) y = 245 + 44 + 4 + 1 + 18 + 28 = 340
    [[nodiscard]] jtui::RectF seg_rect_(int row, bool right) const noexcept {
        static constexpr float kRowY[4] = {106.0F, 150.0F, 245.0F, 340.0F};
        const float x0 = card_rect_.x + kLabelLeftPad + kLabelW;
        const float xs[2] = {x0, x0 + kSegW + kSegGap};
        return jtui::RectF{xs[right ? 1 : 0],
                            card_rect_.y + kRowY[row] + kSegYOffset,
                            kSegW, kSegH};
    }

    [[nodiscard]] jtui::RectF theme_dark_rect_()   const noexcept { return seg_rect_(0, false); }
    [[nodiscard]] jtui::RectF theme_light_rect_()  const noexcept { return seg_rect_(0, true);  }
    [[nodiscard]] jtui::RectF locale_zh_rect_()    const noexcept { return seg_rect_(1, false); }
    [[nodiscard]] jtui::RectF locale_en_rect_()    const noexcept { return seg_rect_(1, true);  }
    [[nodiscard]] jtui::RectF open_system_rect_()  const noexcept { return seg_rect_(2, false); }
    [[nodiscard]] jtui::RectF open_editor_rect_()  const noexcept { return seg_rect_(2, true);  }
    [[nodiscard]] jtui::RectF auto_on_rect_()      const noexcept { return seg_rect_(3, false); }
    [[nodiscard]] jtui::RectF auto_off_rect_()     const noexcept { return seg_rect_(3, true);  }

    float window_w_;
    float window_h_;
    jtui::RectF card_rect_;
};

}  // namespace jtcli
