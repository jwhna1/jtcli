#pragma once

// Failed 状态下的终端占位 widget — 替代原本走 jtui::RealtimeCanvas 的
// 纯绘制 placeholder。本 widget 接受键盘焦点,Enter 触发 OpenedSessions::
// reconnect_active() 在当前 tab 位置重建 Session 重新发起连接。
//
// Author: 曾能混 <jwhna1@gmail.com>
//
// 流程:断线 (Failed 状态) → main_window.build_terminal_pane 渲染此 widget
// → 用户看到上半错误信息 + 下半"按 Enter 重连" → 按 Enter → OpenedSessions
// 销毁旧 Session + new Session → 新 Session 走 do_real_connect → 状态切
// Connecting → 主窗 rebuild → build_terminal_pane 切回 RealtimeCanvas
// (Connecting 占位) → handshake OK → 切 Connected → 渲染 TerminalView。
//
// 焦点问题:Window::set_content rebuild 会清 focused_widget(参考 §3.13),
// 用户从 Connected 切到 Failed 时如果是终端先有焦点,新 placeholder 不会
// 自动拿焦点。main_window 在 mount 这个 widget 后需要 app.post 一个
// refocus 调 Window::set_focused_widget(this)。否则用户得先 click 才能
// Enter 重连,不友好。

#include <cstdint>
#include <string>
#include <utility>

#include "app/i18n.hpp"
#include "app/opened_sessions.hpp"
#include "jtui/jtui.hpp"

namespace jtcli {

class ReconnectPlaceholder : public jtui::Widget {
public:
    explicit ReconnectPlaceholder(std::string error_message)
        : error_message_{std::move(error_message)} {}

    [[nodiscard]] std::string_view type_name() const noexcept override {
        return "ReconnectPlaceholder";
    }

    [[nodiscard]] bool accepts_focus() const noexcept override { return true; }

    bool on_event(jtui::Event& ev) override {
        jtui::EventBase& base = jtui::event_base(ev);
        if (auto* key = std::get_if<jtui::KeyEvent>(&ev)) {
            if (key->kind == jtui::EventKind::KeyDown
                && (base.phase == jtui::EventPhase::Target
                    || base.phase == jtui::EventPhase::Bubble)) {
                // VK_RETURN = 0x0D。空格 (0x20) 同样触发 — 跟浏览器
                // button 习惯一致,方便用户随手按。
                if (key->key_code == 0x0D || key->key_code == 0x20) {
                    OpenedSessions::reconnect_active();
                    base.handled = true;
                    return true;
                }
            }
        }
        return jtui::Widget::on_event(ev);
    }

    // 点击占位区域也能触发重连 — 兜底鼠标用户(虽然主入口仍是 Enter)。
    // 但顺便接住"focus 拿不到键盘"的回退路径:click 后 widget 拿焦点,
    // 再 Enter 也能走。
    void on_click(jtui::PointF /*p*/) override {
        OpenedSessions::reconnect_active();
    }

    void paint(jtui::PaintContext& ctx) const override {
        const auto& c = jtui::theme::colors();
        const jtui::RectF f = frame();
        // 背景 — 跟原 RealtimeCanvas 占位风格保持一致(圆角 bg_base)。
        ctx.fill_rounded_rect(f, c.bg_base, 8.0F);

        // 居中两段文字:错误信息(secondary)+ 加粗 accent 重连提示。
        const float msg_w = f.width * 0.80F;
        const float msg_h = f.height * 0.60F;
        const float msg_x = f.x + (f.width - msg_w) * 0.5F;
        const float msg_y = f.y + (f.height - msg_h) * 0.5F;

        // 第一行:连接已断开
        const std::string header = tr("session.disconnected");
        ctx.draw_text(
            jtui::RectF{msg_x, msg_y, msg_w, 24.0F},
            header,
            jtui::theme::color_for(jtui::theme::Tone::Danger),
            jtui::TextAlignment::Center, 15.0F, /*bold=*/true);

        // 第二行 (可多行):具体错误信息
        if (!error_message_.empty()) {
            ctx.draw_text(
                jtui::RectF{msg_x, msg_y + 30.0F, msg_w, msg_h - 90.0F},
                error_message_,
                c.text_muted,
                jtui::TextAlignment::Center, 13.0F);
        }

        // 底部:按 Enter 重连 — accent 色加粗,视觉吸睛。
        ctx.draw_text(
            jtui::RectF{msg_x, msg_y + msg_h - 32.0F, msg_w, 24.0F},
            tr("session.press_enter_reconnect"),
            jtui::theme::color_for(jtui::theme::Tone::Accent),
            jtui::TextAlignment::Center, 14.0F, /*bold=*/true);
    }

private:
    std::string error_message_;
};

}  // namespace jtcli
