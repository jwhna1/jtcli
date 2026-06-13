#pragma once

#include <cstdint>
#include <string>

#include "app/about_dialog_state.hpp"
#include "app/icon_resource.hpp"
#include "app/i18n.hpp"
#include "app/native/file_picker.hpp"
#include "app/version.hpp"
#include "jtui/jtui.hpp"

namespace jtcli {

// 「关于」模态对话框。展示产品信息 + 特性列表 + 技术栈 + 官网 + 协议。
// Esc / scrim / 确定按钮关闭。
//
// 布局自顶向下:
//   1. logo(56px PNG) + JTcli 标题 + 标语
//   2. 分隔线
//   3. 简介 (1 行)
//   4. "主要特性" 小节 + 5 条 bullet
//   5. "技术栈" 小节 + 1 行说明
//   6. 信息行 (团队 / 官网 / 作者 / 邮箱 / 协议)
//   7. 版权 + 确定按钮
class AboutDialog : public jtui::Widget {
public:
    AboutDialog(float window_w, float window_h)
        : window_w_{window_w}, window_h_{window_h} {
        constexpr float kCardW = 600.0F;
        constexpr float kCardH = 620.0F;
        const float card_x = (window_w - kCardW) * 0.5F;
        const float card_y = (window_h - kCardH) * 0.42F;
        card_rect_ = jtui::RectF{card_x, card_y, kCardW, kCardH};
    }

    [[nodiscard]] std::string_view type_name() const noexcept override {
        return "AboutDialog";
    }

    void on_click(jtui::PointF p) override {
        if (!card_rect_.contains(p)) {
            AboutDialogState::close();
            return;
        }
        if (confirm_btn_rect_().contains(p)) {
            AboutDialogState::close();
            return;
        }
        if (link_mail_rect_().contains(p)) {
            shell_open_file("mailto:jwhna1@gmail.com");
            return;
        }
        if (link_site_rect_().contains(p)) {
            shell_open_file("https://jtai.cc");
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
                if (key->key_code == 0x1B || key->key_code == 0x0D) {
                    AboutDialogState::close();
                    base.handled = true;
                    return true;
                }
            }
        }
        return jtui::Widget::on_event(ev);
    }

