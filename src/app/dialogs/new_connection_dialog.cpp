#include "app/dialogs/new_connection_dialog.hpp"

#include <array>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "app/connection_store.hpp"
#include "app/i18n.hpp"
#include "app/native/file_picker.hpp"
#include "app/opened_sessions.hpp"
#include "app/proxy_edit_dialog_state.hpp"
#include "app/proxy_store.hpp"
#include "jtui/jtui.hpp"

namespace jtcli {

namespace {

// ---------- State ----------
bool g_open{false};
std::optional<Connection> g_editing{};
jtui::Signal<> g_signal{};

NewConnectionDialogState::Section g_section{NewConnectionDialogState::Section::Ssh};
std::string g_staged_proxy_id{};

// Scrim widget: 整窗半透明遮罩 + 拦截点击,跟原版同款。
class Scrim : public jtui::Widget {
public:
    [[nodiscard]] std::string_view type_name() const noexcept override {
        return "Scrim";
    }
    void paint(jtui::PaintContext& ctx) const override {
        ctx.fill_rect(frame(), jtui::theme::colors().bg_overlay);
    }
    void on_click(jtui::PointF) override {}
};

// 左侧 section list 一项。自绘:active 时左侧 3px accent 竖条 + raised 底色,
// inactive 透明 + hover 时 field_bg_hover。设计跟 SessionTab Windows Terminal
// 风格统一,不引入"蓝紫渐变"。
class SectionListItem : public jtui::Widget {
public:
    SectionListItem(std::string label, std::function<void()> on_click)
        : label_{std::move(label)}, on_click_{std::move(on_click)} {}

    [[nodiscard]] std::string_view type_name() const noexcept override {
        return "SectionListItem";
    }

    void set_active(bool active) {
        if (active_ == active) return;
        active_ = active;
        mark_dirty(jtui::DirtyFlags::Paint);
    }

    void on_click(jtui::PointF) override {
        if (on_click_) on_click_();
    }

    void paint(jtui::PaintContext& ctx) const override {
        const auto& c = jtui::theme::colors();
        const jtui::RectF f = frame();

        if (active_) {
            ctx.fill_rounded_rect(f, c.bg_raised, 4.0F);
            // 左侧 3px accent 竖条
            ctx.fill_rect(
                jtui::RectF{f.x, f.y + 4.0F, 3.0F, f.height - 8.0F},
                jtui::theme::color_for(jtui::theme::Tone::Accent));
        } else if (hovered()) {
            ctx.fill_rounded_rect(f, c.field_bg_hover, 4.0F);
        }

        ctx.draw_text(
            jtui::RectF{f.x + 14.0F, f.y, f.width - 18.0F, f.height},
            label_,
            active_ ? c.text_primary : c.text_secondary,
            jtui::TextAlignment::Leading,
            13.5F,
            /*bold=*/active_);
    }

private:
    std::string label_;
    std::function<void()> on_click_;
    bool active_ {false};
};

// ---------- Layout constants ----------
constexpr float kCardWidth   = 800.0F;
constexpr float kCardHeight  = 600.0F;
constexpr float kPad         = 24.0F;
constexpr float kTitleH      = 28.0F;
constexpr float kSidebarW    = 160.0F;
constexpr float kSidebarPad  = 12.0F;
constexpr float kSidebarItemH = 36.0F;
constexpr float kSidebarItemGap = 4.0F;
constexpr float kBtnAreaH    = 60.0F;   // 底部按钮区(含 padding)

// 右侧 panel 区域 inner padding。注意是相对 panel 容器的绝对 offset。
constexpr float kPanelPad    = 24.0F;
constexpr float kLabelW      = 80.0F;
constexpr float kRowHeight   = 36.0F;
constexpr float kRowGap      = 8.0F;
constexpr float kSectionGap  = 16.0F;

std::unique_ptr<jtui::Text> make_label(
    std::string content, jtui::RectF f,
    jtui::TextStylePreset preset = jtui::TextStylePreset::Caption,
    jtui::TextRole role = jtui::TextRole::Secondary) {
    auto t = std::make_unique<jtui::Text>();
    t->set_preset(preset);
    t->set_role(role);
    t->set_content(std::move(content));
    t->set_frame(f);
    return t;
}

int parse_port(const std::string& s, int fallback = 22) {
    int v = 0;
    bool any = false;
    for (char ch : s) {
        if (ch >= '0' && ch <= '9') {
            v = v * 10 + (ch - '0');
            any = true;
            if (v > 65535) return fallback;
        } else if (ch != ' ' && ch != '\t') {
            return fallback;
        }
    }
    return any ? v : fallback;
}

// ProxyTable widget — paint 时实时读 ProxyStore::all(),展示 (radio /
// 名称 / 类型 / 主机 / 端口)。首行固定 "不使用代理"。点击行切换
// staged_proxy_id (空串 = 首行)。
class ProxyTable : public jtui::Widget {
public:
    [[nodiscard]] std::string_view type_name() const noexcept override {
        return "ProxyTable";
    }

