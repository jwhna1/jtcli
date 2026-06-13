#pragma once

#include <cstdint>
#include <string>
#include <utility>

#include "app/i18n.hpp"
#include "app/terminal_find_state.hpp"
#include "jtui/jtui.hpp"

namespace jtcli {

// Floating find bar — sits in the upper-right of the active terminal
// pane while TerminalFindState::is_open(). Houses one TextInput child
// (the actual query field; receives focus on click) and paints the rest
// (Aa case toggle / "n / m" count / ↑ / ↓ / × buttons) itself, routing
// clicks on those regions through on_click hit-testing.
//
// Lifecycle: a fresh FindBar is built on every window rebuild; we read
// the persistent search state from TerminalFindState (process singleton)
// and write back via set_query / set_case_sensitive / next / prev / close.
// Per §3.2 we DO NOT trigger a window rebuild on every keystroke —
// FindState::on_open_changed only fires on open / close, while query +
// match index changes bump generation() which we poll in tick().
//
// Esc / Enter / Shift+Enter — handled in on_event Capture phase. The
// child TextInput doesn't consume those keys (its handle_key_down only
// matches Backspace / Delete / arrows / Home / End), so without our
// capture-phase intercept Esc would bubble to the root and do nothing.
class FindBar : public jtui::Widget {
public:
    explicit FindBar(jtui::RectF target_frame) {
        set_frame(target_frame);

        constexpr float kPad   = 8.0F;
        constexpr float kInputW = 160.0F;
        constexpr float kBtnW   = 28.0F;
        constexpr float kCountW = 64.0F;
        constexpr float kGap    = 4.0F;
        constexpr float kRowH   = 24.0F;

        const float ch_y = target_frame.y +
                           (target_frame.height - kRowH) * 0.5F;
        float x = target_frame.x + kPad;

        // The query input. We seed it with whatever query the singleton
        // currently holds (so a rebuild while the bar is open preserves
        // what the user typed). Connect AFTER set_text so the seed
        // doesn't loop back through set_query → recompute.
        auto input = std::make_unique<jtui::TextInput>(tr("find.placeholder"));
        input->set_text(TerminalFindState::query());
        input->set_frame(jtui::RectF{x, ch_y, kInputW, kRowH});
        input->text_property().changed().connect(
            [](const std::string& s) {
                TerminalFindState::set_query(s);
            });
        append_child(std::move(input));
        x += kInputW + kGap;

        case_btn_rect_ = jtui::RectF{x, ch_y, kBtnW, kRowH};
        x += kBtnW + kGap;
        count_rect_    = jtui::RectF{x, ch_y, kCountW, kRowH};
        x += kCountW + kGap;
        prev_btn_rect_ = jtui::RectF{x, ch_y, kBtnW, kRowH};
        x += kBtnW + kGap;
        next_btn_rect_ = jtui::RectF{x, ch_y, kBtnW, kRowH};
        x += kBtnW + kGap;
        close_btn_rect_= jtui::RectF{x, ch_y, kBtnW, kRowH};
    }

    [[nodiscard]] std::string_view type_name() const noexcept override {
        return "FindBar";
    }

    bool tick(float /*delta*/) override {
        const auto gen = TerminalFindState::generation();
        if (gen != last_gen_) {
            last_gen_ = gen;
            mark_dirty(jtui::DirtyFlags::Paint);
        }
        return true;
    }

    // Capture-phase intercept for Esc / Enter so they don't end up no-op'd
    // by the parent root. Esc closes the bar; Enter steps to next match,
    // Shift+Enter to previous. Other keys fall through (TextInput handles
    // them in Target phase as usual).
    bool on_event(jtui::Event& ev) override {
        jtui::EventBase& base = jtui::event_base(ev);
        if (auto* key = std::get_if<jtui::KeyEvent>(&ev)) {
            if (key->kind == jtui::EventKind::KeyDown
                && (base.phase == jtui::EventPhase::Capture
                    || base.phase == jtui::EventPhase::Target)) {
                if (key->key_code == 0x1B) {  // VK_ESCAPE
                    TerminalFindState::close();
                    base.handled = true;
                    return true;
                }
                if (key->key_code == 0x0D) {  // VK_RETURN
                    if (key->shift) TerminalFindState::prev();
                    else TerminalFindState::next();
                    base.handled = true;
                    return true;
                }
            }
        }
        return jtui::Widget::on_event(ev);
    }

