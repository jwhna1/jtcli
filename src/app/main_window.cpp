#include "app/main_window.hpp"

#include <algorithm>
#include <cstdio>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "app/clipboard.hpp"
#include "app/confirm_dialog_state.hpp"
#include "app/name_conflict_dialog_state.hpp"
#include "app/connection_store.hpp"
#include "app/deploy/orchestrator.hpp"
#include "app/deploy/os_probe.hpp"
#include "app/deploy/recipe.hpp"
#include "app/deploy_catalog_state.hpp"
#include "app/deploy_state.hpp"
#include "app/dialogs/new_connection_dialog.hpp"
#include "app/widgets/proxy_edit_dialog.hpp"
#include "app/icon_resource.hpp"
#include "app/i18n.hpp"
#include "app/opened_sessions.hpp"
#include "app/remote_monitor.hpp"
#include "app/session.hpp"
#include "app/ssh/session.hpp"
#include "app/context_menu_state.hpp"
#include "app/about_dialog_state.hpp"
#include "app/settings_dialog_state.hpp"
#include "app/editor_state.hpp"
#include "app/host_key_dialog_state.hpp"
#include "app/permission_dialog_state.hpp"
#include "app/prompt_dialog_state.hpp"
#include "app/transfer_state.hpp"
#include "app/terminal_find_state.hpp"
#include "app/system_monitor.hpp"
#include "app/widgets/confirm_dialog.hpp"
#include "app/widgets/name_conflict_dialog.hpp"
#include "app/widgets/host_key_dialog.hpp"
#include "app/widgets/connection_row.hpp"
#include "app/widgets/context_menu.hpp"
#include "app/widgets/about_dialog.hpp"
#include "app/widgets/settings_dialog.hpp"
#include "app/widgets/settings_button.hpp"
#include "app/widgets/deploy_catalog_dialog.hpp"
#include "app/widgets/deploy_wizard.hpp"
#include "app/widgets/editor_view.hpp"
#include "app/widgets/permission_dialog.hpp"
#include "app/widgets/prompt_dialog.hpp"
#include "app/widgets/transfer_overlay.hpp"
#include "app/widgets/toast_overlay.hpp"
#include "app/toast_state.hpp"
#include "app/widgets/file_browser.hpp"
#include "app/widgets/find_bar.hpp"
#include "app/widgets/gauge_dial.hpp"
#include "app/widgets/info_row.hpp"
#include "app/widgets/metric_row.hpp"
#include "app/widgets/process_table.hpp"
#include "app/widgets/session_tab.hpp"
#include "app/widgets/splitter.hpp"
#include "app/workspace_layout.hpp"
#include "app/widgets/sparkline_chart.hpp"
#include "app/widgets/terminal_view.hpp"
#include "app/widgets/theme_toggle.hpp"
#include "jtui/jtui.hpp"

