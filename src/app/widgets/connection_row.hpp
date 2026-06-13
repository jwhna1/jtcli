#pragma once

#include <chrono>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "app/confirm_dialog_state.hpp"
#include "app/connection_store.hpp"
#include "app/context_menu_state.hpp"
#include "app/dialogs/new_connection_dialog.hpp"
#include "app/i18n.hpp"
#include "app/opened_sessions.hpp"
#include "app/widgets/context_menu.hpp"
#include "jtui/jtui.hpp"

namespace jtcli {

// One row in the quick-connect list. Self-contained widget — paints icon +
// name + path placeholder + user inline so we don't need a wrapper Panel +
// 4 child Text widgets (which previously caused the absolute-coord layout
// bug). Click toggles selection through SelectionState.
class ConnectionRow : public jtui::Widget {
public:
    explicit ConnectionRow(Connection conn) : conn_(std::move(conn)) {}

    [[nodiscard]] std::string_view type_name() const noexcept override {
        return "ConnectionRow";
    }

    [[nodiscard]] bool is_selected() const noexcept {
        return OpenedSessions::active_conn_id() == conn_.id;
    }

    // 右键 → 弹连接行菜单(打开/编辑/复制/删除)。Putty/MobaXterm
    // 都是这套交互;X / ✎ hover 图标保留为快捷入口,但右键菜单才是主路径。
    // 注:jtUI dispatcher 的 RBUTTON 走 on_event 的 MouseDown 路径,不走
    // on_click;两路互不冲突。回调全部 capture by value(§3.11/§3.15) —
    // ContextMenu::open 触发 rebuild 会销毁当前 ConnectionRow,this/conn_
    // 引用都会 dangling。
    bool on_event(jtui::Event& ev) override {
        jtui::EventBase& base = jtui::event_base(ev);
        if (base.phase != jtui::EventPhase::Target) {
            return jtui::Widget::on_event(ev);
        }
        if (auto* m = std::get_if<jtui::MouseEvent>(&ev)) {
            if (m->kind == jtui::EventKind::MouseDown
                && m->button == jtui::MouseButton::Right) {
                open_context_menu_(m->position);
                base.handled = true;
                return true;
            }
        }
        return jtui::Widget::on_event(ev);
    }

    void on_click(jtui::PointF p) override {
        // Hover-revealed icons (delete X, edit ✎) take precedence over the
        // double-click activation. Both are painted only while hovered;
        // their hit zones are gated on hovered() too so a quick mouse-in +
        // click never lands on an invisible icon.
        if (hovered() && delete_rect().contains(p)) {
            const std::string id = conn_.id;
            ConnectionStore::remove(id);
            return;
        }
        if (hovered() && edit_rect().contains(p)) {
            // Open the connection dialog in edit mode — pre-fills with the
            // existing fields, confirm path will UPDATE the entry rather
            // than INSERT a new one.
            NewConnectionDialogState::open_for_edit(conn_);
            return;
        }

        // Double-click to open. Single click is a no-op so accidental taps
        // in the list don't yank the user into a session. Threshold 400ms
        // matches the Windows default DCLK timing.
        const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
        if (last_click_ms_ != 0 && (now_ms - last_click_ms_) <= kDoubleClickWindowMs) {
            last_click_ms_ = 0;
            // open_or_focus is dedup-aware: if a tab for this connection
            // already exists, it just focuses it; otherwise it fills the
            // active empty tab or appends a new one (and constructs a
            // fresh Session on a worker thread).
            OpenedSessions::open_or_focus(conn_);
            return;
        }
        last_click_ms_ = now_ms;
    }