    void on_mouse_move(jtui::PointF p) override {
        int hover = -1;
        if (case_btn_rect_.contains(p))      hover = 0;
        else if (prev_btn_rect_.contains(p)) hover = 1;
        else if (next_btn_rect_.contains(p)) hover = 2;
        else if (close_btn_rect_.contains(p)) hover = 3;
        if (hover != hover_idx_) {
            hover_idx_ = hover;
            mark_dirty(jtui::DirtyFlags::Paint);
        }
    }

    void on_mouse_leave() override {
        if (hover_idx_ != -1) {
            hover_idx_ = -1;
            mark_dirty(jtui::DirtyFlags::Paint);
        }
    }

    void on_click(jtui::PointF p) override {
        if (case_btn_rect_.contains(p)) {
            TerminalFindState::set_case_sensitive(
                !TerminalFindState::case_sensitive());
            return;
        }
        if (prev_btn_rect_.contains(p)) {
            TerminalFindState::prev();
            return;
        }
        if (next_btn_rect_.contains(p)) {
            TerminalFindState::next();
            return;
        }
        if (close_btn_rect_.contains(p)) {
            TerminalFindState::close();
            return;
        }
    }

    void paint(jtui::PaintContext& ctx) const override {
        const auto& c = jtui::theme::colors();
        const jtui::RectF f = frame();

        // Bar background — raised panel + thin border, drop shadow faked
        // by a 1px darker rim at top.
        ctx.fill_rounded_rect(f, c.bg_raised, 6.0F);
        ctx.stroke_rounded_rect(f, c.border, 6.0F, 1.0F);

        // Aa case toggle. When active uses accent_soft fill so user sees
        // the state at a glance.
        const bool cs = TerminalFindState::case_sensitive();
        paint_btn(ctx, case_btn_rect_, "Aa", 0,
                   /*highlighted=*/cs, /*muted_label=*/false);

        // Match count "n / m". Empty query → "  " (don't dump 0/0 when
        // user hasn't typed yet).
        std::string count_label;
        const auto& matches = TerminalFindState::matches();
        if (TerminalFindState::query().empty()) {
            count_label = "";
        } else if (matches.empty()) {
            count_label = tr("find.no_matches");
        } else {
            count_label = std::to_string(TerminalFindState::current_idx() + 1)
                        + " / " + std::to_string(matches.size());
        }
        ctx.draw_text(count_rect_, count_label, c.text_muted,
                       jtui::TextAlignment::Center, 13.0F, false);

        // Prev / Next / Close. Glyphs are plain UTF-8 arrows / cross —
        // keeps us off any font with optional icon glyphs.
        paint_btn(ctx, prev_btn_rect_, "\xe2\x86\x91", 1,
                   /*highlighted=*/false, matches.empty());
        paint_btn(ctx, next_btn_rect_, "\xe2\x86\x93", 2,
                   /*highlighted=*/false, matches.empty());
        paint_btn(ctx, close_btn_rect_, "\xc3\x97", 3,
                   /*highlighted=*/false, false);
    }

private:
    void paint_btn(jtui::PaintContext& ctx, jtui::RectF rect,
                    std::string label, int slot, bool highlighted,
                    bool muted_label) const {
        const auto& c = jtui::theme::colors();
        if (highlighted) {
            ctx.fill_rounded_rect(rect, c.accent_soft, 4.0F);
        } else if (slot == hover_idx_) {
            ctx.fill_rounded_rect(rect, c.bg_surface_alt, 4.0F);
        }
        const jtui::Color label_color =
            muted_label ? c.text_muted : c.text_primary;
        ctx.draw_text(rect, std::move(label), label_color,
                       jtui::TextAlignment::Center, 14.0F, false);
    }

    jtui::RectF case_btn_rect_  {};
    jtui::RectF count_rect_     {};
    jtui::RectF prev_btn_rect_  {};
    jtui::RectF next_btn_rect_  {};
    jtui::RectF close_btn_rect_ {};
    mutable int hover_idx_ {-1};
    std::uint64_t last_gen_ {0};
};

}  // namespace jtcli