    [[nodiscard]] const std::string& selected_id() const noexcept {
        return NewConnectionDialogState::staged_proxy_id();
    }

    void on_click(jtui::PointF p) override {
        const int row = hit_row_(p);
        if (row < 0) return;
        if (row == 0) {
            NewConnectionDialogState::set_staged_proxy_id("");
        } else {
            const auto& list = ProxyStore::all();
            const auto idx = static_cast<std::size_t>(row - 1);
            if (idx < list.size()) {
                NewConnectionDialogState::set_staged_proxy_id(list[idx].id);
            }
        }
        mark_dirty(jtui::DirtyFlags::Paint);
    }

    void paint(jtui::PaintContext& ctx) const override {
        const auto& c = jtui::theme::colors();
        const jtui::RectF f = frame();

        // 背景 + 边框
        ctx.fill_rounded_rect(f, c.bg_surface, 4.0F);
        ctx.stroke_rounded_rect(f, c.border, 4.0F, 1.0F);

        // Header
        const float header_h = 28.0F;
        ctx.fill_rect(
            jtui::RectF{f.x + 1.0F, f.y + 1.0F, f.width - 2.0F, header_h - 1.0F},
            c.bg_raised);
        // Header 下分隔线
        ctx.fill_rect(
            jtui::RectF{f.x, f.y + header_h, f.width, 1.0F}, c.border);

        const auto cols = col_xs_();
        const char* headers[] = {"proxy.col.current", "proxy.col.name",
                                  "proxy.col.type",
                                  "proxy.col.host", "proxy.col.port"};
        for (int i = 0; i < 5; ++i) {
            ctx.draw_text(
                jtui::RectF{f.x + cols[i] + 8.0F, f.y, cols[i + 1] - cols[i] - 8.0F, header_h},
                tr(headers[i]),
                c.text_secondary,
                jtui::TextAlignment::Leading, 12.0F, /*bold=*/true);
        }

        // 数据行
        const float row_h = 26.0F;
        float y = f.y + header_h;
        const auto& list = ProxyStore::all();

        // 首行 "不使用代理"
        paint_row_(ctx, jtui::RectF{f.x, y, f.width, row_h},
                    "", tr("proxy.no_proxy"), "", "", "",
                    selected_id().empty());
        y += row_h;
        for (const auto& p : list) {
            if (y + row_h > f.y + f.height) break;
            const char* type_str = (p.type == ProxyType::Socks5) ? "SOCKS5"
                                                                 : "HTTP CONNECT";
            paint_row_(ctx, jtui::RectF{f.x, y, f.width, row_h},
                        p.id, p.name, type_str, p.host, std::to_string(p.port),
                        selected_id() == p.id);
            y += row_h;
        }
    }

private:
    [[nodiscard]] std::array<float, 6> col_xs_() const noexcept {
        // current(60) | name(140) | type(110) | host(剩余) | port(70)
        const float w = frame().width;
        const float current_w = 60.0F;
        const float name_w    = 140.0F;
        const float type_w    = 110.0F;
        const float port_w    = 70.0F;
        const float host_w = std::max(80.0F, w - current_w - name_w - type_w - port_w);
        std::array<float, 6> xs{};
        xs[0] = 0.0F;
        xs[1] = xs[0] + current_w;
        xs[2] = xs[1] + name_w;
        xs[3] = xs[2] + type_w;
        xs[4] = xs[3] + host_w;
        xs[5] = xs[4] + port_w;
        return xs;
    }

