#pragma once

// 「全部部署项」全屏 modal:列出所有 deploy::all_recipes(),每张一行
// 卡片(name + desc + 部署按钮),点部署按钮关 catalog 同时 open
// DeployWizardState 走部署向导。modal 比 sidebar 宽,7 张卡片不需要滚动。
//
// 没 active session 时按钮文案变 "请先连接主机" 且不挂 click — 跟 sidebar
// 那一份保持一致。
//
// Author: 曾能混 <jwhna1@gmail.com>

#include <algorithm>
#include <memory>
#include <string>

#include "app/confirm_dialog_state.hpp"
#include "app/deploy/recipe.hpp"
#include "app/deploy_catalog_state.hpp"
#include "app/deploy_state.hpp"
#include "app/i18n.hpp"
#include "app/session.hpp"
#include "jtui/jtui.hpp"

namespace jtcli {

class DeployCatalogDialog : public jtui::Widget {
public:
    DeployCatalogDialog(float window_w, float window_h,
                          std::shared_ptr<Session> session)
        : window_w_{window_w}, window_h_{window_h},
          session_{std::move(session)} {
        layout_();
        build_children_();
    }

    [[nodiscard]] std::string_view type_name() const noexcept override {
        return "DeployCatalogDialog";
    }

    void on_click(jtui::PointF p) override {
        if (!card_rect_.contains(p)) {
            DeployCatalogState::close();
            return;
        }
        if (close_btn_().contains(p)) {
            DeployCatalogState::close();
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
                    DeployCatalogState::close();
                    base.handled = true;
                    return true;
                }
            }
        }
        return jtui::Widget::on_event(ev);
    }

    void paint(jtui::PaintContext& ctx) const override {
        const auto& c = jtui::theme::colors();
        ctx.fill_rect(jtui::RectF{0.0F, 0.0F, window_w_, window_h_},
                       c.bg_overlay);
        ctx.fill_rounded_rect(card_rect_, c.bg_raised, 12.0F);
        ctx.stroke_rounded_rect(card_rect_, c.border, 12.0F, 1.0F);

        // Title
        ctx.draw_text(
            jtui::RectF{card_rect_.x + 24.0F, card_rect_.y + 20.0F,
                         card_rect_.width - 48.0F, 26.0F},
            tr("deploy.catalog_title"), c.text_primary,
            jtui::TextAlignment::Leading, 18.0F, /*bold=*/true);

        ctx.fill_rect(jtui::RectF{
            card_rect_.x + 24.0F, card_rect_.y + 56.0F,
            card_rect_.width - 48.0F, 1.0F}, c.border);

        // Close 按钮(画在右下,真正的 hit-test 在 close_btn_)
        const auto cb = close_btn_();
        ctx.fill_rounded_rect(cb,
            jtui::theme::color_for(jtui::theme::Tone::Accent), 6.0F);
        ctx.draw_text(cb, tr("deploy.catalog_close"),
            jtui::Color{1.0F, 1.0F, 1.0F, 1.0F},
            jtui::TextAlignment::Center, 14.0F, /*bold=*/true);
    }

