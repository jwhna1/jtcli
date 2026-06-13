#include "app/widgets/proxy_edit_dialog.hpp"

#include <memory>
#include <string>
#include <utility>

#include "jtui/jtui.hpp"

namespace jtcli {

namespace {

constexpr float kCardW    = 420.0F;
constexpr float kCardH    = 380.0F;
constexpr float kPad      = 24.0F;
constexpr float kLabelW   = 76.0F;
constexpr float kRowH     = 32.0F;
constexpr float kRowGap   = 10.0F;

// scrim:整窗半透明遮罩 + 吃点击,防止用户点穿到下层 NewConnectionDialog
// (但 NewConnectionDialog 的字段值仍然完好,父对话框 widget 没被销毁,scrim
// 只是事件拦截器)
class ProxyEditScrim : public jtui::Widget {
public:
    [[nodiscard]] std::string_view type_name() const noexcept override {
        return "ProxyEditScrim";
    }
    void paint(jtui::PaintContext& ctx) const override {
        ctx.fill_rect(frame(), jtui::theme::colors().bg_overlay);
    }
    void on_click(jtui::PointF) override {
        // 点击 scrim = 取消, 等价于点弹窗右上 X 关闭按钮
        ProxyEditDialogState::close();
    }
};

// 关闭 X 按钮 widget — 标题栏右上小 X
class CloseXButton : public jtui::Widget {
public:
    [[nodiscard]] std::string_view type_name() const noexcept override {
        return "ProxyEditCloseX";
    }
    void on_click(jtui::PointF) override {
        ProxyEditDialogState::close();
    }
    void paint(jtui::PaintContext& ctx) const override {
        const auto& c = jtui::theme::colors();
        if (hovered()) {
            ctx.fill_rounded_rect(frame(), c.field_bg_hover, 4.0F);
        }
        ctx.draw_text(frame(), "x", c.text_secondary,
                       jtui::TextAlignment::Center, 16.0F);
    }
};

int parse_port(const std::string& s, int fallback) {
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

std::unique_ptr<jtui::Text> make_label(std::string content, jtui::RectF f) {
    auto t = std::make_unique<jtui::Text>();
    t->set_preset(jtui::TextStylePreset::Caption);
    t->set_role(jtui::TextRole::Secondary);
    t->set_content(std::move(content));
    t->set_frame(f);
    return t;
}

}  // namespace

void append_proxy_edit_modal(jtui::Panel& root, float win_w, float win_h) {
    if (!ProxyEditDialogState::is_open()) return;

    // 1) Scrim
    auto scrim = std::make_unique<ProxyEditScrim>();
    scrim->set_frame(jtui::RectF{0.0F, 0.0F, win_w, win_h});
    root.append_child(std::move(scrim));

    // 2) Card 居中(默认窗中);也可参考父 dialog 位置但截图就在父 dialog 上方
    // 偏右,简化为整窗居中。
    const float card_x = (win_w - kCardW) * 0.5F;
    const float card_y = (win_h - kCardH) * 0.5F;

    auto card = std::make_unique<jtui::Panel>();
    card->set_role(jtui::PanelRole::Raised);
    card->set_frame(jtui::RectF{card_x, card_y, kCardW, kCardH});
    root.append_child(std::move(card));

    // 取编辑目标(如果是编辑模式)
    const std::string& edit_id = ProxyEditDialogState::editing_id();
    const ProxyServer* edit_src = ProxyStore::find(edit_id);

    // 3) 标题 + 关闭 X
    auto title = std::make_unique<jtui::Text>();
    title->set_preset(jtui::TextStylePreset::Heading);
    title->set_content(edit_src != nullptr
                          ? tr("proxy.edit.title")
                          : tr("proxy.new.title"));
    title->set_frame(jtui::RectF{
        card_x + kPad, card_y + 18.0F, kCardW - kPad * 2.0F - 36.0F, 26.0F});
    root.append_child(std::move(title));

    auto close_x = std::make_unique<CloseXButton>();
    close_x->set_frame(jtui::RectF{
        card_x + kCardW - kPad - 24.0F, card_y + 16.0F, 28.0F, 28.0F});
    root.append_child(std::move(close_x));

    // 4) 6 行表单
    const float left = card_x + kPad;
    const float input_x = left + kLabelW + 8.0F;
    const float input_w = kCardW - kPad * 2.0F - kLabelW - 8.0F;
    float y = card_y + 56.0F;

    // 名称
    root.append_child(make_label(tr("proxy.field.name"),
        jtui::RectF{left, y + 7.0F, kLabelW, 20.0F}));
    auto name_owned = std::make_unique<jtui::TextInput>();
    name_owned->set_placeholder(tr("proxy.field.name.ph"));
    name_owned->set_frame(jtui::RectF{input_x, y, input_w, kRowH});
    if (edit_src != nullptr) name_owned->set_text(edit_src->name);
    auto* name_in = name_owned.get();
    root.append_child(std::move(name_owned));
    y += kRowH + kRowGap;

    // 类型 — 预留位置 (label),dropdown 最后 append 保 z-order
    const float type_label_y = y + 7.0F;
    const float type_dd_x    = input_x;
    const float type_dd_y    = y;
    y += kRowH + kRowGap;

    // 主机
    root.append_child(make_label(tr("proxy.field.host"),
        jtui::RectF{left, y + 7.0F, kLabelW, 20.0F}));
    auto host_owned = std::make_unique<jtui::TextInput>();
    host_owned->set_placeholder(tr("proxy.field.host.ph"));
    host_owned->set_frame(jtui::RectF{input_x, y, input_w, kRowH});
    if (edit_src != nullptr) host_owned->set_text(edit_src->host);
    auto* host_in = host_owned.get();
    root.append_child(std::move(host_owned));
    y += kRowH + kRowGap;

    // 端口
    root.append_child(make_label(tr("proxy.field.port"),
        jtui::RectF{left, y + 7.0F, kLabelW, 20.0F}));
    auto port_owned = std::make_unique<jtui::TextInput>();
    port_owned->set_frame(jtui::RectF{input_x, y, input_w, kRowH});
    if (edit_src != nullptr) {
        port_owned->set_text(std::to_string(edit_src->port));
    } else {
        port_owned->set_text("1080");  // SOCKS5 默认
    }
    auto* port_in = port_owned.get();
    root.append_child(std::move(port_owned));
    y += kRowH + kRowGap;

    // 用户名
    root.append_child(make_label(tr("proxy.field.user"),
        jtui::RectF{left, y + 7.0F, kLabelW, 20.0F}));
    auto user_owned = std::make_unique<jtui::TextInput>();
    user_owned->set_placeholder(tr("proxy.field.user.ph"));
    user_owned->set_frame(jtui::RectF{input_x, y, input_w, kRowH});
    if (edit_src != nullptr) user_owned->set_text(edit_src->user);
    auto* user_in = user_owned.get();
    root.append_child(std::move(user_owned));
    y += kRowH + kRowGap;

    // 密码
    root.append_child(make_label(tr("proxy.field.password"),
        jtui::RectF{left, y + 7.0F, kLabelW, 20.0F}));
    auto pass_owned = std::make_unique<jtui::TextInput>();
    pass_owned->set_password(true);
    pass_owned->set_placeholder(tr("proxy.field.password.ph"));
    pass_owned->set_frame(jtui::RectF{input_x, y, input_w, kRowH});
    if (edit_src != nullptr) pass_owned->set_text(edit_src->password);
    auto* pass_in = pass_owned.get();
    root.append_child(std::move(pass_owned));
    y += kRowH + kRowGap;

    // 5) 类型 label + dropdown — dropdown 最后 append 保 z-order
    root.append_child(make_label(tr("proxy.field.type"),
        jtui::RectF{left, type_label_y, kLabelW, 20.0F}));

    auto type_dd_owned = std::make_unique<jtui::Dropdown>();
    type_dd_owned->set_items({"SOCKS5", "HTTP CONNECT"});
    type_dd_owned->set_selected_index(
        (edit_src != nullptr && edit_src->type == ProxyType::HttpConnect)
            ? 1U : 0U);
    type_dd_owned->set_frame(jtui::RectF{type_dd_x, type_dd_y, input_w, kRowH});
    auto* type_dd = type_dd_owned.get();
    // dropdown append 推迟到所有后续 widget 之后

    // 6) 确定 / 取消 按钮
    constexpr float btn_h = 32.0F;
    constexpr float btn_w = 82.0F;
    constexpr float btn_gap = 10.0F;
    const float btn_y = card_y + kCardH - kPad - btn_h;
    const float confirm_x = card_x + kCardW - kPad - btn_w;
    const float cancel_x  = confirm_x - btn_gap - btn_w;

    auto confirm_fn = [name_in, type_dd, host_in, port_in, user_in, pass_in,
                       edit_id]() {
        ProxyServer p;
        p.name = name_in->text();
        if (p.name.empty()) p.name = host_in->text();
        p.type = (type_dd->selected_index() == 1U)
                     ? ProxyType::HttpConnect : ProxyType::Socks5;
        p.host = host_in->text();
        p.port = parse_port(port_in->text(),
                             p.type == ProxyType::HttpConnect ? 8080 : 1080);
        p.user = user_in->text();
        p.password = pass_in->text();

        if (p.host.empty()) return;  // host 必填,空则忽略 (保持 dialog 开)

        if (!edit_id.empty()) {
            p.id = edit_id;
            ProxyStore::update(std::move(p));
        } else {
            ProxyStore::add(std::move(p));
        }
        ProxyEditDialogState::close();
    };

    auto cancel = std::make_unique<jtui::Button>(tr("dialog.cancel"));
    cancel->set_variant(jtui::ButtonVariant::Outlined);
    cancel->set_frame(jtui::RectF{cancel_x, btn_y, btn_w, btn_h});
    cancel->on_clicked().connect([]() { ProxyEditDialogState::close(); });
    root.append_child(std::move(cancel));

    auto confirm = std::make_unique<jtui::Button>(tr("dialog.confirm"));
    confirm->set_variant(jtui::ButtonVariant::Filled);
    confirm->set_frame(jtui::RectF{confirm_x, btn_y, btn_w, btn_h});
    confirm->on_clicked().connect(confirm_fn);
    root.append_child(std::move(confirm));

    // Esc 关闭走 jtui::TextInput 焦点 widget 的默认 Esc 行为 — 父
    // NewConnectionDialog 同款机制 (那边也没显式 Esc handler)。Enter 触发
    // confirm 暂不支持 (TextInput 自己消费 Enter 当行内换行/确认),用户点
    // 「确定」按钮提交即可。
    (void)confirm_fn;

    // Dropdown 最后 append,open-state panel 压最顶
    root.append_child(std::move(type_dd_owned));
}

}  // namespace jtcli