    void paint_row_(jtui::PaintContext& ctx, const jtui::RectF& row,
                     const std::string& /*id*/,
                     const std::string& name, const std::string& type,
                     const std::string& host, const std::string& port,
                     bool selected) const {
        const auto& c = jtui::theme::colors();
        if (selected) {
            // 行高亮 — 用 field_bg_hover 浅底,不引入新色
            ctx.fill_rect(row, c.field_bg_hover);
        }

        const auto cols = col_xs_();

        // current 列:画 checkbox-like 方框 + 勾。selected 时画对勾,未选画空框
        const float box = 14.0F;
        const float box_x = row.x + cols[0] + (cols[1] - cols[0] - box) * 0.5F;
        const float box_y = row.y + (row.height - box) * 0.5F;
        ctx.stroke_rounded_rect(
            jtui::RectF{box_x, box_y, box, box}, c.border, 3.0F, 1.0F);
        if (selected) {
            ctx.fill_rounded_rect(
                jtui::RectF{box_x + 2.0F, box_y + 2.0F, box - 4.0F, box - 4.0F},
                jtui::theme::color_for(jtui::theme::Tone::Accent), 2.0F);
        }

        // 其它 4 列文本
        const struct { float x; float w; const std::string& text; } cells[] = {
            {cols[1], cols[2] - cols[1], name},
            {cols[2], cols[3] - cols[2], type},
            {cols[3], cols[4] - cols[3], host},
            {cols[4], cols[5] - cols[4], port},
        };
        for (const auto& cell : cells) {
            ctx.draw_text(
                jtui::RectF{row.x + cell.x + 8.0F, row.y,
                             cell.w - 8.0F, row.height},
                cell.text, c.text_primary,
                jtui::TextAlignment::Leading, 12.5F);
        }
    }