private:
    void layout_() {
        const float w = std::min(540.0F, window_w_ - 80.0F);
        const float n = static_cast<float>(deploy::all_recipes().size());
        const float h = std::min(720.0F,
            std::max(400.0F, 80.0F + n * (kCardH_ + kCardGap_) + 80.0F));
        card_rect_ = jtui::RectF{
            (window_w_ - w) * 0.5F,
            (window_h_ - h) * 0.5F,
            w, h};
    }

    void build_children_() {
        const auto& recipes = deploy::all_recipes();
        const bool has_session = (session_ != nullptr);
        float y = card_rect_.y + 72.0F;
        const float card_w = card_rect_.width - 48.0F;
        for (const auto& rec : recipes) {
            auto card = std::make_unique<jtui::Panel>();
            card->set_role(jtui::PanelRole::Surface);
            card->set_frame(jtui::RectF{
                card_rect_.x + 24.0F, y, card_w, kCardH_});
            append_child(std::move(card));

            const std::string& name =
                LocaleManager::current() == Locale::ZhCN
                    ? rec.name_zh : rec.name_en;
            auto t1 = std::make_unique<jtui::Text>();
            t1->set_preset(jtui::TextStylePreset::Body);
            t1->set_role(jtui::TextRole::Primary);
            t1->set_content(name);
            t1->set_frame(jtui::RectF{
                card_rect_.x + 38.0F, y + 8.0F, card_w - 120.0F, 22.0F});
            append_child(std::move(t1));

            const std::string& desc =
                LocaleManager::current() == Locale::ZhCN
                    ? rec.description_zh : rec.description_en;
            auto t2 = std::make_unique<jtui::Text>();
            t2->set_preset(jtui::TextStylePreset::Caption);
            t2->set_role(jtui::TextRole::Secondary);
            t2->set_content(desc);
            // 宽度跟 name 一致 (card_w - 120),给最大 btn_w 110 + padding 留位。
            // 超长 desc 由 DirectWrite ellipsis trimming 自动末尾省略,
            // 不再撑出 frame 撞按钮。
            t2->set_frame(jtui::RectF{
                card_rect_.x + 38.0F, y + 32.0F, card_w - 120.0F, 18.0F});
            append_child(std::move(t2));

            // 跟 sidebar 同款 detect 状态展示;catalog 是 modal,detect 缓存
             // 早就被 sidebar 触发过了,这里只读不再 spawn worker。
            using DS = Session::DetectStatus;
            DS det_status = has_session
                ? session_->deploy_detect_status(rec.id)
                : DS::Unknown;

            std::string btn_label;
            float btn_w = 80.0F;
            jtui::ButtonVariant btn_variant = jtui::ButtonVariant::Filled;
            jtui::theme::Tone btn_tone = jtui::theme::Tone::Accent;
            if (!has_session) {
                btn_label = tr("deploy.btn_no_session");
                btn_w = 110.0F;
                btn_variant = jtui::ButtonVariant::Text;
            } else if (det_status == DS::Unknown) {
                btn_label = tr("deploy.btn_detecting");
                btn_variant = jtui::ButtonVariant::Text;
            } else if (det_status == DS::Installed) {
                btn_label = tr("deploy.btn_uninstall");
                btn_tone = jtui::theme::Tone::Danger;
            } else {
                btn_label = tr("deploy.btn_install");
            }

            auto btn = std::make_unique<jtui::Button>(btn_label);
            btn->set_variant(btn_variant);
            btn->set_size(jtui::ButtonSize::Small);
            btn->set_tone(btn_tone);
            btn->set_frame(jtui::RectF{
                card_rect_.x + 24.0F + card_w - btn_w - 12.0F,
                y + 14.0F, btn_w, 28.0F});
            if (has_session && det_status == DS::NotInstalled) {
                std::string id = rec.id;
                std::shared_ptr<Session> sess = session_;
                btn->on_clicked().connect([id, sess]() {
                    DeployCatalogState::close();
                    DeployWizardState::open(id, sess);
                });
            } else if (has_session && det_status == DS::Installed) {
                std::string id = rec.id;
                std::shared_ptr<Session> sess = session_;
                std::string rec_name =
                    LocaleManager::current() == Locale::ZhCN
                        ? rec.name_zh : rec.name_en;
                std::string warn = LocaleManager::current() == Locale::ZhCN
                    ? rec.uninstall_warn_zh : rec.uninstall_warn_en;
                btn->on_clicked().connect([id, sess, rec_name, warn]() {
                    std::string title = tr("deploy.confirm_uninstall_title");
                    const std::size_t p = title.find("{name}");
                    if (p != std::string::npos) title.replace(p, 6, rec_name);
                    DeployCatalogState::close();
                    ConfirmDialogState::open(
                        std::move(title),
                        warn.empty() ? std::string{tr("deploy.confirm_uninstall_default")}
                                      : warn,
                        tr("deploy.confirm_uninstall_yes"),
                        tr("deploy.cancel"),
                        /*dangerous=*/true,
                        [id, sess]() {
                            DeployWizardState::open_uninstall(id, sess);
                        });
                });
            }
            append_child(std::move(btn));

            y += kCardH_ + kCardGap_;
        }
    }

    [[nodiscard]] jtui::RectF close_btn_() const noexcept {
        constexpr float kBtnW = 96.0F;
        constexpr float kBtnH = 32.0F;
        return jtui::RectF{
            card_rect_.x + card_rect_.width - 24.0F - kBtnW,
            card_rect_.y + card_rect_.height - 24.0F - kBtnH,
            kBtnW, kBtnH};
    }

    static constexpr float kCardH_ = 56.0F;
    static constexpr float kCardGap_ = 6.0F;

    float window_w_;
    float window_h_;
    std::shared_ptr<Session> session_;
    jtui::RectF card_rect_;
};

}  // namespace jtcli
