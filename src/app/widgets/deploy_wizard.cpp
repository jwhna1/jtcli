#include "app/widgets/deploy_wizard.hpp"

#include "app/deploy/error_hints.hpp"
#include "app/deploy/recipe.hpp"
#include "app/log.hpp"

#include <algorithm>

namespace jtcli {

namespace {

constexpr float kPad = 24.0F;
constexpr float kBtnH = 32.0F;
constexpr float kBtnW = 120.0F;
constexpr float kRowH = 32.0F;
constexpr float kCardWMax = 720.0F;
constexpr float kCardHMax = 600.0F;

const char* phase_label_key(DeployWizardState::Phase ph) {
    using P = DeployWizardState::Phase;
    switch (ph) {
        case P::Probing: return "deploy.phase_probing";
        case P::AlreadyInstalled: return "deploy.phase_already_installed";
        case P::NotInstalledFound: return "deploy.phase_not_installed";
        case P::FillingForm: return "deploy.phase_form";
        case P::Reviewing: return "deploy.phase_review";
        case P::Running: return "deploy.phase_running";
        case P::Done: return "deploy.phase_done";
        case P::PostInitForm:
        case P::PostInitRunning:
        case P::PostInitDone: return "deploy.phase_post_init";
        default: return "deploy.title";
    }
}

const char* status_glyph(deploy::StepStatus s) {
    using S = deploy::StepStatus;
    switch (s) {
        case S::Running: return "● ";
        case S::Succeeded: return "✓ ";
        case S::AlreadyDone: return "= ";  // 区别于 ✓:前者代表"早就装好"
        case S::Failed: return "✗ ";
        case S::Canceled: return "⊘ ";
        case S::Skipped: return "○ ";
        case S::Pending:
        default: return "  ";
    }
}

}  // namespace

DeployWizardDialog::DeployWizardDialog(float window_w, float window_h)
    : window_w_{window_w}, window_h_{window_h} {
    layout_();
    // 跟随 phase 重建 form
    const auto ph = DeployWizardState::phase();
    last_built_phase_ = ph;
    if (ph == DeployWizardState::Phase::FillingForm) {
        rebuild_form_inputs_();
    } else if (ph == DeployWizardState::Phase::PostInitForm) {
        rebuild_post_init_inputs_();
    }
}

void DeployWizardDialog::layout_() {
    const float w = std::min(kCardWMax, window_w_ - 60.0F);
    const float h = std::min(kCardHMax, window_h_ - 60.0F);
    card_rect_ = jtui::RectF{
        (window_w_ - w) * 0.5F,
        (window_h_ - h) * 0.5F,
        w, h};
}

void DeployWizardDialog::rebuild_form_inputs_() {
    form_inputs_.clear();
    bool_checkboxes_.clear();
    sudo_password_input_ = nullptr;  // children 重建时旧 raw 指针失效,先置空
    const auto* recipe = DeployWizardState::recipe();
    if (recipe == nullptr) return;

    const auto& current_inputs = DeployWizardState::inputs();
    // Uninstall 模式从 recipe.uninstall_inputs 取(可选清理项),Install 走
    // 默认的 recipe.inputs。paint FillingForm 的 label 渲染同样切换数据源。
    const auto& input_defs =
        (DeployWizardState::mode() == DeployWizardState::Mode::Uninstall)
            ? recipe->uninstall_inputs
            : recipe->inputs;
    // 起点要在「目标系统 / 执行身份」两行下方,否则 label / input 会和它们重叠。
    // content_y = card.y + kPad + 40;两行各 18px + 12px gap = 48,再加 4px 缓冲。
    float y = card_rect_.y + kPad + 40.0F + 48.0F + 4.0F;
    for (const auto& in : input_defs) {
        // Bool 字段:不创建 TextInput,登记到 bool_checkboxes_,由 paint
        // 自绘方框 + on_click hit-test toggle。避免让用户敲 "true"/"false"。
        if (in.type == deploy::DeployInputType::Bool) {
            BoolCheckbox cb;
            cb.key = in.key;
            cb.danger = in.danger;
            cb.hit_rect = jtui::RectF{
                card_rect_.x + kPad,
                y,
                card_rect_.width - 2.0F * kPad, kRowH};
            // 方框 16x16,垂直居中在行高内,水平起点跟 TextInput 一致 (kPad+160)。
            // box_size 跟 paint 里同步;hit_rect 是整行(label+方框+help),
            // 这样点击 label 文字也能 toggle 符合 checkbox 直觉。
            const float box_size = 16.0F;
            cb.box_rect = jtui::RectF{
                card_rect_.x + kPad + 160.0F,
                y + (kRowH - box_size) * 0.5F,
                box_size, box_size};
            bool_checkboxes_.push_back(std::move(cb));
            y += kRowH + 12.0F;
            continue;
        }

        auto input = std::make_unique<jtui::TextInput>(
            LocaleManager::current() == Locale::ZhCN
                ? in.placeholder_zh : in.placeholder_en);
        auto it = current_inputs.find(in.key);
        if (it != current_inputs.end()) input->set_text(it->second);
        if (in.type == deploy::DeployInputType::Password) {
            input->set_password(true);
        }
        input->set_frame(jtui::RectF{
            card_rect_.x + kPad + 160.0F,
            y,
            card_rect_.width - 2.0F * kPad - 160.0F, kRowH});
        form_inputs_.emplace_back(in.key, input.get());
        append_child(std::move(input));
        y += kRowH + 12.0F;
    }

    // sudo 密码 — 仅当远端用户不是 root 时显示,放在 recipe inputs 之后。
    // 留空 = 走 sudo -n 走 NOPASSWD;填了 = 走 sudo -S 透传。preflight 的
    // "检查 sudo"步骤无论哪条路径都会跑,选错路径会被 preflight 兜底报错。
    //
    // 不进 form_inputs_ —— 它是 recipe input 列表的 key 容器,把 sudo
    // 密码混进去会被 set_input/set_secret 当 recipe key 写到 state.inputs。
    // 单独走 sudo_password_input_ + DeployWizardState::set_sudo_password。
    if (!DeployWizardState::current_user_is_root()) {
        auto input = std::make_unique<jtui::TextInput>(
            tr("deploy.sudo_password.placeholder"));
        input->set_password(true);
        input->set_frame(jtui::RectF{
            card_rect_.x + kPad + 160.0F,
            y,
            card_rect_.width - 2.0F * kPad - 160.0F, kRowH});
        sudo_password_input_ = input.get();
        append_child(std::move(input));
        y += kRowH + 12.0F;
    }
}

void DeployWizardDialog::rebuild_post_init_inputs_() {
    post_init_form_inputs_.clear();
    const auto* recipe = DeployWizardState::recipe();
    if (recipe == nullptr || !recipe->post_install_init) return;

    const auto& current = DeployWizardState::post_init_inputs();
    // PostInit 顶部只有 title(22px @ content_y);留 16px gap 后开始排表单。
    float y = card_rect_.y + kPad + 40.0F + 22.0F + 16.0F;
    for (const auto& in : recipe->post_install_init->inputs) {
        auto input = std::make_unique<jtui::TextInput>(
            LocaleManager::current() == Locale::ZhCN
                ? in.placeholder_zh : in.placeholder_en);
        auto it = current.find(in.key);
        if (it != current.end()) input->set_text(it->second);
        if (in.type == deploy::DeployInputType::Password) {
            input->set_password(true);
        }
        input->set_frame(jtui::RectF{
            card_rect_.x + kPad + 200.0F,
            y,
            card_rect_.width - 2.0F * kPad - 200.0F, kRowH});
        post_init_form_inputs_.emplace_back(in.key, input.get());
        append_child(std::move(input));
        y += kRowH + 8.0F;
    }
}

jtui::RectF DeployWizardDialog::primary_btn_() const noexcept {
    return jtui::RectF{
        card_rect_.x + card_rect_.width - kPad - kBtnW,
        card_rect_.y + card_rect_.height - kPad - kBtnH,
        kBtnW, kBtnH};
}

jtui::RectF DeployWizardDialog::secondary_btn_() const noexcept {
    return jtui::RectF{
        card_rect_.x + card_rect_.width - kPad - kBtnW * 2.0F - 12.0F,
        card_rect_.y + card_rect_.height - kPad - kBtnH,
        kBtnW, kBtnH};
}

jtui::RectF DeployWizardDialog::tertiary_btn_() const noexcept {
    return jtui::RectF{
        card_rect_.x + card_rect_.width - kPad - kBtnW * 3.0F - 24.0F,
        card_rect_.y + card_rect_.height - kPad - kBtnH,
        kBtnW, kBtnH};
}

jtui::RectF DeployWizardDialog::quaternary_btn_() const noexcept {
    return jtui::RectF{
        card_rect_.x + card_rect_.width - kPad - kBtnW * 4.0F - 36.0F,
        card_rect_.y + card_rect_.height - kPad - kBtnH,
        kBtnW, kBtnH};
}

void DeployWizardDialog::on_click(jtui::PointF p) {
    using P = DeployWizardState::Phase;
    const auto ph = DeployWizardState::phase();
    // scrim 点击 → 关 modal(执行中除外,避免误关)
    if (!card_rect_.contains(p)) {
        if (ph == P::Running || ph == P::PostInitRunning) {
            return;
        }
        DeployWizardState::close();
        return;
    }

    // FillingForm 阶段优先检测 Bool checkbox 点击 (hit_rect = 整行)。
    // 点中 → toggle inputs[key],mark_dirty 触发重画。不再继续走下方
    // form_inputs_ 同步路径(checkbox 不在 form_inputs_ 里)。
    if (ph == P::FillingForm) {
        for (const auto& cb : bool_checkboxes_) {
            if (!cb.hit_rect.contains(p)) continue;
            const auto& cur = DeployWizardState::inputs();
            const auto it = cur.find(cb.key);
            const bool now = (it != cur.end() && it->second == "true");
            DeployWizardState::set_input(cb.key, now ? "false" : "true");
            mark_dirty(jtui::DirtyFlags::Paint);
            return;
        }
    }

    // 表单字段同步到 state — 用户随便点哪都同步一次,简化代价小。
    // 数据源按 mode 选(跟 rebuild_form_inputs_ 一致)。uninstall_inputs
    // 当前都是 Bool/Text,理论上不会有 Password,但保险起见仍走同样的
    // type 检测路径。
    for (const auto& [k, w] : form_inputs_) {
        const auto* recipe = DeployWizardState::recipe();
        if (recipe == nullptr) break;
        const auto& input_defs =
            (DeployWizardState::mode()
                 == DeployWizardState::Mode::Uninstall)
                ? recipe->uninstall_inputs
                : recipe->inputs;
        bool is_secret = false;
        for (const auto& in : input_defs) {
            if (in.key == k && in.type == deploy::DeployInputType::Password) {
                is_secret = true;
                break;
            }
        }
        if (is_secret) {
            DeployWizardState::set_secret(k, w->text());
        } else {
            DeployWizardState::set_input(k, w->text());
        }
    }
    // sudo 密码字段同步 — 跟 form_inputs_ 循环并列,不混进去免得被当 recipe key。
    if (sudo_password_input_ != nullptr) {
        DeployWizardState::set_sudo_password(sudo_password_input_->text());
    }
    for (const auto& [k, w] : post_init_form_inputs_) {
        const auto* recipe = DeployWizardState::recipe();
        if (recipe == nullptr || !recipe->post_install_init) break;
        bool is_secret = false;
        for (const auto& in : recipe->post_install_init->inputs) {
            if (in.key == k && in.type == deploy::DeployInputType::Password) {
                is_secret = true;
                break;
            }
        }
        if (is_secret) {
            DeployWizardState::set_post_init_secret(k, w->text());
        } else {
            DeployWizardState::set_post_init_input(k, w->text());
        }
    }

    const auto primary = primary_btn_();
    const auto secondary = secondary_btn_();
    const auto tertiary = tertiary_btn_();
    const auto quaternary = quaternary_btn_();

    // AlreadyInstalled 阶段:四按钮(取消/卸载-红/重新部署/仅校验)单独走分支。
    // 卸载就地切流程,不用关弹窗回 sidebar。
    if (ph == P::AlreadyInstalled) {
        if (primary.contains(p)) {
            DeployWizardState::proceed_with_verify_only();
        } else if (secondary.contains(p)) {
            DeployWizardState::proceed_with_redeploy();
        } else if (tertiary.contains(p)) {
            DeployWizardState::switch_to_uninstall();
        } else if (quaternary.contains(p)) {
            DeployWizardState::close();
        }
        return;
    }
    if (ph == P::NotInstalledFound) {
        if (primary.contains(p)) {
            DeployWizardState::close();
        }
        return;
    }

    if (ph == P::Reviewing) {
        LOG_INFO(std::string{"DW: on_click Reviewing p=("}
                 + std::to_string(p.x) + "," + std::to_string(p.y) + ")"
                 + " primary=(" + std::to_string(primary.x) + ","
                 + std::to_string(primary.y) + "," + std::to_string(primary.width)
                 + "x" + std::to_string(primary.height) + ")"
                 + " secondary=(" + std::to_string(secondary.x) + ","
                 + std::to_string(secondary.y) + ")"
                 + " primary_hit=" + (primary.contains(p) ? "yes" : "no")
                 + " secondary_hit=" + (secondary.contains(p) ? "yes" : "no"));
    }
    if (primary.contains(p)) {
        switch (ph) {
        case P::FillingForm:
            DeployWizardState::advance_to_review();
            break;
        case P::Reviewing:
            DeployWizardState::start_execute();
            break;
        case P::Running:
            // 主按钮 = 取消;Uninstall 模式下没画按钮,点击区域是提示文字 → 忽略。
            if (DeployWizardState::mode()
                    != DeployWizardState::Mode::Uninstall) {
                DeployWizardState::cancel_execute();
            }
            break;
        case P::Done:
            if (DeployWizardState::mode() == DeployWizardState::Mode::Install
                && DeployWizardState::recipe() != nullptr
                && DeployWizardState::recipe()->post_install_init
                && DeployWizardState::overall_success()) {
                DeployWizardState::advance_to_post_init();
            } else {
                DeployWizardState::close();
            }
            break;
        case P::PostInitDone:
            DeployWizardState::close();
            break;
        case P::PostInitForm:
            DeployWizardState::start_post_init();
            break;
        case P::PostInitRunning:
            DeployWizardState::cancel_execute();
            break;
        default:
            DeployWizardState::close();
            break;
        }
        return;
    }
    if (secondary.contains(p)) {
        switch (ph) {
        case P::FillingForm:
        case P::Reviewing:
        case P::Done:
        case P::PostInitForm:
        case P::PostInitDone:
            DeployWizardState::close();
            break;
        default:
            break;
        }
    }
}

bool DeployWizardDialog::on_event(jtui::Event& ev) {
    jtui::EventBase& base = jtui::event_base(ev);
    if (auto* key = std::get_if<jtui::KeyEvent>(&ev)) {
        if (key->kind == jtui::EventKind::KeyDown
            && (base.phase == jtui::EventPhase::Capture
                || base.phase == jtui::EventPhase::Target
                || base.phase == jtui::EventPhase::Bubble)) {
            // Esc 关 modal(Running 除外)
            if (key->key_code == 0x1B) {
                const auto ph = DeployWizardState::phase();
                if (ph != DeployWizardState::Phase::Running
                    && ph != DeployWizardState::Phase::PostInitRunning) {
                    DeployWizardState::close();
                    base.handled = true;
                    return true;
                }
            }
        }
    }
    return jtui::Widget::on_event(ev);
}

void DeployWizardDialog::paint(jtui::PaintContext& ctx) const {
    using P = DeployWizardState::Phase;
    const auto& c = jtui::theme::colors();
    const auto ph = DeployWizardState::phase();
    const auto* recipe = DeployWizardState::recipe();

    // Scrim
    ctx.fill_rect(jtui::RectF{0.0F, 0.0F, window_w_, window_h_},
                   c.bg_overlay);

    // Card
    ctx.fill_rounded_rect(card_rect_, c.bg_raised, 12.0F);
    ctx.stroke_rounded_rect(card_rect_, c.border, 12.0F, 1.0F);

    // Title
    const std::string title = recipe
        ? (LocaleManager::current() == Locale::ZhCN
            ? recipe->name_zh : recipe->name_en)
        : tr("deploy.title");
    ctx.draw_text(
        jtui::RectF{card_rect_.x + kPad, card_rect_.y + kPad,
                     card_rect_.width - 2.0F * kPad, 26.0F},
        title, c.text_primary,
        jtui::TextAlignment::Leading, 19.0F, /*bold=*/true);

    // Phase 标签(右上角)
    ctx.draw_text(
        jtui::RectF{card_rect_.x + kPad, card_rect_.y + kPad,
                     card_rect_.width - 2.0F * kPad, 26.0F},
        tr(phase_label_key(ph)),
        c.text_secondary,
        jtui::TextAlignment::Trailing, 13.0F);

    // Divider
    ctx.fill_rect(jtui::RectF{
        card_rect_.x + kPad, card_rect_.y + kPad + 30.0F,
        card_rect_.width - 2.0F * kPad, 1.0F}, c.border);

    const float content_y = card_rect_.y + kPad + 40.0F;
    const float content_h = card_rect_.height - kPad * 2.0F - 40.0F - kBtnH - 16.0F;
    const float content_w = card_rect_.width - 2.0F * kPad;

    // ---- 内容区分阶段渲染 ----
    if (ph == P::Probing) {
        ctx.draw_text(
            jtui::RectF{card_rect_.x + kPad, content_y + 24.0F,
                         content_w, 22.0F},
            tr("deploy.probing_text"), c.text_primary,
            jtui::TextAlignment::Center, 15.0F);
    } else if (ph == P::AlreadyInstalled) {
        // 标题:已检测到目标已安装
        const std::string rec_name = recipe
            ? (LocaleManager::current() == Locale::ZhCN
                ? recipe->name_zh : recipe->name_en)
            : std::string{};
        std::string headline = tr("deploy.already_installed_headline");
        const std::size_t pos = headline.find("{name}");
        if (pos != std::string::npos) headline.replace(pos, 6, rec_name);
        ctx.draw_text(
            jtui::RectF{card_rect_.x + kPad, content_y + 8.0F,
                         content_w, 24.0F},
            headline,
            jtui::theme::color_for(jtui::theme::Tone::Success),
            jtui::TextAlignment::Leading, 15.0F, /*bold=*/true);

        // 系统/身份回显,信息冗余但用户审决策时能看到目标主机一致。
        const std::string distro_line =
            std::string{tr("deploy.distro_label")} + ": "
            + DeployWizardState::distro_pretty()
            + " (" + DeployWizardState::distro_id() + ")";
        ctx.draw_text(
            jtui::RectF{card_rect_.x + kPad, content_y + 40.0F,
                         content_w, 18.0F},
            distro_line, c.text_secondary,
            jtui::TextAlignment::Leading, 13.0F);

        // 三个选项的说明,逐行画,引导用户做决定。
        const char* lines[] = {
            "deploy.already_installed_hint_redeploy",
            "deploy.already_installed_hint_verify",
            "deploy.already_installed_hint_cancel",
        };
        float ly = content_y + 72.0F;
        for (const char* k : lines) {
            ctx.draw_text(
                jtui::RectF{card_rect_.x + kPad, ly, content_w, 18.0F},
                tr(k), c.text_primary,
                jtui::TextAlignment::Leading, 13.0F);
            ly += 22.0F;
        }
    } else if (ph == P::NotInstalledFound) {
        const std::string rec_name = recipe
            ? (LocaleManager::current() == Locale::ZhCN
                ? recipe->name_zh : recipe->name_en)
            : std::string{};
        std::string headline = tr("deploy.not_installed_headline");
        const std::size_t pos = headline.find("{name}");
        if (pos != std::string::npos) headline.replace(pos, 6, rec_name);
        ctx.draw_text(
            jtui::RectF{card_rect_.x + kPad, content_y + 8.0F,
                         content_w, 24.0F},
            headline,
            jtui::theme::color_for(jtui::theme::Tone::Warning),
            jtui::TextAlignment::Leading, 15.0F, /*bold=*/true);
        ctx.draw_text(
            jtui::RectF{card_rect_.x + kPad, content_y + 40.0F,
                         content_w, 18.0F},
            tr("deploy.not_installed_hint"),
            c.text_secondary,
            jtui::TextAlignment::Leading, 13.0F);
    } else if (ph == P::FillingForm) {
        // 顶部一行:目标系统 + 身份
        const std::string distro_line =
            std::string{tr("deploy.distro_label")} + ": "
            + DeployWizardState::distro_pretty()
            + " (" + DeployWizardState::distro_id() + ")";
        ctx.draw_text(
            jtui::RectF{card_rect_.x + kPad, content_y, content_w, 18.0F},
            distro_line, c.text_secondary,
            jtui::TextAlignment::Leading, 13.0F);
        const std::string user_line =
            std::string{tr("deploy.user_label")} + ": "
            + (DeployWizardState::current_user_is_root()
                ? tr("deploy.user_root")
                : tr("deploy.user_sudo"));
        ctx.draw_text(
            jtui::RectF{card_rect_.x + kPad, content_y + 18.0F,
                         content_w, 18.0F},
            user_line, c.text_secondary,
            jtui::TextAlignment::Leading, 13.0F);

        // 渲染表单 label(TextInput child 已经放好;label 文本由我们画在
        // input 左侧,跟 input frame 对齐) — 起点必须和 rebuild_form_inputs_ 一致。
        // 数据源按 mode 切换,跟 rebuild_form_inputs_ 同步。danger=true 的字段
        // label 用 Danger 色 + 前缀警告字。Bool 字段还要额外画 checkbox 方框。
        if (recipe != nullptr) {
            const auto& input_defs =
                (DeployWizardState::mode()
                     == DeployWizardState::Mode::Uninstall)
                    ? recipe->uninstall_inputs
                    : recipe->inputs;
            const auto& cur_inputs = DeployWizardState::inputs();
            float y = card_rect_.y + kPad + 40.0F + 48.0F + 4.0F;
            for (const auto& in : input_defs) {
                const std::string& lbl =
                    LocaleManager::current() == Locale::ZhCN
                        ? in.label_zh : in.label_en;
                const std::string final_lbl = in.danger
                    ? (tr("deploy.danger_prefix") + lbl)
                    : lbl;
                const jtui::Color col = in.danger
                    ? jtui::theme::color_for(jtui::theme::Tone::Danger)
                    : c.text_secondary;
                ctx.draw_text(
                    jtui::RectF{card_rect_.x + kPad, y + 6.0F,
                                 150.0F, kRowH - 4.0F},
                    final_lbl, col,
                    jtui::TextAlignment::Leading, 13.0F,
                    /*bold=*/in.danger);

                // Bool 字段:右侧画 16x16 checkbox。状态读 inputs[key]=="true"。
                // 颜色选择踩过坑:c.border 在 dark 主题是 #262626(几乎黑),
                // light 是 #E5E5E5(很浅),两边对比度都低,checkbox 边在背景里
                // 几乎看不见。改用 text_secondary(dark=#A3A3A3 / light=#525252),
                // 都是中等灰,在 surface 和 white 上对比度都够。描边粗细 2px
                // 增强可见性。已勾状态保留 Accent/Danger 实心 + 白色 ✓。
                if (in.type == deploy::DeployInputType::Bool) {
                    const float box_size = 16.0F;
                    const jtui::RectF box{
                        card_rect_.x + kPad + 160.0F,
                        y + (kRowH - box_size) * 0.5F,
                        box_size, box_size};
                    auto it = cur_inputs.find(in.key);
                    const bool checked = (it != cur_inputs.end()
                        && it->second == "true");
                    const jtui::Color fill_color = in.danger
                        ? jtui::theme::color_for(jtui::theme::Tone::Danger)
                        : jtui::theme::color_for(jtui::theme::Tone::Accent);
                    if (checked) {
                        // 实心填充 + 白色 √(粗体增强可见度)
                        ctx.fill_rect(box, fill_color);
                        ctx.draw_text(
                            box, "✓",
                            jtui::Color{1.0F, 1.0F, 1.0F, 1.0F},
                            jtui::TextAlignment::Center, 13.0F,
                            /*bold=*/true);
                    } else {
                        // 2px 描边 — 用 text_secondary(高对比度)而非 border。
                        // 4 段细矩形模拟描边(项目内通行,参考 session_tab.hpp)。
                        const jtui::Color border_color = in.danger
                            ? fill_color : c.text_secondary;
                        const float bw = 2.0F;
                        // 上 / 下 / 左 / 右
                        ctx.fill_rect(jtui::RectF{box.x, box.y,
                            box.width, bw}, border_color);
                        ctx.fill_rect(jtui::RectF{box.x,
                            box.y + box.height - bw,
                            box.width, bw}, border_color);
                        ctx.fill_rect(jtui::RectF{box.x, box.y,
                            bw, box.height}, border_color);
                        ctx.fill_rect(jtui::RectF{
                            box.x + box.width - bw, box.y,
                            bw, box.height}, border_color);
                    }
                    // help 文本右侧灰字提示(可选)
                    const std::string& help =
                        LocaleManager::current() == Locale::ZhCN
                            ? in.help_zh : in.help_en;
                    if (!help.empty()) {
                        ctx.draw_text(
                            jtui::RectF{
                                card_rect_.x + kPad + 160.0F + 28.0F,
                                y + 6.0F,
                                card_rect_.width - 2.0F * kPad - 188.0F,
                                kRowH - 4.0F},
                            help, c.text_secondary,
                            jtui::TextAlignment::Leading, 11.5F);
                    }
                }
                y += kRowH + 12.0F;
            }

            // sudo 密码 label —— TextInput child 由 rebuild_form_inputs_
            // 创建并定位,这里只画对应行的左侧 label,跟其它 recipe input
            // 同一栏 x 起点。仅非 root 时显示。
            if (!DeployWizardState::current_user_is_root()) {
                ctx.draw_text(
                    jtui::RectF{card_rect_.x + kPad, y + 6.0F,
                                 150.0F, kRowH - 4.0F},
                    tr("deploy.sudo_password.label"), c.text_secondary,
                    jtui::TextAlignment::Leading, 13.0F);
                y += kRowH + 12.0F;
            }
        }
    } else if (ph == P::Reviewing) {
        ctx.draw_text(
            jtui::RectF{card_rect_.x + kPad, content_y, content_w, 18.0F},
            tr("deploy.confirm_check"),
            jtui::theme::color_for(jtui::theme::Tone::Warning),
            jtui::TextAlignment::Leading, 12.5F);

        // 命令列表 — 简单的多行文本。step_reports() 是值拷贝 snapshot,
        // 显式存到 local 比直接做 range-for over prvalue 更稳。
        std::string cmds;
        const auto review_reports = DeployWizardState::step_reports();
        for (const auto& r : review_reports) {
            // Skipped / AlreadyDone 在 Review 阶段都不展示命令体:前者跨 distro
            // 或 when 未命中根本不会跑,后者已经装好本次也不跑。Review 只列
            // "本次会真正发到远端的命令"。AlreadyDone 在 Running 阶段会作为
            // "= xxx (已完成)" 行单独显示,用户看得到跳过了哪些。
            if (r.status == deploy::StepStatus::Skipped
                || r.status == deploy::StepStatus::AlreadyDone) continue;
            const std::string& nm =
                LocaleManager::current() == Locale::ZhCN
                    ? r.name_zh : r.name_en;
            cmds += "▸ ";
            cmds += nm;
            cmds += "\n";
            if (r.stdin_secret) {
                cmds += "    ";
                cmds += tr("deploy.sensitive_input");
                cmds += "\n";
            } else if (!r.expanded_command.empty()) {
                cmds += "    ";
                cmds += r.expanded_command;
                cmds += "\n";
            }
        }
        // 多行 draw_text 没;我们一行一行画
        float y = content_y + 24.0F;
        std::size_t i = 0;
        while (i < cmds.size() && y < content_y + content_h - 20.0F) {
            std::size_t e = cmds.find('\n', i);
            if (e == std::string::npos) e = cmds.size();
            ctx.draw_text(
                jtui::RectF{card_rect_.x + kPad, y, content_w, 16.0F},
                cmds.substr(i, e - i), c.text_primary,
                jtui::TextAlignment::Leading, 12.0F,
                /*bold=*/false, /*font_family=*/"Cascadia Mono");
            y += 16.0F;
            if (e == cmds.size()) break;
            i = e + 1;
        }
    } else if (ph == P::Running || ph == P::Done
                || ph == P::PostInitRunning || ph == P::PostInitDone) {
        // step_reports() 现在返回值(snapshot),用 const auto 接住,避免三元
        // 运算 + const auto& 在标准角落对 prvalue lifetime 延长的边缘情况。
        const auto reports =
            (ph == P::PostInitRunning || ph == P::PostInitDone)
                ? DeployWizardState::post_init_step_reports()
                : DeployWizardState::step_reports();
        // 顶部 summary
        // 失败时:扫所有 step 找第一个 Failed 的,拿它 stdout+stderr 跑
        // 特征匹配拿一条诊断 hint(常见错误特征 → 中文提示 + 建议命令)。
        // 命中:summary 下方画一段 hint 文本(给 70px 高让它软换行 2-3 行),
        // 然后把 step list 起点往下推。没命中:list 直接接 summary。
        std::string err_hint;
        if (ph == P::Done) {
            const bool ok = DeployWizardState::overall_success();
            ctx.draw_text(
                jtui::RectF{card_rect_.x + kPad, content_y, content_w, 22.0F},
                ok ? tr("deploy.success") : tr("deploy.failed"),
                ok ? jtui::theme::color_for(jtui::theme::Tone::Success)
                    : jtui::theme::color_for(jtui::theme::Tone::Danger),
                jtui::TextAlignment::Leading, 15.0F, /*bold=*/true);
            if (!ok) {
                for (const auto& r : reports) {
                    if (r.status != deploy::StepStatus::Failed) continue;
                    const char* hint_key = deploy::infer_error_hint_key(
                        r.stderr_buf, r.stdout_buf);
                    if (hint_key != nullptr && hint_key[0] != '\0') {
                        err_hint = tr(hint_key);
                        break;
                    }
                }
            }
        }
        const float hint_h = err_hint.empty() ? 0.0F : 74.0F;
        if (ph == P::Done && !err_hint.empty()) {
            // 「诊断提示」标题
            ctx.draw_text(
                jtui::RectF{card_rect_.x + kPad, content_y + 24.0F,
                             content_w, 16.0F},
                tr("deploy.error_hint_title"),
                jtui::theme::color_for(jtui::theme::Tone::Warning),
                jtui::TextAlignment::Leading, 12.5F, /*bold=*/true);
            // hint 正文 — 高度给足让 draw_text 自动软换行 2-3 行
            ctx.draw_text(
                jtui::RectF{card_rect_.x + kPad, content_y + 42.0F,
                             content_w, 56.0F},
                err_hint, c.text_secondary,
                jtui::TextAlignment::Leading, 12.0F);
        }
        const float list_y_start = content_y
            + (ph == P::Done ? 30.0F + hint_h : 6.0F);
        float y = list_y_start;
        const float max_y = content_y + content_h - 8.0F;
        for (const auto& r : reports) {
            if (y > max_y) break;
            const std::string& nm =
                LocaleManager::current() == Locale::ZhCN
                    ? r.name_zh : r.name_en;
            // AlreadyDone 的 exit_code 默认 -1 不显示;给它附 "(已完成)"
            // 后缀替代;Skipped 同理附 "(跳过)"。其它 status 走 exit 后缀。
            std::string suffix;
            if (r.status == deploy::StepStatus::AlreadyDone) {
                suffix = " (" + tr("deploy.step_already_done") + ")";
            } else if (r.status == deploy::StepStatus::Skipped) {
                suffix = " (" + tr("deploy.step_skipped") + ")";
            } else if (r.exit_code >= 0) {
                suffix = " (exit=" + std::to_string(r.exit_code) + ")";
            }
            const std::string line =
                std::string{status_glyph(r.status)} + nm + suffix;
            jtui::Color col = c.text_primary;
            if (r.status == deploy::StepStatus::Failed) {
                col = jtui::theme::color_for(jtui::theme::Tone::Danger);
            } else if (r.status == deploy::StepStatus::Succeeded) {
                col = jtui::theme::color_for(jtui::theme::Tone::Success);
            } else if (r.status == deploy::StepStatus::AlreadyDone) {
                // 跟 Succeeded 同色系,语义同为"完成";用 secondary 提示是
                // "本次未执行,先前已就绪"。
                col = c.text_secondary;
            } else if (r.status == deploy::StepStatus::Skipped) {
                col = c.text_disabled;
            }
            ctx.draw_text(
                jtui::RectF{card_rect_.x + kPad, y, content_w, 18.0F},
                line, col,
                jtui::TextAlignment::Leading, 13.0F);
            y += 20.0F;
            // 当前 running / 最近失败的步骤展开输出
            if ((r.status == deploy::StepStatus::Running
                 || r.status == deploy::StepStatus::Failed)
                && (!r.stdout_buf.empty() || !r.stderr_buf.empty())) {
                const std::string& buf = r.stderr_buf.empty()
                    ? r.stdout_buf : r.stderr_buf;
                // 最后 600 字节
                std::string tail = buf;
                if (tail.size() > 600) tail = tail.substr(tail.size() - 600);
                std::size_t i = 0;
                while (i < tail.size() && y < max_y) {
                    std::size_t e = tail.find('\n', i);
                    if (e == std::string::npos) e = tail.size();
                    ctx.draw_text(
                        jtui::RectF{card_rect_.x + kPad + 16.0F, y,
                                     content_w - 16.0F, 14.0F},
                        tail.substr(i, e - i),
                        c.text_secondary,
                        jtui::TextAlignment::Leading, 11.5F,
                        /*bold=*/false, /*font_family=*/"Cascadia Mono");
                    y += 14.0F;
                    if (e == tail.size()) break;
                    i = e + 1;
                }
            }
        }
    } else if (ph == P::PostInitForm && recipe && recipe->post_install_init) {
        const std::string& title =
            LocaleManager::current() == Locale::ZhCN
                ? recipe->post_install_init->title_zh
                : recipe->post_install_init->title_en;
        ctx.draw_text(
            jtui::RectF{card_rect_.x + kPad, content_y, content_w, 22.0F},
            title, c.text_primary,
            jtui::TextAlignment::Leading, 15.0F, /*bold=*/true);

        float y = card_rect_.y + kPad + 40.0F + 22.0F + 16.0F;
        for (const auto& in : recipe->post_install_init->inputs) {
            const std::string& lbl =
                LocaleManager::current() == Locale::ZhCN
                    ? in.label_zh : in.label_en;
            ctx.draw_text(
                jtui::RectF{card_rect_.x + kPad, y + 6.0F,
                             190.0F, kRowH - 4.0F},
                lbl, c.text_secondary,
                jtui::TextAlignment::Leading, 13.0F);
            y += kRowH + 8.0F;
        }
    }

    // ---- preflight 错误展示 ----
    if (!DeployWizardState::probe_error().empty()) {
        ctx.draw_text(
            jtui::RectF{card_rect_.x + kPad, content_y + 60.0F, content_w, 22.0F},
            std::string{tr("deploy.probe_failed")} + ": "
                + DeployWizardState::probe_error(),
            jtui::theme::color_for(jtui::theme::Tone::Danger),
            jtui::TextAlignment::Leading, 13.0F);
    }
    if (!DeployWizardState::preflight_error().empty()) {
        ctx.draw_text(
            jtui::RectF{card_rect_.x + kPad, content_y + 80.0F, content_w, 22.0F},
            std::string{tr("deploy.preflight_failed")} + ": "
                + DeployWizardState::preflight_error(),
            jtui::theme::color_for(jtui::theme::Tone::Danger),
            jtui::TextAlignment::Leading, 13.0F);
    }

    // ---- 按钮 ----
    // kind: 0=normal outlined, 1=primary filled accent, 2=danger outlined(红文/红框)
    auto draw_btn = [&](const jtui::RectF& r, std::string_view label,
                         int kind) {
        jtui::Color bg = c.field_bg;
        jtui::Color fg = c.text_primary;
        jtui::Color border = c.border;
        if (kind == 1) {
            bg = jtui::theme::color_for(jtui::theme::Tone::Accent);
            fg = jtui::Color{1.0F, 1.0F, 1.0F, 1.0F};
        } else if (kind == 2) {
            const auto danger = jtui::theme::color_for(jtui::theme::Tone::Danger);
            fg = danger;
            border = danger;
        }
        ctx.fill_rounded_rect(r, bg, 6.0F);
        if (kind != 1) ctx.stroke_rounded_rect(r, border, 6.0F, 1.0F);
        ctx.draw_text(r, std::string{label}, fg,
                       jtui::TextAlignment::Center, 14.0F, /*bold=*/true);
    };

    // 决定主 / 次按钮文案
    std::string primary_label;
    std::string secondary_label;
    std::string tertiary_label;
    std::string quaternary_label;
    bool show_primary = true;
    bool show_secondary = true;
    bool show_tertiary = false;
    bool show_quaternary = false;
    bool tertiary_danger = false;  // tertiary 是否走 Danger 配色(卸载按钮)
    const auto wiz_mode = DeployWizardState::mode();
    switch (ph) {
        case P::Probing:
            primary_label = tr("deploy.cancel");
            show_secondary = false;
            break;
        case P::AlreadyInstalled:
            // 四按钮:[取消] [卸载-红] [重新部署] [仅校验(primary)]
            primary_label = tr("deploy.verify_only");
            secondary_label = tr("deploy.redeploy");
            tertiary_label = tr("deploy.btn_uninstall");
            quaternary_label = tr("deploy.cancel");
            show_tertiary = true;
            show_quaternary = true;
            tertiary_danger = true;
            break;
        case P::NotInstalledFound:
            primary_label = tr("deploy.close");
            show_secondary = false;
            break;
        case P::FillingForm:
            primary_label = tr("deploy.next");
            secondary_label = tr("deploy.cancel");
            break;
        case P::Reviewing:
            // 卸载流程主按钮文案要变成「开始卸载」,沿用「开始部署」会误导。
            primary_label = (wiz_mode == DeployWizardState::Mode::Uninstall)
                ? tr("deploy.confirm_uninstall_run")
                : tr("deploy.confirm_run");
            secondary_label = tr("deploy.cancel");
            break;
        case P::Running:
            // 卸载步骤串行依赖(stop → purge → rm units),中途取消会留半洁状态。
            // Install / VerifyOnly 仍允许取消(纯查询/可重试)。
            if (wiz_mode == DeployWizardState::Mode::Uninstall) {
                show_primary = false;
            } else {
                primary_label = tr("deploy.cancel");
            }
            show_secondary = false;
            break;
        case P::Done:
            // post_install_init 入口仅 Install 模式 + 成功 才出现;
            // 卸载/仅校验完成后只显示「关闭」。
            if (wiz_mode == DeployWizardState::Mode::Install
                && recipe && recipe->post_install_init
                && DeployWizardState::overall_success()) {
                primary_label = tr("deploy.run_post_init");
                secondary_label = tr("deploy.close");
            } else {
                primary_label = tr("deploy.close");
                show_secondary = false;
            }
            break;
        case P::PostInitForm:
            primary_label = tr("deploy.run_init");
            secondary_label = tr("deploy.skip_init");
            break;
        case P::PostInitRunning:
            primary_label = tr("deploy.cancel");
            show_secondary = false;
            break;
        case P::PostInitDone:
            primary_label = tr("deploy.close");
            show_secondary = false;
            break;
        default:
            primary_label = tr("deploy.close");
            show_secondary = false;
            break;
    }

    if (show_quaternary) {
        draw_btn(quaternary_btn_(), quaternary_label, /*kind=*/0);
    }
    if (show_tertiary) {
        draw_btn(tertiary_btn_(), tertiary_label,
                  tertiary_danger ? 2 : 0);
    }
    if (show_secondary) {
        draw_btn(secondary_btn_(), secondary_label, /*kind=*/0);
    }
    if (show_primary) {
        draw_btn(primary_btn_(), primary_label, /*kind=*/1);
    } else if (ph == P::Running
                && wiz_mode == DeployWizardState::Mode::Uninstall) {
        // 卸载中不画按钮,但底部空荡,改画一行说明文字让用户知道在等什么。
        ctx.draw_text(
            primary_btn_(),
            tr("deploy.uninstall_in_progress"),
            c.text_secondary,
            jtui::TextAlignment::Center, 13.0F);
    }
}

}  // namespace jtcli