namespace jtcli {

namespace {

// Top chrome — 加高到 48px 让品牌图标 + 文字更醒目,同时给 locale /
// theme 控件更舒服的视觉留白(原 36px 控件几乎贴到顶/底边)。
constexpr float kTitleBarHeight = 48.0F;

// Title-bar overlay controls (right of title text, left of system buttons)
constexpr float kTitleSystemButtonsWidth = 138.0F;
constexpr float kTitleControlsGap = 6.0F;
constexpr float kThemeIconSize = 28.0F;
constexpr float kLocaleButtonWidth = 80.0F;
constexpr float kTitleControlHeight = 28.0F;

// Left system-info sidebar
constexpr float kSidebarWidth = 380.0F;
constexpr float kSidebarPadX = 12.0F;
constexpr float kSidebarInnerW = kSidebarWidth - 2.0F * kSidebarPadX;

// Workspace tabs
constexpr float kWorkspaceTabsHeight = 40.0F;
constexpr float kWorkspaceContentPadX = 16.0F;

// Thin coloured rectangle used as a 1px divider. PanelRole only exposes the
// four background tokens, so for borders we drop down to a Widget that
// fill_rect's the theme's `border` colour at paint time.
class Divider : public jtui::Widget {
public:
    [[nodiscard]] std::string_view type_name() const noexcept override {
        return "Divider";
    }
    void paint(jtui::PaintContext& ctx) const override {
        ctx.fill_rect(frame(), jtui::theme::colors().border);
    }
};

// 自绘 TitleBar 左侧 [icon] [JTcli] 品牌区。jtUI 的内置 TitleBar 自己只
// 画 Leading text,没有图标槽 — 我们额外叠一个 widget 在它上面画。注意
// hit_test 必须返回 false,否则会吃掉 TitleBar 的拖拽 / 双击事件,用户
// 拖不动窗口。
class TitleBrandWidget : public jtui::Widget {
public:
    [[nodiscard]] std::string_view type_name() const noexcept override {
        return "TitleBrand";
    }
    // 透明 hit-test:让点击穿过去给底下的 TitleBar 做 DragMove / 双击。
    [[nodiscard]] bool hit_test(jtui::PointF) const noexcept override {
        return false;
    }
    void paint(jtui::PaintContext& ctx) const override {
        const auto f = frame();
        // 48px TitleBar 下,图标做到 36px 见方(上下各留 6px 呼吸),文字
        // 18pt bold 跟图标视觉重量匹配。kIconLeft 比 kPad 大一点,让图
        // 标不要顶到窗口边角。
        constexpr float kPadY = 6.0F;
        constexpr float kIconLeft = 12.0F;
        constexpr float kGap = 10.0F;
        const float icon_h = f.height - 2.0F * kPadY;
        const float icon_x = f.x + kIconLeft;
        const float icon_y = f.y + kPadY;

        const auto& pix = app_icon_pixels();
        if (!pix.empty()) {
            ctx.draw_texture(
                jtui::RectF{icon_x, icon_y, icon_h, icon_h}, pix);
        } else {
            // Fallback: 没解码出图标(资源缺失/非 Windows)就画个 ">_" 占位,
            // 跟旧 About logo 风格一致。
            ctx.fill_rounded_rect(
                jtui::RectF{icon_x, icon_y, icon_h, icon_h},
                jtui::Color{0.10F, 0.12F, 0.16F, 1.0F}, 8.0F);
            ctx.draw_text(
                jtui::RectF{icon_x, icon_y, icon_h, icon_h},
                ">_",
                jtui::theme::color_for(jtui::theme::Tone::Accent),
                jtui::TextAlignment::Center, 18.0F, /*bold=*/true);
        }

        const float text_x = icon_x + icon_h + kGap;
        ctx.draw_text(
            jtui::RectF{text_x, f.y, f.width - (text_x - f.x), f.height},
            "JTcli",
            jtui::theme::colors().text_primary,
            jtui::TextAlignment::Leading, 18.0F, /*bold=*/true);
    }
};


std::unique_ptr<jtui::Text> make_text(
    std::string content, jtui::RectF f,
    jtui::TextStylePreset preset = jtui::TextStylePreset::Body,
    jtui::TextRole role = jtui::TextRole::Primary) {
    auto t = std::make_unique<jtui::Text>();
    t->set_preset(preset);
    t->set_role(role);
    t->set_content(std::move(content));
    t->set_frame(f);
    return t;
}

// Append the 4 cells of one quick-connect row directly to `root` at the
// Look up a connection by id; returns nullptr if not found. Linear search
// is fine — the list rarely grows past a few dozen entries.
const Connection* find_connection(const std::string& id) {
    for (const auto& c : ConnectionStore::all()) {
        if (c.id == id) return &c;
    }
    return nullptr;
}

void build_titlebar_overlays(jtui::Panel& root, float window_width) {
    const float controls_right = window_width - kTitleSystemButtonsWidth - kTitleControlsGap;
    const float controls_y = (kTitleBarHeight - kTitleControlHeight) * 0.5F;

    // Theme toggle (rightmost custom control)
    const float theme_x = controls_right - kThemeIconSize;
    const float theme_y = (kTitleBarHeight - kThemeIconSize) * 0.5F;
    auto theme_icon = std::make_unique<ThemeToggleIcon>();
    theme_icon->set_frame(jtui::RectF{theme_x, theme_y, kThemeIconSize, kThemeIconSize});
    theme_icon->set_on_clicked([]() { jtui::theme::Theme::toggle(); });
    root.append_child(std::move(theme_icon));

    // Locale toggle: a single Ghost button. Label shows the current locale;
    // a click flips to the other one. Two-state toggle is faster than a
    // dropdown and dodges the open-state z-order trap entirely.
    //
    // Tone::Neutral 让 Ghost variant 的文字从 accent 绿降到 text_muted 灰 —
    // 语言切换是次要功能,跟旁边主题切换 (text_primary 月亮) 视觉权重对等,
    // 不抢主标题栏的注意力。
    const float locale_x = theme_x - kTitleControlsGap - kLocaleButtonWidth;
    const bool zh = LocaleManager::current() == Locale::ZhCN;
    auto locale_btn = std::make_unique<jtui::Button>(zh ? tr("locale.zh") : tr("locale.en"));
    locale_btn->set_variant(jtui::ButtonVariant::Ghost);
    locale_btn->set_size(jtui::ButtonSize::Small);
    locale_btn->set_tone(jtui::theme::Tone::Neutral);
    locale_btn->set_frame(jtui::RectF{
        locale_x, controls_y, kLocaleButtonWidth, kTitleControlHeight});
    locale_btn->on_clicked().connect([]() {
        LocaleManager::set(LocaleManager::current() == Locale::ZhCN
                               ? Locale::EnUS
                               : Locale::ZhCN);
    });
    root.append_child(std::move(locale_btn));
}

// Single helper to add a labelled metric row (label on top, ProgressBar
// underneath). Returns the y offset of the next free row.
float add_metric_row(jtui::Panel& root, float x, float y, float w,
                     std::string label, float value, jtui::theme::Tone tone) {
    constexpr float kRowHeight = 36.0F;
    auto bar = std::make_unique<jtui::ProgressBar>();
    bar->set_label(std::move(label));
    bar->set_value(value);
    bar->set_tone(tone);
    bar->set_thickness(8.0F);
    bar->set_frame(jtui::RectF{x, y, w, kRowHeight});
    root.append_child(std::move(bar));
    return y + kRowHeight + 8.0F;
}

void build_sidebar(jtui::Panel& root, float y0, float h,
                    const std::shared_ptr<Session>& session) {
    const float left = 0.0F;
    const float pad_l = kSidebarPadX;

    // Sidebar uses the same `bg_raised` as TitleBar so the y=kTitleBarHeight
    // boundary disappears (was showing as a faint stripe in dark mode where
    // raised #262626 sat above surface_alt #1F1F1F).
    auto sidebar_bg = std::make_unique<jtui::Panel>();
    sidebar_bg->set_role(jtui::PanelRole::Raised);
    sidebar_bg->set_frame(jtui::RectF{left, y0, kSidebarWidth, h});
    root.append_child(std::move(sidebar_bg));

    float y = y0 + 14.0F;

    // Sync status row
    {
        auto dot = std::make_unique<jtui::Panel>();
        dot->set_role(jtui::PanelRole::Surface);
        dot->set_frame(jtui::RectF{pad_l, y + 6.0F, 8.0F, 8.0F});
        // The dot is just a small panel; we let theme tokens handle colour.
        // (For an accent-coloured dot proper, we'd add a draw_callback widget;
        // settling for the panel keeps the file lean.)
        root.append_child(std::move(dot));

        root.append_child(make_text(tr("sysinfo.sync"),
            jtui::RectF{pad_l + 16.0F, y, 200.0F, 20.0F},
            jtui::TextStylePreset::Body, jtui::TextRole::Secondary));
        y += 28.0F;
    }

    // IP row + Copy button. IP value is bound to RemoteMonitor — shows "-"
    // until the first /proc poll succeeds.
    {
        auto ip = std::make_unique<InfoRow>(session, tr("sysinfo.ip"), InfoRow::Field::Ip);
        ip->set_frame(jtui::RectF{pad_l, y + 4.0F, 220.0F, 20.0F});
        root.append_child(std::move(ip));

        auto copy = std::make_unique<jtui::Button>(tr("sysinfo.copy"));
        copy->set_variant(jtui::ButtonVariant::Text);
        copy->set_size(jtui::ButtonSize::Small);
        copy->set_frame(jtui::RectF{
            pad_l + kSidebarInnerW - 56.0F, y, 56.0F, 28.0F});
        // Capture session shared_ptr by value — the button widget is rebuilt
        // on every theme/locale toggle, but the Session it points at outlives
        // these rebuilds (owned by OpenedSessions). No `[this]` traps.
        copy->on_clicked().connect([session]() {
            if (session == nullptr) return;
            // 跟 InfoRow IP 显示一致:优先用 conn.host,fallback 到 monitor IP。
            const std::string& host = session->connected_host();
            if (!host.empty()) {
                write_clipboard_text(host);
                return;
            }
            const RemoteSnapshot s = session->monitor().snapshot();
            if (!s.valid || s.ip.empty()) return;
            write_clipboard_text(s.ip);
        });
        root.append_child(std::move(copy));
        y += 36.0F;
    }

    // System info button (full-width Outlined)
    {
        auto info_btn = std::make_unique<jtui::Button>(tr("sysinfo.system_info"));
        info_btn->set_variant(jtui::ButtonVariant::Outlined);
        info_btn->set_size(jtui::ButtonSize::Medium);
        info_btn->set_frame(jtui::RectF{pad_l, y, kSidebarInnerW, 32.0F});
        root.append_child(std::move(info_btn));
        y += 44.0F;
    }

    // Uptime / Load row — both bound to RemoteMonitor.
    {
        auto up = std::make_unique<InfoRow>(session, tr("sysinfo.uptime"),
                                              InfoRow::Field::Uptime);
        up->set_frame(jtui::RectF{pad_l, y, kSidebarInnerW * 0.5F, 20.0F});
        root.append_child(std::move(up));

        auto load = std::make_unique<InfoRow>(session, tr("sysinfo.load"),
                                                 InfoRow::Field::LoadAvg);
        load->set_frame(jtui::RectF{pad_l + kSidebarInnerW * 0.5F, y,
                                     kSidebarInnerW * 0.5F, 20.0F});
        root.append_child(std::move(load));
        y += 28.0F;
    }

    // CPU + Memory as gauge dials side by side. GaugeDial renders a 270-degree
    // arc (speedometer style) with percentage fill + actual values below.
    // Swap shown as a compact MetricRow (gauge reserved for the two main metrics).
    {
        constexpr float kGaugeH = 125.0F;
        const float half_w = kSidebarInnerW * 0.5F;

        auto cpu_gauge = std::make_unique<GaugeDial>(
            session, tr("sysinfo.cpu"), MetricField::Cpu,
            jtui::theme::Tone::Warning);
        cpu_gauge->set_frame(jtui::RectF{pad_l, y, half_w, kGaugeH});
        root.append_child(std::move(cpu_gauge));

        auto mem_gauge = std::make_unique<GaugeDial>(
            session, tr("sysinfo.memory"), MetricField::Memory,
            jtui::theme::Tone::Accent);
        mem_gauge->set_frame(jtui::RectF{pad_l + half_w, y, half_w, kGaugeH});
        root.append_child(std::move(mem_gauge));

        y += kGaugeH + 4.0F;
    }
    {
        auto swap = std::make_unique<MetricRow>(
            session, tr("sysinfo.swap"), MetricField::Swap,
            jtui::theme::Tone::Info);
        swap->set_frame(jtui::RectF{pad_l, y, kSidebarInnerW, 36.0F});
        root.append_child(std::move(swap));
        y += 44.0F;
    }

    // Process table — header row 内存 | CPU | 命令 over a body of top
    // processes. Header is no longer a tab strip; the columns are fixed
    // table headers (sort indicator drawn by ProcessTable itself).
    {
        constexpr float kTableH = 142.0F;  // 26 header + ~110 body
        auto table = std::make_unique<ProcessTable>(session);
        table->set_frame(jtui::RectF{pad_l, y, kSidebarInnerW, kTableH});
        root.append_child(std::move(table));
        y += kTableH + 8.0F;
    }

    // Network I/O row (↑ TX / ↓ RX). Values are computed from /proc/net/dev
    // delta, so the first sample after connect renders as "0 B/s".
    {
        auto up = std::make_unique<InfoRow>(session, "\xe2\x86\x91", InfoRow::Field::NetUp);
        up->set_frame(jtui::RectF{pad_l, y, kSidebarInnerW * 0.5F, 20.0F});
        root.append_child(std::move(up));

        auto down = std::make_unique<InfoRow>(session, "\xe2\x86\x93", InfoRow::Field::NetDown);
        down->set_frame(jtui::RectF{pad_l + kSidebarInnerW * 0.5F, y,
                                      kSidebarInnerW * 0.5F, 20.0F});
        root.append_child(std::move(down));
        y += 24.0F;
    }

    // Latency / local. Latency we don't measure — kept as static "0ms"
    // until a future ping path lands. Local-host marker stays static text.
    {
        root.append_child(make_text("0ms",
            jtui::RectF{pad_l, y, kSidebarInnerW * 0.5F, 20.0F},
            jtui::TextStylePreset::Caption, jtui::TextRole::Secondary));
        root.append_child(make_text(tr("sysinfo.local"),
            jtui::RectF{pad_l + kSidebarInnerW * 0.5F, y, kSidebarInnerW * 0.5F, 20.0F},
            jtui::TextStylePreset::Caption, jtui::TextRole::Secondary));
        y += 24.0F;
    }

    // Root-fs path + capacity. Both go through InfoRow so the row picks up
    // RemoteMonitor's df parse instead of the old static "Path : Avail/Size"
    // labels (which never showed real numbers).
    {
        auto path = std::make_unique<InfoRow>(session, tr("sysinfo.path"),
                                                InfoRow::Field::DiskMount);
        path->set_frame(jtui::RectF{pad_l, y, kSidebarInnerW * 0.5F, 20.0F});
        root.append_child(std::move(path));

        auto size = std::make_unique<InfoRow>(session, tr("sysinfo.size"),
                                                InfoRow::Field::DiskSize);
        size->set_frame(jtui::RectF{pad_l + kSidebarInnerW * 0.5F, y,
                                     kSidebarInnerW * 0.5F, 20.0F});
        root.append_child(std::move(size));
        y += 24.0F;
    }

    // 「快捷部署」section — 一键部署入口。
    //
    // 设计取舍:jtUI 的 ScrollView 默认 Panel content 不会重新 arrange
    // children(jtUI 默认布局是绝对坐标,Panel::arrange 不递归), 直接套
    // ScrollView 卡片会被 clip 到 viewport 外。改用紧凑卡片(单行 name +
    // button,二行 desc),固定显示前 kSidebarShown 张,其余走「查看全部」
    // modal,modal 比 sidebar 宽,长 desc 不会撞按钮。
    //
    // **section 布局**:整块从 footer 顶反推位置(贴底),不再按 sysinfo
    // 后顺排。这样最大化时上方留白被拉伸,section 内部 4 张卡片 + title
    // + 查看全部按钮高度恒定,desc 不会因为卡片变宽撑长撞按钮。窗口过
    // 矮时 fallback 到 sysinfo 后顺接,避免挤进 sysinfo 区。
    {
        constexpr float kCardH = 44.0F;
        constexpr float kCardGap = 4.0F;
        constexpr std::size_t kSidebarShown = 4;
        // 固定块高:section title(22) + title->card(4) + 4 卡片(4*44 + 3*4)
        //         + card->more(4) + 查看全部按钮(24) = 242
        constexpr float kSectionFixedH =
            22.0F + 4.0F
            + (static_cast<float>(kSidebarShown) * kCardH
               + static_cast<float>(kSidebarShown - 1) * kCardGap)
            + 4.0F + 24.0F;

        const float footer_top = y0 + h - 32.0F - 8.0F;
        const float section_top_pinned = footer_top - kSectionFixedH;
        // y 是 sysinfo 后的当前游标; section_top 取 pinned vs y 中较大者
        // 防止窗口太矮时 section 挤进 sysinfo。
        const float section_top = std::max(y, section_top_pinned);

        const float section_title_y = section_top;
        root.append_child(make_text(tr("deploy.section_title"),
            jtui::RectF{pad_l, section_title_y, kSidebarInnerW, 22.0F},
            jtui::TextStylePreset::Heading));
        y = section_title_y + 26.0F;

        const auto& recipes = deploy::all_recipes();
        const bool has_session = (session != nullptr);

        // **所有** recipe 都需要 detect 缓存 — 不论是否显示在 sidebar,
        // catalog modal 也读这个 cache。
        //
        // 串行化:只 spawn ONE worker 顺序跑全部 recipe 的 detect,共用
        // 一次 probe(/etc/os-release)。早期版本一个 recipe 一个并发
        // worker,7 个 worker 抢同一个 SSH session 的 resource_mu,
        // exec_command_streaming 在 channel open 阶段竞争失败导致
        // started=false,被当成 NotInstalled — 误报全员未装。
        // 用 try_mark_pending 在每个 recipe 上 + 一个全局 atomic 控
        // 制只起一次 worker。
        if (has_session) {
            // 收集需要探测的 recipe id(避免 worker 内再访问 vector,
            // 也避免持有 const auto& 跨线程)
            std::vector<std::string> todo;
            for (const auto& rec : recipes) {
                if (session->deploy_detect_status(rec.id)
                    == Session::DetectStatus::Unknown
                    && session->deploy_detect_try_mark_pending(rec.id)) {
                    todo.push_back(rec.id);
                }
            }
            if (!todo.empty()) {
                std::shared_ptr<Session> sess = session;
                std::thread([sess, todo = std::move(todo)]() {
                    // 一次 probe 给所有 detect 共用
                    const auto info = deploy::probe(sess->ssh());
                    for (const auto& rid : todo) {
                        const auto* rec = deploy::find_recipe(rid);
                        if (rec == nullptr) {
                            sess->deploy_detect_abort(rid);
                            continue;
                        }
                        bool installed = false;
                        if (info.valid()) {
                            installed = deploy::detect_recipe_installed(
                                *rec, info.id, sess->ssh());
                        }
                        sess->deploy_detect_finish(rid,
                            installed ? Session::DetectStatus::Installed
                                      : Session::DetectStatus::NotInstalled);
                        deploy_detect_changed_signal().emit();
                    }
                }).detach();
            }
        }

        std::size_t shown = 0;
        for (const auto& rec : recipes) {
            // 固定显示前 kSidebarShown 张,多余走「查看全部」modal。
            if (shown >= kSidebarShown) break;

            auto card = std::make_unique<jtui::Panel>();
            card->set_role(jtui::PanelRole::Surface);
            card->set_frame(jtui::RectF{pad_l, y, kSidebarInnerW, kCardH});
            root.append_child(std::move(card));

            // detect 状态决定按钮文案 / 颜色:
            //   has_session=false → "请先连接主机" 文字按钮
            //   Unknown          → "检测中"(worker 已在上面启动)
            //   NotInstalled     → "部署"(绿 outlined)→ DeployWizardState::open
            //   Installed        → "卸载"(红 outlined)→ ConfirmDialog → open_uninstall
            using DS = Session::DetectStatus;
            DS det_status = has_session
                ? session->deploy_detect_status(rec.id)
                : DS::Unknown;

            // 卡片内布局:第一行 [name 左对齐 | 按钮 右对齐],第二行 [描述]
            const std::string& name =
                LocaleManager::current() == Locale::ZhCN
                    ? rec.name_zh : rec.name_en;

            // 按钮文案 / 宽度
            std::string btn_label;
            float btn_w = 60.0F;
            jtui::ButtonVariant btn_variant = jtui::ButtonVariant::Outlined;
            jtui::theme::Tone btn_tone = jtui::theme::Tone::Accent;
            if (!has_session) {
                btn_label = tr("deploy.btn_no_session");
                btn_w = 92.0F;
                btn_variant = jtui::ButtonVariant::Text;
            } else if (det_status == DS::Unknown) {
                btn_label = tr("deploy.btn_detecting");
                btn_w = 60.0F;
                btn_variant = jtui::ButtonVariant::Text;
            } else if (det_status == DS::Installed) {
                btn_label = tr("deploy.btn_uninstall");
                btn_w = 60.0F;
                btn_tone = jtui::theme::Tone::Danger;
            } else {
                btn_label = tr("deploy.btn_install");
                btn_w = 60.0F;
            }
            const float btn_x = pad_l + kSidebarInnerW - btn_w - 6.0F;

            root.append_child(make_text(name,
                jtui::RectF{pad_l + 10.0F, y + 5.0F,
                              btn_x - pad_l - 14.0F, 18.0F},
                jtui::TextStylePreset::Body, jtui::TextRole::Primary));

            const std::string& desc =
                LocaleManager::current() == Locale::ZhCN
                    ? rec.description_zh : rec.description_en;
            // 宽度跟 name 同公式 (btn_x - pad_l - 14),给按钮让位。
            // 当前只显示前 4 张 (desc 都短) 不会复现,但 recipe 顺序变化或
            // 加新长描述时仍要保持布局正确。超长 desc 由 DirectWrite 自动
            // ellipsis trimming 末尾省略。
            root.append_child(make_text(desc,
                jtui::RectF{pad_l + 10.0F, y + 24.0F,
                              btn_x - pad_l - 14.0F, 16.0F},
                jtui::TextStylePreset::Caption, jtui::TextRole::Secondary));

            auto btn = std::make_unique<jtui::Button>(btn_label);
            btn->set_variant(btn_variant);
            btn->set_size(jtui::ButtonSize::Small);
            btn->set_tone(btn_tone);
            btn->set_frame(jtui::RectF{btn_x, y + 9.0F, btn_w, 26.0F});
            if (has_session && det_status == DS::NotInstalled) {
                std::string id = rec.id;
                std::shared_ptr<Session> sess = session;
                btn->on_clicked().connect([id, sess]() {
                    DeployWizardState::open(id, sess);
                });
            } else if (has_session && det_status == DS::Installed) {
                // 二次确认:Danger Confirm Dialog,文案带 uninstall_warn
                std::string id = rec.id;
                std::shared_ptr<Session> sess = session;
                std::string rec_name = name;
                std::string warn = LocaleManager::current() == Locale::ZhCN
                    ? rec.uninstall_warn_zh : rec.uninstall_warn_en;
                btn->on_clicked().connect([id, sess, rec_name, warn]() {
                    std::string title = tr("deploy.confirm_uninstall_title");
                    const std::size_t p = title.find("{name}");
                    if (p != std::string::npos) title.replace(p, 6, rec_name);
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
            root.append_child(std::move(btn));

            y += kCardH + kCardGap;
            ++shown;
        }

        // 没显示完时,展示一个可点击的 Text 按钮 — 点击打开 "全部部署项"
        // modal,modal 比 sidebar 宽,长 desc 不会再被裁掉。文案走 i18n,
        // {n} 占位用 recipe 总数(让用户知道还能选哪些)。
        // 位置紧贴 footer_top,跟 section 整体贴底的设计一致。
        if (shown < recipes.size()) {
            const std::string total = std::to_string(recipes.size());
            std::string label = tr("deploy.more_hint");
            const std::size_t pos = label.find("{n}");
            if (pos != std::string::npos) {
                label.replace(pos, 3, total);
            }
            auto more_btn = std::make_unique<jtui::Button>(label);
            more_btn->set_variant(jtui::ButtonVariant::Text);
            more_btn->set_size(jtui::ButtonSize::Small);
            more_btn->set_frame(jtui::RectF{
                pad_l, footer_top - 24.0F, kSidebarInnerW, 24.0F});
            more_btn->on_clicked().connect([]() {
                DeployCatalogState::open();
            });
            root.append_child(std::move(more_btn));
        }
    }

    // Footer — 「关于」+「设置」+「检查更新」三列并排,8px gap。
    // 关于 / 检查更新仍走 Text Button(无背景),设置走自绘 SettingsButton
    // (齿轮 SVG icon + 文本, hover 浅底), 视觉上跟左右两个 Text 按钮统一
    // 都是无 outlined card 的纯点击区。
    {
        const float footer_y = y0 + h - 32.0F;
        constexpr float kFooterBtnH = 24.0F;
        constexpr float kFooterGap = 8.0F;
        const float btn_w = (kSidebarInnerW - kFooterGap * 2.0F) / 3.0F;

        auto about = std::make_unique<jtui::Button>(tr("footer.about"));
        about->set_variant(jtui::ButtonVariant::Text);
        about->set_size(jtui::ButtonSize::Small);
        about->set_frame(jtui::RectF{pad_l, footer_y, btn_w, kFooterBtnH});
        about->on_clicked().connect([]() {
            AboutDialogState::open();
        });
        root.append_child(std::move(about));

        auto gear_btn = std::make_unique<SettingsButton>();
        gear_btn->set_frame(jtui::RectF{
            pad_l + btn_w + kFooterGap, footer_y, btn_w, kFooterBtnH});
        root.append_child(std::move(gear_btn));

        auto check = std::make_unique<jtui::Button>(tr("footer.check_update"));
        check->set_variant(jtui::ButtonVariant::Text);
        check->set_size(jtui::ButtonSize::Small);
        check->set_frame(jtui::RectF{
            pad_l + (btn_w + kFooterGap) * 2.0F, footer_y, btn_w, kFooterBtnH});
        root.append_child(std::move(check));
    }
}

void build_quick_connect_card(jtui::Panel& root, float x, float w,
                               float content_y, float /*content_h*/) {
    const float card_x = x + kWorkspaceContentPadX;
    const float card_w = w - 2.0F * kWorkspaceContentPadX;
    const float card_y = content_y;
    const float card_h = 56.0F + 32.0F * static_cast<float>(
        std::max<std::size_t>(ConnectionStore::all().size(), 1U)) + 16.0F;

    auto card = std::make_unique<jtui::Panel>();
    card->set_role(jtui::PanelRole::SurfaceAlt);
    card->set_frame(jtui::RectF{card_x, card_y, card_w, card_h});
    root.append_child(std::move(card));

    root.append_child(make_text(tr("workspace.quick_connect"),
        jtui::RectF{card_x + 16.0F, card_y + 14.0F, 200.0F, 24.0F},
        jtui::TextStylePreset::Heading));

    constexpr float kHeaderBtnH = 28.0F;
    constexpr float kClearBtnW = 64.0F;
    constexpr float kAddBtnW = 108.0F;
    constexpr float kHeaderBtnGap = 8.0F;

    auto clear = std::make_unique<jtui::Button>(tr("workspace.clear"));
    clear->set_variant(jtui::ButtonVariant::Outlined);
    clear->set_size(jtui::ButtonSize::Small);
    clear->set_frame(jtui::RectF{
        card_x + card_w - 16.0F - kClearBtnW,
        card_y + 12.0F, kClearBtnW, kHeaderBtnH});
    root.append_child(std::move(clear));

    auto add_btn = std::make_unique<jtui::Button>(tr("sidebar.new_connection"));
    add_btn->set_variant(jtui::ButtonVariant::Filled);
    add_btn->set_size(jtui::ButtonSize::Small);
    add_btn->set_frame(jtui::RectF{
        card_x + card_w - 16.0F - kClearBtnW - kHeaderBtnGap - kAddBtnW,
        card_y + 12.0F, kAddBtnW, kHeaderBtnH});
    add_btn->on_clicked().connect([]() {
        NewConnectionDialogState::open();
    });
    root.append_child(std::move(add_btn));

    // ConnectionRow widgets — clickable, hover-aware, paint themselves with
    // selection feedback. Driven by ConnectionStore::all().
    float row_y = card_y + 56.0F;
    const float row_x = card_x + 16.0F;
    const float row_w = card_w - 32.0F;
    for (const auto& e : ConnectionStore::all()) {
        auto row = std::make_unique<ConnectionRow>(e);
        row->set_frame(jtui::RectF{row_x, row_y, row_w, 32.0F});
        root.append_child(std::move(row));
        row_y += 32.0F;
    }
}

// Builds the upper "terminal" pane for the active tab. Once a Session
// exists we keep rendering TerminalView even after disconnect so the user
// can inspect/copy scrollback history; TerminalView itself paints the
// disconnected banner and handles Enter-to-reconnect. Connecting remains
// a lightweight placeholder because no terminal bytes have arrived yet.
jtui::Widget* build_terminal_pane(jtui::Panel& root, jtui::RectF frame_rect,
                                    const std::shared_ptr<Session>& session) {
    const SshState ssh_state = (session != nullptr)
                                  ? session->ssh().state()
                                  : SshState::Idle;
    if (session != nullptr
        && (ssh_state == SshState::Connected
            || ssh_state == SshState::Failed
            || ssh_state == SshState::Idle)) {
        auto terminal = std::make_unique<TerminalView>(session);
        auto* raw = terminal.get();
        terminal->set_frame(frame_rect);
        root.append_child(std::move(terminal));
        return raw;
    }
    auto terminal = std::make_unique<jtui::RealtimeCanvas>();
    auto* raw = terminal.get();
    terminal->set_frame(frame_rect);
    const std::string placeholder = tr("session.status.connecting");
    terminal->set_draw_callback(
        [frame_rect, placeholder](jtui::PaintContext& ctx) {
            ctx.fill_rounded_rect(frame_rect, jtui::theme::colors().bg_base, 8.0F);
            // 占位区给宽 80% / 高 60% 的中央矩形,jtUI draw_text 会按 rect
            // 宽度软换行 — stub 模式诊断信息较长,单行 24px 会被截断,所以
            // 留足够高度让多行自然展开,垂直居中靠 rect 的 y/height 推到
            // frame 中段。
            const float msg_w = frame_rect.width * 0.80F;
            const float msg_h = frame_rect.height * 0.60F;
            const float msg_x = frame_rect.x + (frame_rect.width - msg_w) * 0.5F;
            const float msg_y = frame_rect.y + (frame_rect.height - msg_h) * 0.5F;
            ctx.draw_text(
                jtui::RectF{msg_x, msg_y, msg_w, msg_h},
                placeholder,
                jtui::theme::colors().text_muted,
                jtui::TextAlignment::Center,
                14.0F,
                false);
        });
    root.append_child(std::move(terminal));
    return raw;
}

// Builds the lower "files" pane — real FileBrowser when there's an active
// session, falling back to a static placeholder otherwise. The browser
// owns its own current_path / cached entries and refetches via the
// session's SftpSession on Connected.
FileBrowser* build_files_pane(jtui::Panel& root, jtui::RectF frame_rect,
                                 const std::shared_ptr<Session>& session) {
    auto browser = std::make_unique<FileBrowser>(session);
    auto* raw = browser.get();
    browser->set_frame(frame_rect);
    root.append_child(std::move(browser));
    return raw;
}

// Post-login workspace content: vertical 60/40 split — terminal on top,
// SFTP file browser below. Header chrome (host/user/disconnect button) is
// gone in the new layout — the active session tab carries identity, the
// connection-state dot on the tab carries connected/failed state, and the
// × on the tab is the disconnect path.
void build_session_view(jtui::Panel& root, float x, float w,
                         float content_y, float content_h,
                         const std::shared_ptr<Session>& session) {
    const float pad = kWorkspaceContentPadX;
    const float pane_x = x + pad;
    const float pane_w = w - 2.0F * pad;
    constexpr float kBottomPad   = 16.0F;
    constexpr float kSplitterH   = 6.0F;  // splitter 视觉/命中区
    const float total_h = content_h - kBottomPad;

    // 终端高度按用户拖拽到的比例算(WorkspaceLayout 全局静态)。
    // ratio = 终端占可用高度的比例,默认 0.6,可拖到 [0.15, 0.85]。
    const float ratio  = WorkspaceLayout::term_files_ratio();
    const float term_h = (total_h - kSplitterH) * ratio;
    const float files_h = (total_h - kSplitterH) - term_h;
    const float split_y = content_y + term_h;

    const jtui::RectF term_frame{pane_x, content_y, pane_w, term_h};
    jtui::Widget* term_widget = build_terminal_pane(root, term_frame, session);

    const jtui::RectF files_frame{
        pane_x, split_y + kSplitterH, pane_w, files_h};
    FileBrowser* files_widget = build_files_pane(root, files_frame, session);

    // 终端 ⟷ 文件管理器 之间的水平 splitter — live 模式,跟 FileBrowser
    // 内 tree/list splitter 一样实时跟手:on_drag(dy) 直接 set_frame on
    // terminal + files + 自己,**不触发 rebuild**(WorkspaceLayout setter 不
    // emit signal,见 workspace_layout.hpp 注释),press capture 保持。
    //
    // 这要求 build_terminal_pane / build_files_pane 各返回顶层 widget 的
    // raw 指针 — 它们都是 single widget(TerminalView / RealtimeCanvas
    // / FileBrowser),内部 children frame 在自己 tick 里
    // 重排(FileBrowser layout_path_input_ / layout_splitter_),所以
    // set_frame on 顶层 widget 后下一帧 children 自动跟随,无需父级递归。
    {
        auto splitter = std::make_unique<Splitter>(Splitter::Orientation::Horizontal);
        splitter->set_frame(jtui::RectF{pane_x, split_y, pane_w, kSplitterH});
        // 拖动范围 — clamp 到 [kMinTermFilesRatio, kMaxTermFilesRatio]
        // 对应的 y 范围,防止 splitter 拖到标题栏或越下界。
        const float drag_total_h = total_h - kSplitterH;
        const float min_split_y =
            content_y + drag_total_h * WorkspaceLayout::kMinTermFilesRatio;
        const float max_split_y =
            content_y + drag_total_h * WorkspaceLayout::kMaxTermFilesRatio;
        splitter->set_drag_range(min_split_y, max_split_y);
        // 关键:dirty 覆盖到整个可拖区(terminal + splitter + files),不是
        // splitter 自己 1px 线。否则 sibling widget 缩小后旧 frame 区残影。
        splitter->set_expanded_paint_bounds(jtui::RectF{
            pane_x, content_y, pane_w, total_h});

        splitter->set_on_drag([term_widget, files_widget, drag_total_h, content_y](float dy) {
            if (term_widget == nullptr || files_widget == nullptr) return;
            if (drag_total_h <= 0.0F) return;
            // 直接 set_frame on sibling widgets:终端高度 +dy,文件高度 -dy。
            const jtui::RectF tf = term_widget->frame();
            term_widget->set_frame(jtui::RectF{
                tf.x, tf.y, tf.width, tf.height + dy});
            const jtui::RectF ff = files_widget->frame();
            files_widget->set_frame(jtui::RectF{
                ff.x, ff.y + dy, ff.width, ff.height - dy});
            // FileBrowser 内的 path_input/search_input/splitter 平时靠 tick
            // 重排,但 WM_MOUSEMOVE 路径 jtUI 不调 tick_widget_tree → 拖动
            // 期不跟手。这里同步调一次让 children 立刻跟新 frame 走。
            files_widget->relayout_children_now();
            // 写 WorkspaceLayout(setter 不 emit,纯状态持久化跨 rebuild)。
            const float new_term_h = tf.height + dy;
            WorkspaceLayout::set_term_files_ratio(new_term_h / drag_total_h);
        });
        // 双击重置:重排 terminal + files + splitter 三个 frame 到默认 60/40。
        // 需要 splitter 自己 raw ptr 来 set_frame self,append 前 .get()。
        auto* splitter_raw = splitter.get();
        splitter->set_on_double_click([term_widget, files_widget, splitter_raw,
                                       drag_total_h, content_y, pane_x, pane_w]() {
            if (term_widget == nullptr || files_widget == nullptr) return;
            WorkspaceLayout::reset_term_files_ratio();
            const float ratio = WorkspaceLayout::term_files_ratio();
            const float new_term_h = drag_total_h * ratio;
            const float new_files_h = drag_total_h - new_term_h;
            term_widget->set_frame(jtui::RectF{
                pane_x, content_y, pane_w, new_term_h});
            files_widget->set_frame(jtui::RectF{
                pane_x, content_y + new_term_h + kSplitterH,
                pane_w, new_files_h});
            splitter_raw->set_frame(jtui::RectF{
                pane_x, content_y + new_term_h, pane_w, kSplitterH});
            files_widget->relayout_children_now();
        });
        root.append_child(std::move(splitter));
    }

    // Find bar — sits in the upper-right of the terminal pane while open.
    // Appended AFTER the terminal so its frame wins hit-test in the
    // overlap region; the global ContextMenu (appended later in
    // build_main_window) still beats it when open. Only mount when the
    // singleton says open() has been triggered, so closed state has zero
    // tree cost.
    if (TerminalFindState::is_open()) {
        constexpr float kBarW = 360.0F;
        constexpr float kBarH = 36.0F;
        constexpr float kBarMargin = 12.0F;
        const jtui::RectF bar_frame{
            term_frame.x + term_frame.width - kBarW - kBarMargin,
            term_frame.y + kBarMargin,
            kBarW, kBarH};
        auto bar = std::make_unique<FindBar>(bar_frame);
        root.append_child(std::move(bar));
    }
}

// Builds the full row of session tabs at the top of the workspace, one
// SessionTab per OpenedSessions::tabs() entry plus a trailing "+" button.
// Each tab's click → activate(idx); each tab's × → close(idx). The "+"
// just appends a new empty tab via add_empty_tab() — this is the
// browser-tab gesture: never disturbs an existing tab's session, so a
// connected tab keeps its SshSession alive while the user works in a
// fresh tab.
void build_session_tab_strip(jtui::Panel& root, float x, float /*w*/, float y0) {
    constexpr float kTabH = 32.0F;
    constexpr float kTabW = 180.0F;
    constexpr float kTabGap = 4.0F;
    constexpr float kAddBtnW = 28.0F;

    const auto& tabs = OpenedSessions::tabs();
    const std::size_t active = OpenedSessions::active_idx();

    float tab_x = x + kWorkspaceContentPadX;

    for (std::size_t i = 0; i < tabs.size(); ++i) {
        const std::string& cid = tabs[i].conn_id;
        const Connection* conn = cid.empty() ? nullptr : find_connection(cid);
        const std::string title = (conn != nullptr) ? conn->name
                                                     : tr("tabs.new_tab");
        // Each tab now reads its OWN session's state for the green dot.
        // Multi-tab concurrent: every connected tab paints green at once,
        // and one tab's transitions don't affect any other tab's dot.
        const auto& entry_session = tabs[i].session;
        const bool connected = (entry_session != nullptr)
                               && entry_session->ssh().state() == SshState::Connected;
        const bool is_active = (i == active);
        const std::size_t idx = i;

        auto tab = std::make_unique<SessionTab>(
            title, connected, is_active,
            /*on_activate=*/[idx]() { OpenedSessions::activate(idx); },
            /*on_close=*/[idx]() { OpenedSessions::close(idx); });
        tab->set_frame(jtui::RectF{tab_x, y0, kTabW, kTabH});
        root.append_child(std::move(tab));

        tab_x += kTabW + kTabGap;
    }

    // "+" — append a fresh empty tab. Browser-style: never touches existing
    // tabs' sessions. The reconciler in main.cpp sees an active tab with
    // empty conn_id and leaves any background SshSession alone.
    auto add_btn = std::make_unique<jtui::Button>(tr("tabs.add_tab"));
    add_btn->set_variant(jtui::ButtonVariant::Text);
    add_btn->set_size(jtui::ButtonSize::Small);
    add_btn->set_frame(jtui::RectF{tab_x, y0 + 4.0F, kAddBtnW, kTabH - 8.0F});
    add_btn->on_clicked().connect([]() {
        OpenedSessions::add_empty_tab();
    });
    root.append_child(std::move(add_btn));
}

void build_workspace(jtui::Panel& root, float x, float w, float y0, float h,
                      const std::shared_ptr<Session>& session) {
    auto bg = std::make_unique<jtui::Panel>();
    bg->set_role(jtui::PanelRole::Surface);
    bg->set_frame(jtui::RectF{x, y0, w, h});
    root.append_child(std::move(bg));

    // Server-session tab strip (replaces the old fixed Terminal/Files/
    // Monitor/Editor tabs — workspace mode is now driven by selection +
    // session state, not by a tab pick).
    build_session_tab_strip(root, x, w, y0 + 8.0F);

    const float content_y = y0 + 8.0F + kWorkspaceTabsHeight + 8.0F;
    const float content_h = h - (content_y - y0);

    // Active tab drives content. No session = quick-connect landing;
    // server tab = terminal + files split.
    if (session != nullptr) {
        build_session_view(root, x, w, content_y, content_h, session);
    } else {
        build_quick_connect_card(root, x, w, content_y, content_h);
    }
}

}  // namespace

std::unique_ptr<jtui::Panel> build_main_window(float width, float height) {
    auto root = std::make_unique<jtui::Panel>();
    root->set_role(jtui::PanelRole::Base);
    root->set_frame(jtui::RectF{0.0F, 0.0F, width, height});

    auto frame = std::make_unique<jtui::WindowFrame>();
    frame->set_frameless(true);
    frame->set_frame(jtui::RectF{0.0F, 0.0F, width, height});
    root->append_child(std::move(frame));

    // TitleBar 自带的 leading-text 由 TitleBrandWidget 接管(图标 + 文本一起画)。
    // 传空标题免得跟 brand 文本重叠;系统按钮区(min/max/close)还在原位。
    auto title_bar = std::make_unique<jtui::TitleBar>("");
    title_bar->set_frame(jtui::RectF{0.0F, 0.0F, width, kTitleBarHeight});
    root->append_child(std::move(title_bar));

    // 自绘品牌区:[icon] [JTcli],叠在 TitleBar 上方;hit_test 透明
    // 让拖拽窗口 / 双击最大化继续走 TitleBar。
    auto brand = std::make_unique<TitleBrandWidget>();
    brand->set_frame(jtui::RectF{0.0F, 0.0F,
                                  width - kTitleSystemButtonsWidth,
                                  kTitleBarHeight});
    root->append_child(std::move(brand));

    const float content_y = kTitleBarHeight;
    const float content_h = height - kTitleBarHeight;

    // Compute the active session once so sidebar widgets and workspace
    // widgets read from the same per-tab state. Null means the active tab
    // is an empty new-tab landing.
    std::shared_ptr<Session> active = OpenedSessions::active_session();

    build_sidebar(*root, content_y, content_h, active);
    build_workspace(*root, kSidebarWidth, width - kSidebarWidth,
                     content_y, content_h, active);

    // 1px vertical divider between sidebar (raised) and workspace (surface)
    // — explicit so the boundary doesn't rely on bg colour difference alone.
    auto divider = std::make_unique<Divider>();
    divider->set_frame(jtui::RectF{kSidebarWidth, content_y, 1.0F, content_h});
    root->append_child(std::move(divider));

    // Title-bar overlays (locale dropdown + theme icon) appended LAST so the
    // dropdown's open-state panel — which extends down into the y range of
    // the workspace tabs strip — wins both paint and hit-test against the
    // widgets it overlaps. Earlier ordering let workspace tabs swallow item
    // clicks at y=44–84 and the language switch appeared "unresponsive".
    build_titlebar_overlays(*root, width);

    // Modal layer absolute last so it sits on top of everything when open.
    // No-op when closed.
    append_new_connection_modal(*root, width, height);
    // ProxyEdit 子模态 append 在 NewConnectionDialog 之后 — z-order 在
    // 父对话框之上, KeyCatcher / scrim 都会盖住父对话框的事件。
    append_proxy_edit_modal(*root, width, height);

    // Context menu layer — last among all overlays so its hit-test wins
    // over modal / dropdowns. ContextMenu has a full-window scrim so any
    // outside click dismisses.
    if (ContextMenuState::is_open()) {
        auto menu = std::make_unique<ContextMenu>(
            ContextMenuState::position(),
            ContextMenuState::items(),
            []() { ContextMenuState::close(); });
        menu->set_frame(jtui::RectF{0.0F, 0.0F, width, height});
        root->append_child(std::move(menu));
    }

    // Prompt-input modal (新建文件夹 / 重命名). Append even later than the
    // context menu — when both happen to be open (rare, but possible if
    // a menu item opens the prompt and the user clicks before the menu's
    // own close-rebuild settles), the prompt should win the hit-test.
    if (PromptDialogState::is_open()) {
        auto prompt = std::make_unique<PromptDialog>(width, height);
        prompt->set_frame(jtui::RectF{0.0F, 0.0F, width, height});
        root->append_child(std::move(prompt));
    }

    // Name-conflict modal — 拖放批传遇到远端同名文件时弹出。worker 卡
    // promise.wait 等用户决议,所以视觉上必须 always-on-top → append 在
    // ConfirmDialog 之后(z-order 高于普通 confirm)。
    if (NameConflictDialogState::is_open()) {
        auto conflict = std::make_unique<NameConflictDialog>(width, height);
        conflict->set_frame(jtui::RectF{0.0F, 0.0F, width, height});
        root->append_child(std::move(conflict));
    }

    // Permission(chmod) modal — 同 confirm 一组 modal,append 在 confirm
    // 之后,保证 z-order 优先。
    if (PermissionDialogState::is_open()) {
        auto perm = std::make_unique<PermissionDialog>(width, height);
        perm->set_frame(jtui::RectF{0.0F, 0.0F, width, height});
        root->append_child(std::move(perm));
    }

    // In-app editor modal — 占整窗,append 在 perm 之后保 z-order。
    if (EditorState::is_open()) {
        auto editor = std::make_unique<EditorView>(width, height);
        editor->set_frame(jtui::RectF{0.0F, 0.0F, width, height});
        root->append_child(std::move(editor));
    }

    // About dialog — 占整窗 modal,append 在 editor 之后保 z-order。
    if (AboutDialogState::is_open()) {
        auto about = std::make_unique<AboutDialog>(width, height);
        about->set_frame(jtui::RectF{0.0F, 0.0F, width, height});
        root->append_child(std::move(about));
    }

    // Settings dialog — 跟 About 同款 modal,只能开一个,但 z-order 上 About
    // 比 Settings 后挂(About 由 footer 触发,Settings 由 sidebar 齿轮触发)。
    // 两个都开理论上能共存,实际不会(用户每次只点一个)。
    if (SettingsDialogState::is_open()) {
        auto settings = std::make_unique<SettingsDialog>(width, height);
        settings->set_frame(jtui::RectF{0.0F, 0.0F, width, height});
        root->append_child(std::move(settings));
    }

    // 「全部部署项」catalog modal — 列出所有 recipe,append 在 wizard 之前。
    // 用户点 catalog 内的部署按钮 → catalog close + wizard open;两者不会
    // 同时显示,但 z-order 仍 catalog < wizard 保险。
    if (DeployCatalogState::is_open()) {
        // catalog 需要知道 active session 才能挂 click;active session 跟
        // 上面 build_sidebar 用的同一个,这里重新查一次。
        auto active_for_cat = OpenedSessions::active_session();
        auto cat = std::make_unique<DeployCatalogDialog>(width, height,
                                                            active_for_cat);
        cat->set_frame(jtui::RectF{0.0F, 0.0F, width, height});
        root->append_child(std::move(cat));
    }

    // 部署向导 modal — 比 About 优先级更高(用户按部署中再点 About 极少见,
    // 但 About 是只读, 不会跟 deploy 抢焦点)。append 顺序最后保证 z-order。
    if (DeployWizardState::is_open()) {
        auto wiz = std::make_unique<DeployWizardDialog>(width, height);
        wiz->set_frame(jtui::RectF{0.0F, 0.0F, width, height});
        root->append_child(std::move(wiz));
    }

    // Confirm modal — 危险操作(删除 / 卸载二次确认等)走这里。**必须 append
    // 在所有"主 modal"之后**,否则 deploy_wizard / new_connection 等弹出的
    // 二级 confirm 会被主 modal 的 hit-test 截胡 — jtUI 按 append 倒序 hit-test,
    // confirm 在前的话,后 append 的主 modal 拦住所有 click,confirm 的 scrim
    // 完全不工作(2026-05-14 实测:用户点 deploy 卸载的"开始卸载"后,confirm
    // 已开但点击仍走 deploy → 误触 close → phase=Closed → 后续 enter_running
    // skip)。
    if (ConfirmDialogState::is_open()) {
        auto confirm = std::make_unique<ConfirmDialog>(width, height);
        confirm->set_frame(jtui::RectF{0.0F, 0.0F, width, height});
        root->append_child(std::move(confirm));
    }

    // Host key 校验弹窗 — append 最后 modal 保证最高 z-order。这是连接
    // 握手期的关键安全决策点,worker thread 阻塞等用户决定;期间用户操
    // 作其它 widget 可能引发歧义,所以让它盖住所有其它 modal。实际上
    // 同时打开 hostkey + 其它 modal 概率极低(hostkey 时还没 Connected,
    // 其它 modal 都依赖已 Connected 的 session),保险起见仍走 z-order。
    if (HostKeyDialogState::is_open()) {
        auto hk = std::make_unique<HostKeyDialog>(width, height);
        hk->set_frame(jtui::RectF{0.0F, 0.0F, width, height});
        root->append_child(std::move(hk));
    }

    // Transfer progress chip — bottom-right, non-modal so it doesn't
    // block the rest of the UI. Mount only while a transfer is current.
    //
    // 关键:frame 必须只覆盖 chip 实际显示的 320×64 小矩形,**不能**用整窗
    // frame。jtUI hit-test 走 rbegin→rend,chip 是 root 最后 append 的
    // child,如果 frame 全窗,所有点击都撞它 → on_click 内部用 chip_rect_
    // 过滤后什么也不做,但点击事件已经被 chip 吞掉,TerminalView 拿不到
    // 焦点,用户打字进不去。frame 缩到 320×64 后,chip 之外的点击穿透到
    // 下层 widget(终端 / 文件浏览器 / sidebar),焦点恢复正常。
    const bool transfer_active = (TransferState::current() != nullptr);
    if (transfer_active) {
        constexpr float kChipW = 320.0F;
        constexpr float kChipH = 64.0F;
        constexpr float kChipMargin = 16.0F;
        auto overlay = std::make_unique<TransferOverlay>(width, height);
        overlay->set_frame(jtui::RectF{
            width - kChipW - kChipMargin,
            height - kChipH - kChipMargin,
            kChipW, kChipH});
        root->append_child(std::move(overlay));
    }

    // Toast 提示 chip — 右下角,与 transfer chip 错位堆叠(toast 在上)。
    // 同样的 frame 缩到 chip rect 的策略,不吞下层点击。append 在 transfer
    // 之后,rbegin hit-test 让 toast chip 在最上层(点击优先 dismiss toast)。
    if (ToastState::current()) {
        // transfer chip 是 64h + 16margin,toast 要避开它再加 8px gap。
        const float bottom_offset = transfer_active ? (64.0F + 8.0F) : 0.0F;
        auto overlay = std::make_unique<ToastOverlay>(width, height,
                                                        bottom_offset);
        overlay->set_frame(overlay->chip_rect_());
        root->append_child(std::move(overlay));
    }

    // 主窗口 drop-shadow 走 DWM 系统阴影 (DwmExtendFrameIntoClientArea
     // 在 application.cpp 窗口创建时挂上),不再在 widget 层画外阴影 —
     // 那只能画线条边框,达不到参考图里 frameless 窗口外的柔光阴影效果。

    return root;
}

}  // namespace jtcli