    void paint(jtui::PaintContext& ctx) const override {
        const auto& c = jtui::theme::colors();
        const jtui::RectF f = frame();
        const bool dark = jtui::theme::Theme::mode() == jtui::theme::ThemeMode::Dark;

        // 行底部 divider 线 — 只在深色主题画。
        //   * 深色:行间没分隔时 hover bg 跟 surface_alt 太接近,divider 帮
        //     用户看清行边界。
        //   * 浅色:用户反馈 divider 干扰视觉,卡片本身已有圆角 + 阴影分割
        //     行,hover bg 又显眼,不需要 divider。
        // selected / hover 状态不画 — bg 块自带视觉分隔。
        const bool show_bg = is_selected() || hovered();
        if (dark && !show_bg) {
            const float divider_y = f.y + f.height - 0.5F;
            ctx.line(
                jtui::PointF{f.x + 6.0F,             divider_y},
                jtui::PointF{f.x + f.width - 6.0F,   divider_y},
                c.divider, 1.0F);
        }

        // Background per state.
        //   * selected:c.accent_soft(品牌色软填充,跟 selected 文本同源)。
        //   * hover:用 text_primary 的低 alpha 叠色 — Material Design
        //     "state layer"做法。原 c.field_bg_hover 在深色主题下跟卡片
        //     bg 几乎同色看不出 hover;text_primary 在深色 = 浅色,在浅色
        //     = 深色,叠 8-10% alpha 两套主题都有可见反差,无需为各 mode
        //     单独配色。
        // 透明时跳过 fill,让卡片 bg 透出。
        jtui::Color bg{0.0F, 0.0F, 0.0F, 0.0F};
        if (is_selected()) {
            bg = c.accent_soft;
        } else if (hovered()) {
            const auto& fg = c.text_primary;
            // 浅色主题下 fg 是接近黑的深色,8% alpha 视觉柔和;深色主题
            // 下 fg 是接近白的亮色,10% alpha 才够显眼。用户反馈"反差稍
            // 大一点"按这个值兜底,后续根据实际再调。
            bg = jtui::Color{fg.r, fg.g, fg.b, dark ? 0.10F : 0.08F};
        }
        if (bg.a > 0.0F) {
            ctx.fill_rounded_rect(f, bg, 4.0F);
        }

        const float text_y = f.y + (f.height - 20.0F) * 0.5F;

        // 服务器图标 — 两层 1U 机箱风格 SVG 几何拼装:每层一个圆角矩形,
        // 左侧一个 LED 圆点,右侧若干横向短线模拟散热槽。颜色随选中态切换
        // (selected = accent 绿,默认 = text_secondary,hover 时由整行 bg
        // 提示无需图标自身变色)。深浅主题:全部用 theme.colors 动态取,
        // 切换主题时跟其他控件一同更新。
        const jtui::Color icon_color = is_selected() ? c.accent
                                                      : c.text_secondary;
        const jtui::Color led_color  = is_selected() ? c.accent
                                                      : c.success;
        const float ix = f.x + 12.0F;
        const float chassis_w = 22.0F;
        const float chassis_h = 7.5F;
        const float chassis_gap = 3.0F;
        const float icon_total_h = chassis_h * 2.0F + chassis_gap;
        const float iy = f.y + (f.height - icon_total_h) * 0.5F;
        for (int layer = 0; layer < 2; ++layer) {
            const float ly = iy + static_cast<float>(layer) * (chassis_h + chassis_gap);
            ctx.stroke_rounded_rect(
                jtui::RectF{ix, ly, chassis_w, chassis_h},
                icon_color, 2.0F, 1.3F);
            // LED 左侧
            ctx.fill_ellipse(
                jtui::RectF{ix + 2.5F, ly + chassis_h * 0.5F - 1.5F, 3.0F, 3.0F},
                led_color);
            // 散热槽右侧 — 2 条短线
            const float vent_x = ix + 11.0F;
            const float vent_y = ly + chassis_h * 0.5F - 1.5F;
            ctx.fill_rect(
                jtui::RectF{vent_x, vent_y,     8.0F, 0.8F}, icon_color);
            ctx.fill_rect(
                jtui::RectF{vent_x, vent_y + 2.2F, 8.0F, 0.8F}, icon_color);
        }

        const jtui::Color name_color = is_selected() ? c.accent : c.text_primary;
        ctx.draw_text(
            jtui::RectF{f.x + 40.0F, text_y, 300.0F, 20.0F},
            conn_.name,
            name_color,
            jtui::TextAlignment::Leading,
            14.0F);

        ctx.draw_text(
            jtui::RectF{f.x + 348.0F, text_y, 220.0F, 20.0F},
            "/",
            c.text_secondary,
            jtui::TextAlignment::Leading,
            14.0F);

        // Reserve right-edge space for both hover icons (edit + delete) so
        // the user column doesn't end up underneath them when hovered.
        const float user_x = f.x + 568.0F;
        const float icons_left = f.x + f.width - kDeleteIconSize - kEditIconSize
                                  - kIconGap - 16.0F;
        const float user_w = (icons_left > user_x + 80.0F)
                                 ? (icons_left - user_x)
                                 : 200.0F;
        ctx.draw_text(
            jtui::RectF{user_x, text_y, user_w, 20.0F},
            conn_.user,
            c.text_secondary,
            jtui::TextAlignment::Leading,
            14.0F);

        // Hover-only icons. Edit (✎) on the left, delete (×) on the right.
        // Both share the hover-bg + grey stroke style so they read as
        // matched row actions.
        if (hovered()) {
            const jtui::RectF er = edit_rect();
            ctx.fill_rounded_rect(er, c.field_bg_hover, 4.0F);
            ctx.draw_text(
                er, "\xe2\x9c\x8e",  // U+270E ✎
                c.text_secondary,
                jtui::TextAlignment::Center,
                15.0F);

            const jtui::RectF dr = delete_rect();
            ctx.fill_rounded_rect(dr, c.field_bg_hover, 4.0F);
            const float pad = 5.0F;
            const jtui::Color stroke = c.text_secondary;
            ctx.line(
                jtui::PointF{dr.x + pad,           dr.y + pad},
                jtui::PointF{dr.x + dr.width - pad, dr.y + dr.height - pad},
                stroke, 1.6F);
            ctx.line(
                jtui::PointF{dr.x + dr.width - pad, dr.y + pad},
                jtui::PointF{dr.x + pad,           dr.y + dr.height - pad},
                stroke, 1.6F);
        }
    }

private:
    // 弹连接行右键菜单。conn 完整捕获进各 lambda(Connection 是值类型,
    // 复制成本低),避开 §3.11 widget rebuild 后 this 失效的坑。
    void open_context_menu_(jtui::PointF pos) {
        Connection conn = conn_;  // 快照,菜单 lambda 各自捕获

        std::vector<MenuItem> items;
        items.push_back(MenuItem{tr("connmenu.open"), {},
            [conn]() { OpenedSessions::open_or_focus(conn); },
            true, false});
        items.push_back(MenuItem{tr("connmenu.edit"), {},
            [conn]() { NewConnectionDialogState::open_for_edit(conn); },
            true, false});
        items.push_back(MenuItem{tr("connmenu.duplicate"), {},
            [conn]() {
                Connection dup = conn;
                dup.id.clear();  // ConnectionStore::add 会重新生成 id
                dup.name += tr("connmenu.duplicate_suffix");
                ConnectionStore::add(std::move(dup));
            },
            true, false});
        items.push_back(MenuItem{{}, {}, {}, true, true});  // separator
        // 删除走 ConfirmDialog — 右键菜单是主路径,需要二次确认避免误操作。
        // hover X 图标保留为快捷路径(单击直接删,跟历史行为一致)。
        items.push_back(MenuItem{tr("connmenu.delete"), {},
            [conn]() {
                ConfirmDialogState::open(
                    tr("dialog.delete.title"),
                    tr("dialog.delete.message_prefix") + conn.name
                        + tr("dialog.delete.message_suffix"),
                    tr("connmenu.delete"),
                    tr("dialog.cancel"),
                    /*dangerous=*/true,
                    [id = conn.id]() { ConnectionStore::remove(id); });
            },
            true, false});

        ContextMenuState::open(pos, std::move(items));
    }

    [[nodiscard]] jtui::RectF delete_rect() const noexcept {
        const jtui::RectF f = frame();
        const float x = f.x + f.width - kDeleteIconSize - 8.0F;
        const float y = f.y + (f.height - kDeleteIconSize) * 0.5F;
        return jtui::RectF{x, y, kDeleteIconSize, kDeleteIconSize};
    }

    [[nodiscard]] jtui::RectF edit_rect() const noexcept {
        const jtui::RectF f = frame();
        const float x = f.x + f.width - kDeleteIconSize - 8.0F
                        - kEditIconSize - kIconGap;
        const float y = f.y + (f.height - kEditIconSize) * 0.5F;
        return jtui::RectF{x, y, kEditIconSize, kEditIconSize};
    }

    Connection conn_;
    static constexpr float kDeleteIconSize = 22.0F;
    static constexpr float kEditIconSize   = 22.0F;
    static constexpr float kIconGap         = 4.0F;
    // mutable because on_click is non-const but Widget API treats clicks as
    // event handlers; tracking inter-click timing here avoids a global click
    // tracker.
    mutable std::int64_t last_click_ms_{0};
    static constexpr std::int64_t kDoubleClickWindowMs = 400;
};

}  // namespace jtcli