    void paint(jtui::PaintContext& ctx) const override {
        const auto& c = jtui::theme::colors();
        const jtui::Color accent =
            jtui::theme::color_for(jtui::theme::Tone::Accent);

        // Scrim
        ctx.fill_rect(jtui::RectF{0.0F, 0.0F, window_w_, window_h_},
                      c.bg_overlay);

        // Card
        ctx.fill_rounded_rect(card_rect_, c.bg_raised, 12.0F);
        ctx.stroke_rounded_rect(card_rect_, c.border, 12.0F, 1.0F);

        const float pad_x = 28.0F;
        const float content_x = card_rect_.x + pad_x;
        const float content_w = card_rect_.width - pad_x * 2.0F;

        // 1. Logo + 标题 + tagline
        const float logo_size = 56.0F;
        const float logo_y = card_rect_.y + 28.0F;
        const jtui::RectF logo_rect{content_x, logo_y, logo_size, logo_size};
        const auto& icon_pix = app_icon_pixels();
        if (!icon_pix.empty()) {
            ctx.draw_texture(logo_rect, icon_pix);
        } else {
            ctx.fill_rounded_rect(
                logo_rect, jtui::Color{0.10F, 0.12F, 0.16F, 1.0F}, 10.0F);
            ctx.draw_text(
                logo_rect, ">_", accent,
                jtui::TextAlignment::Center, 22.0F, /*bold=*/true);
        }

        const float text_x = content_x + logo_size + 18.0F;
        ctx.draw_text(
            jtui::RectF{text_x, logo_y, content_w - logo_size - 18.0F, 32.0F},
            "JTcli", c.text_primary,
            jtui::TextAlignment::Leading, 24.0F, /*bold=*/true);
        // 版本号 + 标语 — 走 version::String 拼接, 不再 hardcode 在 i18n
        std::string tagline_full;
        tagline_full.reserve(64);
        tagline_full.push_back('v');
        tagline_full.append(version::String);
        tagline_full.append("  ·  ");
        tagline_full.append(tr("about.tagline"));
        ctx.draw_text(
            jtui::RectF{text_x, logo_y + 32.0F,
                         content_w - logo_size - 18.0F, 22.0F},
            tagline_full, c.text_secondary,
            jtui::TextAlignment::Leading, 13.5F);

        // 2. 分隔线
        float y = logo_y + logo_size + 16.0F;
        ctx.fill_rect(
            jtui::RectF{content_x, y, content_w, 1.0F}, c.border);
        y += 14.0F;

        // 3. 简介 (1 行)
        ctx.draw_text(
            jtui::RectF{content_x, y, content_w, 22.0F},
            tr("about.desc_line1"), c.text_primary,
            jtui::TextAlignment::Leading, 13.5F);
        y += 28.0F;

        // 4. 主要特性 标题 + 5 条 bullet
        ctx.draw_text(
            jtui::RectF{content_x, y, content_w, 20.0F},
            tr("about.feature_title"), c.text_secondary,
            jtui::TextAlignment::Leading, 13.0F, /*bold=*/true);
        y += 22.0F;
        constexpr float kBulletH = 20.0F;
        const char* feature_keys[] = {
            "about.feature_1", "about.feature_2", "about.feature_3",
            "about.feature_4", "about.feature_5"};
        for (const char* k : feature_keys) {
            ctx.draw_text(
                jtui::RectF{content_x + 8.0F, y, content_w - 8.0F, kBulletH},
                tr(k), c.text_primary,
                jtui::TextAlignment::Leading, 12.5F);
            y += kBulletH;
        }
        y += 8.0F;

        // 5. 技术栈
        ctx.draw_text(
            jtui::RectF{content_x, y, content_w, 20.0F},
            tr("about.tech_title"), c.text_secondary,
            jtui::TextAlignment::Leading, 13.0F, /*bold=*/true);
        y += 22.0F;
        ctx.draw_text(
            jtui::RectF{content_x + 8.0F, y, content_w - 8.0F, kBulletH},
            tr("about.tech_desc"), c.text_primary,
            jtui::TextAlignment::Leading, 12.5F);
        y += kBulletH + 12.0F;

        // 6. 信息行: 团队 / 官网 / 作者 / 邮箱 / 协议
        constexpr float kRowH = 22.0F;
        const float label_w = 60.0F;
        info_rows_top_ = y;  // 记下来给 link_mail_rect_() 用

        struct Row { const char* label_key; std::string value; bool is_link; bool use_accent; };
        const Row rows[] = {
            {"about.team", "jtai", false, false},
            {"about.website", "https://jtai.cc", true, true},
            {"about.author", "曾能混", false, false},
            {"about.email", "jwhna1@gmail.com", true, true},
            {"about.license", tr("about.license_value"), false, false},
        };
        for (const auto& r : rows) {
            ctx.draw_text(
                jtui::RectF{content_x, y, label_w, kRowH},
                tr(r.label_key), c.text_secondary,
                jtui::TextAlignment::Leading, 13.0F);
            ctx.draw_text(
                jtui::RectF{content_x + label_w, y,
                             content_w - label_w, kRowH},
                r.value,
                r.use_accent ? accent : c.text_primary,
                jtui::TextAlignment::Leading, 13.0F);
            y += kRowH;
        }
        y += 8.0F;

        // 7. Build info + 版权 + 确定按钮
        // Build info — version 模块拼接 "Build abc1234 · 2026-05-18 · dev",
        // 后续线上更新检测拿同款字段对比。
        std::string build_info;
        build_info.reserve(64);
        build_info.append(tr("about.build_prefix"));
        build_info.push_back(' ');
        build_info.append(version::GitCommit);
        build_info.append("  ·  ");
        build_info.append(version::BuildDate);
        build_info.append("  ·  ");
        build_info.append(version::Channel);
        ctx.draw_text(
            jtui::RectF{content_x, y, content_w, 18.0F},
            build_info, c.text_muted,
            jtui::TextAlignment::Leading, 11.5F);
        y += 18.0F;

        ctx.draw_text(
            jtui::RectF{content_x, y, content_w, 20.0F},
            tr("about.copyright"), c.text_muted,
            jtui::TextAlignment::Leading, 12.0F);

        const auto btn = confirm_btn_rect_();
        ctx.fill_rounded_rect(btn, accent, 6.0F);
        ctx.draw_text(btn, tr("dialog.confirm"),
                      jtui::Color{1.0F, 1.0F, 1.0F, 1.0F},
                      jtui::TextAlignment::Center, 13.5F, /*bold=*/true);
    }

private:
    [[nodiscard]] jtui::RectF confirm_btn_rect_() const noexcept {
        constexpr float kBtnW = 90.0F;
        constexpr float kBtnH = 32.0F;
        constexpr float kPad  = 20.0F;
        return jtui::RectF{
            card_rect_.x + card_rect_.width - kPad - kBtnW,
            card_rect_.y + card_rect_.height - kPad - kBtnH,
            kBtnW, kBtnH};
    }
    // 官网行 hit-test: 信息块第 2 行 (team / website / author / email / license)。
    [[nodiscard]] jtui::RectF link_site_rect_() const noexcept {
        constexpr float kRowH = 22.0F;
        constexpr float label_w = 60.0F;
        const float pad_x = 28.0F;
        return jtui::RectF{
            card_rect_.x + pad_x + label_w,
            info_rows_top_ + kRowH,
            card_rect_.width - pad_x * 2.0F - label_w,
            kRowH};
    }

    // 邮箱行 hit-test: 信息块第 4 行。
    // 起点由 paint() 记录到 info_rows_top_,避免布局算术重复 + 一处偏移
    // 全错的脆弱性。
    [[nodiscard]] jtui::RectF link_mail_rect_() const noexcept {
        constexpr float kRowH = 22.0F;
        constexpr float label_w = 60.0F;
        const float pad_x = 28.0F;
        return jtui::RectF{
            card_rect_.x + pad_x + label_w,
            info_rows_top_ + kRowH * 3.0F,
            card_rect_.width - pad_x * 2.0F - label_w,
            kRowH};
    }

    float window_w_;
    float window_h_;
    jtui::RectF card_rect_;
    // paint 计算并写,on_click hit-test 读。paint 是 const,所以 mutable。
    mutable float info_rows_top_ {0.0F};
};

}  // namespace jtcli