    // 返回点击命中的行号:0 = "不使用代理" 行,1..N = ProxyStore::all 第 N-1
    // 项,-1 = 命中 header 或越界。
    [[nodiscard]] int hit_row_(jtui::PointF p) const noexcept {
        const jtui::RectF f = frame();
        if (!f.contains(p)) return -1;
        constexpr float header_h = 28.0F;
        constexpr float row_h = 26.0F;
        const float dy = p.y - f.y - header_h;
        if (dy < 0.0F) return -1;
        const int row = static_cast<int>(dy / row_h);
        const int max_row = 1 + static_cast<int>(ProxyStore::all().size());
        if (row >= max_row) return -1;
        return row;
    }
};

// ============================================================
// SSH 连接 panel — 原 General + Auth section 内容,挂在 panel 容器内
// ============================================================
struct SshPanelHandles {
    jtui::TextInput* name {nullptr};
    jtui::TextInput* host {nullptr};
    jtui::TextInput* port {nullptr};
    jtui::TextInput* notes {nullptr};
    jtui::TextInput* user {nullptr};
    jtui::TextInput* password {nullptr};
    jtui::TextInput* key {nullptr};
    jtui::Dropdown*  method {nullptr};
};

SshPanelHandles build_ssh_panel(jtui::Panel& panel,
                                  const std::optional<Connection>& editing) {
    SshPanelHandles h{};
    const jtui::RectF f = panel.frame();
    const float left = f.x + kPanelPad;
    const float input_x = left + kLabelW + 8.0F;
    const float input_w = f.width - kPanelPad * 2.0F - kLabelW - 8.0F;
    float y = f.y + kPanelPad;

    auto add_section_heading = [&](std::string_view key) {
        auto t = make_label(tr(key),
            jtui::RectF{left, y, f.width - kPanelPad * 2.0F, 18.0F},
            jtui::TextStylePreset::Body, jtui::TextRole::Primary);
        panel.append_child(std::move(t));
        y += 22.0F + kRowGap;
    };

    auto add_text_row = [&](std::string_view label_key,
                             std::string_view placeholder_key = {},
                             bool password = false) -> jtui::TextInput* {
        panel.append_child(make_label(tr(label_key),
            jtui::RectF{left, y + 9.0F, kLabelW, 20.0F}));
        auto input = std::make_unique<jtui::TextInput>();
        input->set_password(password);
        if (!placeholder_key.empty()) {
            input->set_placeholder(tr(placeholder_key));
        }
        input->set_frame(jtui::RectF{input_x, y, input_w, kRowHeight});
        auto* ptr = input.get();
        panel.append_child(std::move(input));
        y += kRowHeight + kRowGap;
        return ptr;
    };

    // ---------- General section ----------
    add_section_heading("dialog.section.general");
    h.name  = add_text_row("dialog.new_connection.name",
                           "dialog.new_connection.name.ph");
    h.host  = add_text_row("dialog.new_connection.host",
                           "dialog.new_connection.host.ph");
    h.port  = add_text_row("dialog.new_connection.port");
    h.notes = add_text_row("dialog.new_connection.notes",
                            "dialog.new_connection.notes.ph");

    if (editing.has_value()) {
        const auto& e = *editing;
        h.name->set_text(e.name);
        h.host->set_text(e.host);
        h.port->set_text(std::to_string(e.port));
        h.notes->set_text(e.notes);
    } else {
        h.port->set_text("22");
    }

    // ---------- Auth section ----------
    y += kSectionGap - kRowGap;
    add_section_heading("dialog.section.auth");

    // Reserve method row but defer dropdown append to last (open-state z-order)
    const float method_label_y = y + 9.0F;
    const float method_dd_x    = input_x;
    const float method_dd_y    = y;
    y += kRowHeight + kRowGap;

    h.user     = add_text_row("dialog.new_connection.user",
                                "dialog.new_connection.user.ph");
    h.password = add_text_row("dialog.new_connection.password",
                                "dialog.new_connection.password.ph",
                                /*password=*/true);
    if (editing.has_value()) {
        h.user->set_text(editing->user);
        h.password->set_text(editing->password);
    }

    // 私钥 row + Browse button
    constexpr float kBrowseBtnW = 72.0F;
    const float key_input_w = input_w - kBrowseBtnW - 6.0F;
    const float key_row_y   = y;
    panel.append_child(make_label(tr("dialog.new_connection.private_key"),
        jtui::RectF{left, key_row_y + 9.0F, kLabelW, 20.0F}));

    auto key_input = std::make_unique<jtui::TextInput>();
    key_input->set_placeholder(tr("dialog.new_connection.private_key.ph"));
    key_input->set_frame(
        jtui::RectF{input_x, key_row_y, key_input_w, kRowHeight});
    auto* key_in_ptr = key_input.get();
    if (editing.has_value()) {
        key_in_ptr->set_text(editing->private_key);
    }
    panel.append_child(std::move(key_input));
    h.key = key_in_ptr;

    auto browse = std::make_unique<jtui::Button>(tr("dialog.browse"));
    browse->set_variant(jtui::ButtonVariant::Outlined);
    browse->set_size(jtui::ButtonSize::Small);
    browse->set_frame(jtui::RectF{
        input_x + key_input_w + 6.0F, key_row_y + 4.0F,
        kBrowseBtnW, kRowHeight - 8.0F});
    browse->on_clicked().connect([key_in_ptr]() {
        std::string path = pick_file_open();
        if (!path.empty()) {
            key_in_ptr->set_text(std::move(path));
        }
    });
    panel.append_child(std::move(browse));

    // Method label
    panel.append_child(make_label(tr("dialog.new_connection.auth_method"),
        jtui::RectF{left, method_label_y, kLabelW, 20.0F}));

    // Method dropdown — 最后 append, 让 open-state panel 在 z-order 顶部
    auto method_dd = std::make_unique<jtui::Dropdown>();
    method_dd->set_items({tr("dialog.auth.password"),
                            tr("dialog.auth.publickey"),
                            tr("dialog.auth.keyboard")});
    std::size_t default_idx = 0;
    if (editing.has_value()) {
        switch (editing->auth) {
        case AuthMethod::PublicKey:           default_idx = 1U; break;
        case AuthMethod::KeyboardInteractive: default_idx = 2U; break;
        case AuthMethod::Password:            default_idx = 0U; break;
        }
    }
    method_dd->set_selected_index(default_idx);
    method_dd->set_frame(jtui::RectF{method_dd_x, method_dd_y,
                                       input_w, kRowHeight});
    h.method = method_dd.get();
    panel.append_child(std::move(method_dd));

    return h;
}

// ============================================================
// 代理服务器 panel
// ============================================================
void build_proxy_panel(jtui::Panel& panel) {
    const jtui::RectF f = panel.frame();
    const float left = f.x + kPanelPad;
    const float content_w = f.width - kPanelPad * 2.0F;
    float y = f.y + kPanelPad;

    // 标题
    panel.append_child(make_label(tr("dialog.proxy.choose"),
        jtui::RectF{left, y, content_w, 22.0F},
        jtui::TextStylePreset::Body, jtui::TextRole::Primary));
    y += 28.0F;

    // 代理表格
    const float table_h = 240.0F;
    auto table = std::make_unique<ProxyTable>();
    table->set_frame(jtui::RectF{left, y, content_w, table_h});
    panel.append_child(std::move(table));
    y += table_h + 12.0F;

    // 三个按钮: 新建 / 编辑 / 删除
    constexpr float kBtnH = 30.0F;
    constexpr float kBtnW = 88.0F;
    constexpr float kBtnGap = 8.0F;

    auto btn_new = std::make_unique<jtui::Button>(tr("dialog.proxy.new"));
    btn_new->set_variant(jtui::ButtonVariant::Filled);
    btn_new->set_size(jtui::ButtonSize::Small);
    btn_new->set_frame(jtui::RectF{left, y, kBtnW, kBtnH});
    btn_new->on_clicked().connect([]() {
        ProxyEditDialogState::open();
    });
    panel.append_child(std::move(btn_new));

    auto btn_edit = std::make_unique<jtui::Button>(tr("dialog.proxy.edit"));
    btn_edit->set_variant(jtui::ButtonVariant::Outlined);
    btn_edit->set_size(jtui::ButtonSize::Small);
    btn_edit->set_frame(jtui::RectF{left + (kBtnW + kBtnGap), y, kBtnW, kBtnH});
    btn_edit->on_clicked().connect([]() {
        const auto& id = NewConnectionDialogState::staged_proxy_id();
        if (id.empty()) return;  // 首行 "不使用代理" 不可编辑
        ProxyEditDialogState::open_for_edit(id);
    });
    panel.append_child(std::move(btn_edit));

    auto btn_del = std::make_unique<jtui::Button>(tr("dialog.proxy.delete"));
    btn_del->set_variant(jtui::ButtonVariant::Outlined);
    btn_del->set_size(jtui::ButtonSize::Small);
    btn_del->set_frame(jtui::RectF{left + (kBtnW + kBtnGap) * 2.0F, y, kBtnW, kBtnH});
    btn_del->on_clicked().connect([]() {
        const auto& id = NewConnectionDialogState::staged_proxy_id();
        if (id.empty()) return;
        ProxyStore::remove(id);
        // 删除后 staged_proxy_id 仍指向已删 id, ProxyTable paint 时该项不在
        // 列表里, 视觉上等价 "不使用代理"。手动清掉 staged 更明确语义。
        NewConnectionDialogState::set_staged_proxy_id("");
    });
    panel.append_child(std::move(btn_del));
    y += kBtnH + 12.0F;

    // 底部提示
    panel.append_child(make_label(tr("dialog.proxy.hint"),
        jtui::RectF{left, y, content_w, 20.0F},
        jtui::TextStylePreset::Caption, jtui::TextRole::Secondary));
}

// ============================================================
// 终端 / 隧道 panel placeholder
// ============================================================
void build_placeholder_panel(jtui::Panel& panel, std::string_view text_key) {
    const jtui::RectF f = panel.frame();
    auto text = make_label(tr(text_key),
        jtui::RectF{f.x + kPanelPad, f.y + kPanelPad,
                     f.width - kPanelPad * 2.0F, 22.0F},
        jtui::TextStylePreset::Body, jtui::TextRole::Secondary);
    panel.append_child(std::move(text));
}

}  // namespace

// ---------- State impl ----------

bool NewConnectionDialogState::is_open() noexcept { return g_open; }

bool NewConnectionDialogState::is_editing() noexcept {
    return g_editing.has_value();
}

const std::optional<Connection>& NewConnectionDialogState::editing() noexcept {
    return g_editing;
}

void NewConnectionDialogState::open() {
    g_editing.reset();
    g_staged_proxy_id.clear();
    g_section = Section::Ssh;
    if (g_open) {
        g_signal.emit();
        return;
    }
    g_open = true;
    g_signal.emit();
}

void NewConnectionDialogState::open_for_edit(Connection existing) {
    g_staged_proxy_id = existing.proxy_id;
    g_editing = std::move(existing);
    g_section = Section::Ssh;
    if (g_open) {
        g_signal.emit();
        return;
    }
    g_open = true;
    g_signal.emit();
}

void NewConnectionDialogState::close() {
    if (!g_open && !g_editing.has_value()) return;
    g_open = false;
    g_editing.reset();
    g_staged_proxy_id.clear();
    g_section = Section::Ssh;
    g_signal.emit();
}

NewConnectionDialogState::Section
NewConnectionDialogState::selected_section() noexcept {
    return g_section;
}

void NewConnectionDialogState::set_selected_section(Section s) noexcept {
    g_section = s;
    // 不 emit signal — panel 切换走 widget set_visible,见 dialog cpp 顶注。
}

const std::string& NewConnectionDialogState::staged_proxy_id() noexcept {
    return g_staged_proxy_id;
}

void NewConnectionDialogState::set_staged_proxy_id(std::string id) noexcept {
    g_staged_proxy_id = std::move(id);
}

jtui::Signal<>& NewConnectionDialogState::on_changed() noexcept { return g_signal; }

// ---------- Modal append ----------

void append_new_connection_modal(jtui::Panel& root, float win_w, float win_h) {
    if (!g_open) return;

    // 1) Scrim
    auto scrim = std::make_unique<Scrim>();
    scrim->set_frame(jtui::RectF{0.0F, 0.0F, win_w, win_h});
    root.append_child(std::move(scrim));

    // 2) Card 居中
    const float card_x = (win_w - kCardWidth) * 0.5F;
    const float card_y = (win_h - kCardHeight) * 0.5F;

    auto card = std::make_unique<jtui::Panel>();
    card->set_role(jtui::PanelRole::Raised);
    card->set_frame(jtui::RectF{card_x, card_y, kCardWidth, kCardHeight});
    root.append_child(std::move(card));

    // 3) Title
    auto title = std::make_unique<jtui::Text>();
    title->set_preset(jtui::TextStylePreset::Heading);
    title->set_content(g_editing.has_value()
                          ? tr("dialog.edit_connection.title")
                          : tr("dialog.new_connection.title"));
    title->set_frame(jtui::RectF{
        card_x + kPad, card_y + kPad, kCardWidth - 2.0F * kPad, kTitleH});
    root.append_child(std::move(title));

    // 4) 左侧 section list — 4 个自绘 item
    const float side_x = card_x;
    const float side_y = card_y + kPad + kTitleH + kSectionGap;
    const float panel_y = side_y;
    const float panel_h =
        kCardHeight - (panel_y - card_y) - kBtnAreaH - kPad;
    const float panel_x = card_x + kSidebarW;
    const float panel_w = kCardWidth - kSidebarW - kPad;

    // 4 个右侧 panel 容器 — 先构造,把指针存起来给 SectionListItem click 用
    auto make_panel = [&](NewConnectionDialogState::Section s) {
        auto p = std::make_unique<jtui::Panel>();
        p->set_role(jtui::PanelRole::Surface);
        p->set_frame(jtui::RectF{panel_x, panel_y, panel_w, panel_h});
        p->set_visible(s == g_section);
        return p;
    };

    auto panel_ssh_owned      = make_panel(NewConnectionDialogState::Section::Ssh);
    auto panel_terminal_owned = make_panel(NewConnectionDialogState::Section::Terminal);
    auto panel_proxy_owned    = make_panel(NewConnectionDialogState::Section::Proxy);
    auto panel_tunnel_owned   = make_panel(NewConnectionDialogState::Section::Tunnel);
    auto* panel_ssh      = panel_ssh_owned.get();
    auto* panel_terminal = panel_terminal_owned.get();
    auto* panel_proxy    = panel_proxy_owned.get();
    auto* panel_tunnel   = panel_tunnel_owned.get();

    // Build 每个 panel 内容 (frame 已经设过,内部按 panel.frame() 计算坐标)
    SshPanelHandles ssh_h = build_ssh_panel(*panel_ssh, g_editing);
    build_placeholder_panel(*panel_terminal, "dialog.terminal.coming_soon");
    build_proxy_panel(*panel_proxy);
    build_placeholder_panel(*panel_tunnel, "dialog.tunnel.coming_soon");

    // 4 个 SectionListItem — 先构造,持有 panel 指针 + 互相切换
    struct ItemSlot {
        SectionListItem* item;
        NewConnectionDialogState::Section section;
    };
    auto items = std::make_shared<std::vector<ItemSlot>>();

    auto make_item = [&](std::string label, NewConnectionDialogState::Section s,
                          float y_off) {
        // lambda 必须 by-value capture `items` shared_ptr —— append_new_connection
        // _modal 返回后局部 items 析构,vector 也释放;只捕获 items_raw 裸指针
        // 会导致 click 时访问 dangling 内存 (2026-05-18 SEH 0xc0000005)。
        // shared_ptr by-value 让 vector 跟 lambda 同生命周期 (SectionListItem
        // 由 root 持有,lambda 是其成员)。
        auto item_owned = std::make_unique<SectionListItem>(
            std::move(label),
            [s, panel_ssh, panel_terminal, panel_proxy, panel_tunnel,
             items]() {
                NewConnectionDialogState::set_selected_section(s);
                panel_ssh->set_visible(s == NewConnectionDialogState::Section::Ssh);
                panel_terminal->set_visible(s == NewConnectionDialogState::Section::Terminal);
                panel_proxy->set_visible(s == NewConnectionDialogState::Section::Proxy);
                panel_tunnel->set_visible(s == NewConnectionDialogState::Section::Tunnel);
                for (const auto& it : *items) {
                    it.item->set_active(it.section == s);
                }
            });
        item_owned->set_frame(jtui::RectF{
            side_x + kSidebarPad, side_y + y_off,
            kSidebarW - kSidebarPad * 2.0F, kSidebarItemH});
        item_owned->set_active(s == g_section);
        auto* ptr = item_owned.get();
        root.append_child(std::move(item_owned));
        items->push_back({ptr, s});
    };

    make_item(tr("dialog.section.ssh"),      NewConnectionDialogState::Section::Ssh,      0.0F);
    make_item(tr("dialog.section.terminal"), NewConnectionDialogState::Section::Terminal,
              (kSidebarItemH + kSidebarItemGap) * 1.0F);
    make_item(tr("dialog.section.proxy"),    NewConnectionDialogState::Section::Proxy,
              (kSidebarItemH + kSidebarItemGap) * 2.0F);
    make_item(tr("dialog.section.tunnel"),   NewConnectionDialogState::Section::Tunnel,
              (kSidebarItemH + kSidebarItemGap) * 3.0F);

    // 把 4 个 panel append 到 root (在 section item 之后, dropdown open-state
    // 才能压住 item z-order;但 panel 顺序之间 ssh/terminal/proxy/tunnel 任意,
    // 因为同时只一个 visible)
    root.append_child(std::move(panel_ssh_owned));
    root.append_child(std::move(panel_terminal_owned));
    root.append_child(std::move(panel_proxy_owned));
    root.append_child(std::move(panel_tunnel_owned));

    // 5) 底部按钮
    constexpr float btn_h = 36.0F;
    constexpr float btn_w = 88.0F;
    constexpr float btn_gap = 12.0F;
    const float btn_y = card_y + kCardHeight - kPad - btn_h;
    const float confirm_x = card_x + kCardWidth - kPad - btn_w;
    const float cancel_x  = confirm_x - btn_gap - btn_w;

    auto cancel = std::make_unique<jtui::Button>(tr("dialog.cancel"));
    cancel->set_variant(jtui::ButtonVariant::Outlined);
    cancel->set_frame(jtui::RectF{cancel_x, btn_y, btn_w, btn_h});
    cancel->on_clicked().connect([]() {
        NewConnectionDialogState::close();
    });
    root.append_child(std::move(cancel));

    const std::string editing_id = g_editing.has_value() ? g_editing->id
                                                          : std::string{};
    auto confirm = std::make_unique<jtui::Button>(tr("dialog.confirm"));
    confirm->set_variant(jtui::ButtonVariant::Filled);
    confirm->set_frame(jtui::RectF{confirm_x, btn_y, btn_w, btn_h});
    confirm->on_clicked().connect(
        [ssh_h, editing_id]() {
            Connection c;
            c.name        = ssh_h.name->text();
            c.host        = ssh_h.host->text();
            c.port        = parse_port(ssh_h.port->text());
            c.notes       = ssh_h.notes->text();
            c.user        = ssh_h.user->text();
            c.password    = ssh_h.password->text();
            c.private_key = ssh_h.key->text();
            switch (ssh_h.method->selected_index()) {
            case 1U: c.auth = AuthMethod::PublicKey; break;
            case 2U: c.auth = AuthMethod::KeyboardInteractive; break;
            default: c.auth = AuthMethod::Password; break;
            }
            // 代理 staged 写入 connection
            c.proxy_id = NewConnectionDialogState::staged_proxy_id();

            if (c.host.empty()) return;
            if (c.name.empty()) c.name = c.host;

            if (!editing_id.empty()) {
                c.id = editing_id;
                ConnectionStore::update(std::move(c));
            } else {
                const std::string new_id = ConnectionStore::add(std::move(c));
                for (const auto& stored : ConnectionStore::all()) {
                    if (stored.id == new_id) {
                        OpenedSessions::open_or_focus(stored);
                        break;
                    }
                }
            }
            NewConnectionDialogState::close();
        });
    root.append_child(std::move(confirm));
}

}  // namespace jtcli
