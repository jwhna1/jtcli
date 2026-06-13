#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>

#include "app/clipboard.hpp"
#include "app/i18n.hpp"
#include "app/opened_sessions.hpp"
#include "app/session.hpp"
#include "app/terminal/terminal_state.hpp"
#include "app/context_menu_state.hpp"
#include "app/terminal_find_state.hpp"
#include "app/widgets/context_menu.hpp"
#include "jtui/jtui.hpp"

#if defined(_WIN32)
// Forward-declare GetKeyState to avoid pulling in windows.h here. Used by
// the mouse-wheel handler to detect Shift modifier (jtUI MouseEvent has no
// shift / ctrl / alt fields yet). 16-bit return, 0x8000 = key held.
extern "C" __declspec(dllimport) short __stdcall GetKeyState(int);
#endif

namespace jtcli {

// Cell-grid terminal renderer. Reads a Frame snapshot from the session's
// TerminalState (cell grid + cursor + colors), batches consecutive cells
// of identical fg/bg/attrs into spans for one draw_text per span, and
// paints a thin caret at the cursor position. Forwards typed keys to the
// session's SshSession via write().
class TerminalView : public jtui::Widget {
public:
    explicit TerminalView(std::shared_ptr<Session> session)
        : session_{std::move(session)} {
        // 右键菜单触发整窗 rebuild 后,新 TerminalView 默认字段为零会让
        // 选区视觉丢失、视图跳回 live tail / 左对齐。Session 上持久化了
        // 一份,这里恢复回来。h_scroll_offset_ 的上限在第一次 paint 时
        // 根据 max_row_width 重新 clamp,不在这里做。
        if (session_) {
            const Session::TerminalSelection s = session_->terminal_selection();
            sel_anchor_abs_row_ = s.anchor_abs_row;
            sel_anchor_col_ = s.anchor_col;
            sel_cursor_abs_row_ = s.cursor_abs_row;
            sel_cursor_col_ = s.cursor_col;
            has_anchor_ = s.has_anchor;
            scrollback_offset_ = session_->terminal_scrollback_offset();
            h_scroll_offset_ = session_->terminal_h_scroll_offset();
        }
    }

    [[nodiscard]] std::string_view type_name() const noexcept override {
        return "TerminalView";
    }

    [[nodiscard]] bool accepts_focus() const noexcept override {
        return enabled() && session_ != nullptr;
    }

    // 接管 VK_TAB —— 让远端 shell / vim / emacs 拿到 Tab,而不是被
    // application 当焦点循环吃掉。jtUI 默认 Tab 走 advance_focus,这条
    // override 告诉 dispatcher:本 widget 是 focused 时 Tab 要派发到
    // on_event 路径。Shift+Tab 转 CSI Z (back-tab),跟 xterm 行为一致。
    [[nodiscard]] bool wants_tab() const noexcept override {
        return enabled() && session_ != nullptr && is_connected_();
    }

    // jtUI dispatcher's pointer-move path calls this DIRECTLY for the
    // pressed widget — it does NOT fan out via on_event (see
    // dispatcher.cpp dispatch_pointer_move). So drag-select / 滚动条
    // thumb 拖拽 都必须挂这里;放在 on_event MouseMove 是死代码。
    void on_mouse_move(jtui::PointF p) override {
        if (session_ == nullptr) return;
        if (v_dragging_) {
            // Y 增大 = thumb 下移 = 越靠近 live = scrollback_offset_ 变小
            const float dy = p.y - drag_start_y_;
            const int scroll_max = session_->terminal().scrollback_lines();
            if (v_track_h_ > 0.0F && scroll_max > 0) {
                const float frac = -dy / v_track_h_;
                int new_off = drag_start_v_off_
                    + static_cast<int>(frac * scroll_max);
                new_off = std::clamp(new_off, 0, scroll_max);
                if (new_off != scrollback_offset_) {
                    set_scrollback_offset_(new_off);
                    mark_dirty(jtui::DirtyFlags::Paint);
                }
            }
            return;
        }
        if (h_dragging_) {
            const float dx = p.x - drag_start_x_;
            if (h_track_w_ > 0.0F && h_max_off_ > 0) {
                const float frac = dx / h_track_w_;
                int new_off = drag_start_h_off_
                    + static_cast<int>(frac * h_max_off_);
                new_off = std::clamp(new_off, 0, h_max_off_);
                if (new_off != h_scroll_offset_) {
                    set_h_scroll_offset_(new_off);
                    mark_dirty(jtui::DirtyFlags::Paint);
                }
            }
            return;
        }
        if (selecting_) {
            // 缓存最新鼠标位置 — tick() 用来判鼠标是否压在内容区上/下
            // 边缘外,触发自动滚动选区。这里只动 sel_cursor,scrollback
            // 不动;离开内容区时鼠标位置仍是有效的,pos_to_cell 会把 row
            // 钳到 [0, rows-1],也就是顶/底行,行号会再经 tick 的 scroll
            // 推动而沿绝对坐标延伸。
            last_drag_pos_ = p;
            const auto [r, ccol] = pos_to_cell(p);
            const std::int64_t new_abs = abs_row_at_view(r);
            if (new_abs != sel_cursor_abs_row_ || ccol != sel_cursor_col_) {
                sel_cursor_abs_row_ = new_abs;
                sel_cursor_col_ = ccol;
                sync_selection_to_session_();
                mark_dirty(jtui::DirtyFlags::Paint);
            }
        }
    }

    bool tick(float /*delta*/) override {
        if (session_ == nullptr) return true;
        const auto g = session_->terminal().generation();
        if (g != last_gen_) {
            last_gen_ = g;
            mark_dirty(jtui::DirtyFlags::Paint);
        }
        // Session-stored font size can change from outside this widget
        // (right-click menu lambdas, which are session-scoped). Catch the
        // edit here so the next tick recomputes cols/rows and repaints.
        const float fs = font_size();
        if (fs != last_font_size_) {
            last_font_size_ = fs;
            last_cols_ = 0;
            last_rows_ = 0;
            mark_dirty(jtui::DirtyFlags::Paint);
        }
        const auto [cols, rows] = compute_grid();
        if (cols > 0 && rows > 0
            && (cols != last_cols_ || rows != last_rows_)) {
            last_cols_ = cols;
            last_rows_ = rows;
            // Two destinations for the new size: the remote PTY (so bash
            // wraps in the right place) and our local cell grid (so the
            // parser writes into a matching layout).
            session_->ssh().request_pty_size(cols, rows);
            session_->terminal().set_size(cols, rows);
        }

        // Find-bar wrote a logical row it wants visible (next/prev landed
        // on a match outside the current viewport). Translate to our local
        // scrollback_offset_ and clear the request — leaving it set would
        // re-trigger the scroll on every tick and fight a user wheel.
        const int target = session_->scroll_target_logical_row();
        if (target >= 0) {
            session_->set_scroll_target_logical_row(-1);
            const int sb = session_->terminal().scrollback_lines();
            const int view_rows = (last_rows_ > 0) ? last_rows_ : 24;
            const int desired_top =
                std::max(0, target - view_rows / 3);
            int new_off = sb - desired_top;
            if (new_off < 0) new_off = 0;
            if (new_off > sb) new_off = sb;
            if (new_off != scrollback_offset_) {
                set_scrollback_offset_(new_off);
                mark_dirty(jtui::DirtyFlags::Paint);
            }
        }

        // Find state changed (query / matches / current idx) — the
        // highlight overlay in paint reads it, so trigger a repaint when
        // generation moves. Cheap when find isn't open (no-op after the
        // first comparison).
        const auto find_gen = TerminalFindState::generation();
        if (find_gen != last_find_gen_) {
            last_find_gen_ = find_gen;
            mark_dirty(jtui::DirtyFlags::Paint);
        }

        // 拖拽中的边缘自动滚动 — 鼠标 hold 在内容区上/下边缘外时,按"出
        // 界距离"决定每 tick 滚多少行(1..8),距离越远滚得越快。on_mouse_move
        // 只在鼠标真正移动时触发,鼠标定在边外不动时只能靠 tick 推。
        // 滚动后需要把 sel_cursor 重新投到新 viewport — abs_row_at_view
        // 自然反映新 scrollback_offset_,光标行号会跟着边缘滚动延伸。
        if (selecting_ && last_rows_ > 0) {
            const jtui::RectF wf = frame();
            constexpr float kPad = 12.0F;
            const float kLineH = fs * 1.385F;
            const float content_top = wf.y + kPad;
            const float content_bottom =
                content_top + static_cast<float>(last_rows_) * kLineH;
            int scroll_step = 0;
            if (last_drag_pos_.y < content_top) {
                const float dist = content_top - last_drag_pos_.y;
                const int speed = 1 + static_cast<int>(dist / 20.0F);
                scroll_step = std::clamp(speed, 1, 8);  // 看更早
            } else if (last_drag_pos_.y > content_bottom) {
                const float dist = last_drag_pos_.y - content_bottom;
                const int speed = 1 + static_cast<int>(dist / 20.0F);
                scroll_step = -std::clamp(speed, 1, 8);  // 看更晚
            }
            if (scroll_step != 0) {
                const int max_off = session_->terminal().scrollback_lines();
                const int new_off = std::clamp(
                    scrollback_offset_ + scroll_step, 0, max_off);
                if (new_off != scrollback_offset_) {
                    set_scrollback_offset_(new_off);
                    const auto [r, ccol] = pos_to_cell(last_drag_pos_);
                    sel_cursor_abs_row_ = abs_row_at_view(r);
                    sel_cursor_col_ = ccol;
                    sync_selection_to_session_();
                    mark_dirty(jtui::DirtyFlags::Paint);
                }
            }
        }
        return true;
    }

    bool on_event(jtui::Event& ev) override {
        jtui::EventBase& base = jtui::event_base(ev);
        if (base.phase != jtui::EventPhase::Target) {
            return jtui::Widget::on_event(ev);
        }
        if (session_ == nullptr) return jtui::Widget::on_event(ev);

        if (auto* mouse = std::get_if<jtui::MouseEvent>(&ev)) {
            if (mouse->kind == jtui::EventKind::MouseWheel) {
                // Shift+wheel → 横向滚动(用于看 reflow 后的长行右段)。
                // 普通 wheel → 纵向滚动 scrollback history。
                // MouseEvent 没 modifier 字段,直接 GetKeyState 查 Shift。
                bool shift_held = false;
#if defined(_WIN32)
                // VK_SHIFT = 0x10
                shift_held = (GetKeyState(0x10) & 0x8000) != 0;
#endif
                if (shift_held) {
                    // 横向滚动 ±5 cells / wheel notch。上限 clamp 在 paint
                    // 时根据 max_row_width 做(避免每次 wheel 都 snapshot 一
                    // 次拿 max_row_width),下限走 setter 同步到 Session。
                    const int step = (mouse->wheel_delta > 0.0F) ? -5 : 5;
                    int new_h = h_scroll_offset_ + step;
                    if (new_h < 0) new_h = 0;
                    set_h_scroll_offset_(new_h);
                    mark_dirty(jtui::DirtyFlags::Paint);
                    base.handled = true;
                    return true;
                }
                // 普通 wheel:Scroll history。wheel up (delta > 0) = 看更早。
                const int max_off = session_->terminal().scrollback_lines();
                const int step = (mouse->wheel_delta > 0.0F) ? 3 : -3;
                const int new_off = std::clamp(scrollback_offset_ + step,
                                                 0, max_off);
                if (new_off != scrollback_offset_) {
                    set_scrollback_offset_(new_off);
                    mark_dirty(jtui::DirtyFlags::Paint);
                }
                base.handled = true;
                return true;
            }
            if (mouse->kind == jtui::EventKind::MouseDown
                && mouse->button == jtui::MouseButton::Left) {
                // 优先 hit-test 滚动条 thumb。点击 thumb → 进入拖拽态,
                // 不开选区(滚动条不应该被选中)。光标按住时跟 paint 记
                // 的 thumb rect 比对,落在 thumb 内则拖拽。
                if (v_thumb_rect_.contains(mouse->position)) {
                    v_dragging_ = true;
                    drag_start_y_ = mouse->position.y;
                    drag_start_v_off_ = scrollback_offset_;
                    base.handled = true;
                    return true;
                }
                if (h_thumb_rect_.contains(mouse->position)) {
                    h_dragging_ = true;
                    drag_start_x_ = mouse->position.x;
                    drag_start_h_off_ = h_scroll_offset_;
                    base.handled = true;
                    return true;
                }
                // Track 空白处点击 → 同方向 PageUp/PageDown(VSCode
                // 同款交互)。一次 MouseDown = 一页,长按不重复(简化实现,真
                // 实需求由 thumb 拖拽满足)。优先级:thumb hit-test 已经先做,
                // 这里到 track 但不在 thumb 才走。
                if (v_track_rect_.contains(mouse->position)) {
                    const int scroll_max =
                        session_->terminal().scrollback_lines();
                    const int page = (last_rows_ > 0) ? last_rows_ : 24;
                    int new_off = scrollback_offset_;
                    if (mouse->position.y < v_thumb_rect_.y) {
                        // thumb 上方 → 看更早的内容(offset 增大)
                        new_off += page;
                    } else if (mouse->position.y
                               > v_thumb_rect_.y + v_thumb_rect_.height) {
                        new_off -= page;  // thumb 下方 → 看更晚(offset 减小)
                    }
                    new_off = std::clamp(new_off, 0, scroll_max);
                    if (new_off != scrollback_offset_) {
                        set_scrollback_offset_(new_off);
                        mark_dirty(jtui::DirtyFlags::Paint);
                    }
                    base.handled = true;
                    return true;
                }
                if (h_track_rect_.contains(mouse->position)) {
                    const int page = (last_cols_ > 0) ? last_cols_ : 80;
                    int new_off = h_scroll_offset_;
                    if (mouse->position.x < h_thumb_rect_.x) {
                        new_off -= page;
                    } else if (mouse->position.x
                               > h_thumb_rect_.x + h_thumb_rect_.width) {
                        new_off += page;
                    }
                    new_off = std::clamp(new_off, 0, h_max_off_);
                    if (new_off != h_scroll_offset_) {
                        set_h_scroll_offset_(new_off);
                        mark_dirty(jtui::DirtyFlags::Paint);
                    }
                    base.handled = true;
                    return true;
                }
                if (is_disconnected_()
                    && reconnect_rect_.contains(mouse->position)) {
                    OpenedSessions::reconnect_active();
                    base.handled = true;
                    return true;
                }
                // 开 / 扩展选区。Ctrl 或 Shift 任一按下且已有 anchor →
                // 保留 anchor,把 cursor 移到点击 cell(扩展语义,跟编辑器
                // Shift+click 一致);否则开新选区。MouseEvent 不带修饰键,
                // 沿用现有 Shift+wheel 同款方式 GetKeyState 查 VK_CONTROL
                // (0x11) / VK_SHIFT (0x10)。
                bool extend_held = false;
#if defined(_WIN32)
                extend_held = ((GetKeyState(0x11) & 0x8000) != 0)
                           || ((GetKeyState(0x10) & 0x8000) != 0);
#endif
                const auto [r, ccol] = pos_to_cell(mouse->position);
                const std::int64_t abs_r = abs_row_at_view(r);
                if (extend_held && has_anchor_) {
                    sel_cursor_abs_row_ = abs_r;
                    sel_cursor_col_ = ccol;
                } else {
                    sel_anchor_abs_row_ = sel_cursor_abs_row_ = abs_r;
                    sel_anchor_col_ = sel_cursor_col_ = ccol;
                    has_anchor_ = true;
                }
                last_drag_pos_ = mouse->position;
                selecting_ = true;
                sync_selection_to_session_();
                mark_dirty(jtui::DirtyFlags::Paint);
                base.handled = true;
                return true;
            }
            if (mouse->kind == jtui::EventKind::MouseDown
                && mouse->button == jtui::MouseButton::Right) {
                open_context_menu(mouse->position);
                base.handled = true;
                return true;
            }
            // 注:鼠标按下后的 MouseMove 走 on_mouse_move 直接虚函数路径,
            // 不经过 on_event(jtUI dispatcher.cpp dispatch_pointer_move 的
            // 设计)。所以选区拓展 / thumb 拖拽 全部在 on_mouse_move 里处理,
            // 这里不能再放 MouseMove + pressed 分支(死代码,会误导阅读)。
            if (mouse->kind == jtui::EventKind::MouseUp
                && mouse->button == jtui::MouseButton::Left) {
                selecting_ = false;
                v_dragging_ = false;
                h_dragging_ = false;
                base.handled = true;
                return true;
            }
            return jtui::Widget::on_event(ev);
        }

        if (auto* key = std::get_if<jtui::KeyEvent>(&ev)) {
            if (key->kind == jtui::EventKind::KeyDown) {
                if (handle_key_down(key->key_code, key->ctrl, key->shift, key->alt)) {
                    base.handled = true;
                    return true;
                }
                return false;
            }
            return false;
        }
        if (auto* text = std::get_if<jtui::TextInputEvent>(&ev)) {
            if (!is_connected_()) {
                base.handled = true;
                return true;
            }
            const auto cp = static_cast<std::uint32_t>(text->code_point);
            // Drop control range / DEL — KeyDown handles those.
            if (cp < 0x20 || cp == 0x7f) {
                base.handled = true;
                return true;
            }
            // Encode the full Unicode scalar as UTF-8 and write to the
            // channel. Pre-jtUI-IME-fix this dropped anything ≥ 0x80; with
            // the fixed WM_CHAR pipeline the IME-committed CJK chars come
            // through here and remote bash receives proper UTF-8 bytes.
            std::string utf8;
            encode_utf8(static_cast<char32_t>(cp), utf8);
            if (!utf8.empty()) {
                session_->ssh().write(utf8);
            }
            base.handled = true;
            return true;
        }

        return jtui::Widget::on_event(ev);
    }

    void paint(jtui::PaintContext& ctx) const override {
        const auto& c = jtui::theme::colors();
        const jtui::RectF f = frame();

        // 卡片底色 + focused 时高亮边。drop-shadow 走主窗口外缘统一处理。
        ctx.fill_rounded_rect(f, c.bg_base, 8.0F);
        if (focused()) {
            ctx.stroke_rounded_rect(f, c.field_border_focus, 8.0F, 1.5F);
        }

        if (session_ == nullptr) return;

        // Clamp offset to actual history size each frame — scrollback can
        // grow/shrink between paints and we shouldn't ask for off-the-end
        // rows. paint is const so mutate a local; on_event has its own
        // clamp on each wheel step.
        const int max_off = session_->terminal().scrollback_lines();
        const int paint_offset = std::min(scrollback_offset_, max_off);

        // 第一次 snapshot 仅用于拿 max_row_width(短行场景下也能拿对 cols)。
        // 然后 clamp h_scroll_offset_ 到 [0, max(0, max_row_width-cols)]。
        // 第二次 snapshot 才带 h_offset 进 paint。
        const TerminalState::Frame probe =
            session_->terminal().snapshot_at(paint_offset, 0);
        if (probe.cols <= 0 || probe.rows <= 0) return;
        const int max_h_off = std::max(0, probe.max_row_width - probe.cols);
        if (h_scroll_offset_ > max_h_off) set_h_scroll_offset_(max_h_off);
        if (h_scroll_offset_ < 0) set_h_scroll_offset_(0);

        const TerminalState::Frame snap = (h_scroll_offset_ == 0)
            ? probe
            : session_->terminal().snapshot_at(paint_offset, h_scroll_offset_);
        if (snap.cols <= 0 || snap.rows <= 0 || snap.cells.empty()) return;

        constexpr float kPad = 12.0F;
        const float kFontSize = font_size();
        const float kCellW = kFontSize * 0.55F;     // Consolas Latin advance
        const float kLineH = kFontSize * 1.385F;    // line height ~ 1.385× font size

        const float origin_x = f.x + kPad;
        const float origin_y = f.y + kPad;

        // 选区范围 — anchor/cursor 都是绝对行号,paint 时按当前
        // scrollback_offset_ 反算回 viewport 行号。绝对行号方案让选区在
        // 拖拽中跨滚动位置时仍能稳定锚定(2026-05-15 改造)。
        const auto [sel_lo_abs, sel_lo_c, sel_hi_abs, sel_hi_c] =
            normalised_selection_abs();
        const bool has_sel =
            (sel_lo_abs != sel_hi_abs) || (sel_lo_c != sel_hi_c);

        // Two-pass render. We MUST NOT bundle multiple cells' glyphs into a
        // single draw_text — DirectWrite advances by the glyph's natural
        // metric, which for CJK fallback fonts ≠ exactly 2 × kCellW. That
        // mismatch accumulates across a span, leaving phantom gaps between
        // characters (the symptom in 09.png "你 好  ， 我 在 哪 里").
        //
        // Pass 1 batches contiguous same-style cells for fill_rect (cheap,
        // no glyph involved). Pass 2 walks every cell and emits one
        // draw_text per glyph at its exact (col × kCellW) position with a
        // width allocation that matches its cell-grid footprint
        // (kCellW for narrow, 2 × kCellW for wide). draw_text 传 clip=false:
        // ✓ ✗ 等 dingbat fallback 到 Segoe UI Symbol 时 visible bbox > 1 cell
        // advance,开 CLIP 会砍掉右半边显示成半个对勾。关掉 CLIP 后 overflow
        // 像素留在相邻 cell —— 空格 cell (continue) 上正好把字符显示完整;
        // 有字符的 cell 自己的 glyph draw_text 后画叠盖在上面,视觉无残留。
        for (int r = 0; r < snap.rows; ++r) {
            const float ry = origin_y + static_cast<float>(r) * kLineH;
            if (ry + kLineH > f.y + f.height - kPad) break;

            // Pass 1: bg fills, batched into spans of same fg/bg/attrs/rgb.
            int col = 0;
            while (col < snap.cols) {
                const TermCell& head =
                    snap.cells[static_cast<std::size_t>(r) * snap.cols + col];
                int span_end = col + 1;
                while (span_end < snap.cols) {
                    const TermCell& cell =
                        snap.cells[static_cast<std::size_t>(r) * snap.cols + span_end];
                    if (cell.fg != head.fg || cell.bg != head.bg
                        || cell.attrs != head.attrs) break;
                    // For Rgb cells the sidecar 24-bit value also contributes
                    // to "do these cells share a span" — different RGBs ≠
                    // same span, otherwise truecolor pixel art smears.
                    if (head.fg == TermColor::Rgb && !(cell.fg_rgb == head.fg_rgb)) break;
                    if (head.bg == TermColor::Rgb && !(cell.bg_rgb == head.bg_rgb)) break;
                    ++span_end;
                }

                const jtui::Color cell_fg =
                    resolve_cell_color(head, /*is_fg=*/true, c);
                const jtui::Color cell_bg =
                    resolve_cell_color(head, /*is_fg=*/false, c);
                const bool inverse =
                    (head.attrs & term_attr::kInverse) != 0;
                // Inverse: on-screen bg becomes original-fg's color (e.g.
                // text_primary when default), so we ALWAYS fill in inverse.
                const jtui::Color screen_bg = inverse ? cell_fg : cell_bg;
                const bool fill_bg =
                    inverse || head.bg != TermColor::Default;
                if (fill_bg) {
                    const float span_x =
                        origin_x + static_cast<float>(col) * kCellW;
                    const float span_w =
                        static_cast<float>(span_end - col) * kCellW;
                    ctx.fill_rect(
                        jtui::RectF{span_x, ry, span_w, kLineH},
                        screen_bg);
                }
                col = span_end;
            }

            // Find-match highlights for this row. Painted BEFORE selection
            // so a selection over a match still reads as selection (selection
            // wins visually). Current match uses warning at high alpha;
            // other matches get a softer warning fill so the user can scan
            // the page and see all hits at once.
            if (session_ != nullptr && !TerminalFindState::query().empty()) {
                const int sb = session_->terminal().scrollback_lines();
                const int viewport_top_logical = sb - paint_offset;
                const int row_logical = viewport_top_logical + r;
                const int cur_idx = TerminalFindState::current_idx();
                const auto& matches = TerminalFindState::matches();
                for (std::size_t mi = 0; mi < matches.size(); ++mi) {
                    const auto& m = matches[mi];
                    if (m.logical_row != row_logical) continue;
                    const int seg_lo = std::max(0, m.col);
                    const int seg_hi = std::min(snap.cols - 1, m.end_col);
                    if (seg_lo > seg_hi) continue;
                    const float mx =
                        origin_x + static_cast<float>(seg_lo) * kCellW;
                    const float mw =
                        static_cast<float>(seg_hi - seg_lo + 1) * kCellW;
                    jtui::Color tint = c.warning;
                    tint.a = (static_cast<int>(mi) == cur_idx) ? 0.85F : 0.40F;
                    ctx.fill_rect(
                        jtui::RectF{mx, ry, mw, kLineH}, tint);
                }
            }

            // 选区高亮 — 在 bg fill 之后,glyph 之前;选区颜色覆盖在原 bg
            // 之上读着仍是"被选中"。abs-row 模型下用 selection_segment_*
            // 直接出 [seg_lo, seg_hi],省掉 per-cell 遍历。
            if (has_sel) {
                if (auto seg = selection_segment_for_view_row(
                        r, snap.cols, sel_lo_abs, sel_lo_c,
                        sel_hi_abs, sel_hi_c)) {
                    const float sel_x =
                        origin_x + static_cast<float>(seg->first) * kCellW;
                    const float sel_w =
                        static_cast<float>(seg->second - seg->first + 1)
                        * kCellW;
                    jtui::Color tint = c.accent_soft;
                    tint.a = 0.55F;
                    ctx.fill_rect(
                        jtui::RectF{sel_x, ry, sel_w, kLineH}, tint);
                }
            }

            // Pass 2: per-cell glyph rendering. Each non-empty cell emits
            // its own draw_text at exactly (col × kCellW) so the visual
            // grid stays in lockstep with cur_c_ no matter what advance
            // width the underlying font happens to choose for CJK.
            for (int cc = 0; cc < snap.cols; ++cc) {
                const TermCell& cell =
                    snap.cells[static_cast<std::size_t>(r) * snap.cols + cc];
                if (cell.ch == 0 || cell.ch == U' ') continue;

                const bool wide = is_wide_codepoint(cell.ch);
                const float cx = origin_x + static_cast<float>(cc) * kCellW;
                const float cw = (wide ? 2.0F : 1.0F) * kCellW;

                const jtui::Color cell_fg =
                    resolve_cell_color(cell, /*is_fg=*/true, c);
                const jtui::Color cell_bg =
                    resolve_cell_color(cell, /*is_fg=*/false, c);
                const bool inverse =
                    (cell.attrs & term_attr::kInverse) != 0;
                const jtui::Color screen_fg = inverse ? cell_bg : cell_fg;

                // Block element characters get pixel-perfect coverage via
                // fill_rect rather than glyph draw — DirectWrite + font
                // fallback can leave 1-2px seams between cells which makes
                // pixel-art TUIs (claude mascot, htop bars, etc.) look
                // broken. Each block element corresponds to a sub-rect of
                // the cell; ░▒▓ use alpha to fake shading.
                if (auto sub = block_char_subrect(cell.ch)) {
                    jtui::Color fill = screen_fg;
                    fill.a *= sub->alpha;
                    ctx.fill_rect(
                        jtui::RectF{cx + sub->x_pct * cw,
                                     ry + sub->y_pct * kLineH,
                                     sub->w_pct * cw,
                                     sub->h_pct * kLineH},
                        fill);
                    continue;
                }

                std::string text;
                encode_utf8(cell.ch, text);
                ctx.draw_text(
                    jtui::RectF{cx, ry, cw, kLineH},
                    text,
                    screen_fg,
                    jtui::TextAlignment::Leading,
                    kFontSize,
                    // 强制 bold 渲染 — 所有 cell 都走 Bold weight,跟 Windows
                    // Terminal / PowerShell 默认体感一致 (Regular 字体在
                    // ClearType + 高 DPI 下仍偏细)。代价:SGR `ESC[1m` (cell
                    // bold attr) 跟普通字符不再视觉差异化 — 但 Win Terminal
                    // 自己行为也基本如此,Regular 已经够粗。
                    true,
                    // Cascadia Mono — Win10 1909+ 系统自带,Win11 终端默认。
                    // 程序员等宽体观感比 Consolas 更现代,UTF-8 / box-drawing
                    // 字符覆盖也更全。系统没装时 DirectWrite 会回退到默认
                    // 等宽字体,不会渲染失败。
                    std::string{"Cascadia Mono"},
                    // clip=false: 关掉 D2D1_DRAW_TEXT_OPTIONS_CLIP。✓ ✗ ➤ 等
                    // dingbat 在 Cascadia Mono 缺字形时 DirectWrite 会 fallback
                    // 到 Segoe UI Symbol,这类字形的 visible bbox 比 cell
                    // advance 宽,默认 CLIP 会把右半边砍掉显示成半个对勾。
                    // 网格渲染每帧整行都重画,溢出像素会被相邻 cell 自己的
                    // 背景 fill_rect 或下一字符 draw_text 盖掉,不会留残影。
                    false);
            }
        }

        // Caret — thin vertical bar at cursor position. Only paint when
        // focused so the inactive view doesn't wave a cursor at the user.
        if (focused() && is_connected_()
            && snap.cursor_col >= 0 && snap.cursor_col < snap.cols
            && snap.cursor_row >= 0 && snap.cursor_row < snap.rows) {
            const float cx = origin_x + static_cast<float>(snap.cursor_col) * kCellW;
            const float cy = origin_y + static_cast<float>(snap.cursor_row) * kLineH;
            ctx.fill_rect(
                jtui::RectF{cx, cy, 1.5F, kLineH},
                c.text_primary);
        }

        // ---- 滚动条 visual + thumb rect cache ----
        // paint 同时计算 thumb 屏幕矩形,存到 mutable 成员供 on_event hit-test。
        // 加宽到 10px 让用户更容易点中。track c.border,thumb c.text_secondary。
        constexpr float kBarThick   = 10.0F;
        constexpr float kBarGap     = 2.0F;
        constexpr float kBarRadius  = 5.0F;
        // 默认清空(无滚动条时 thumb rect 退化成 0,hit-test 永远 false)
        v_thumb_rect_ = jtui::RectF{};
        h_thumb_rect_ = jtui::RectF{};
        v_track_rect_ = jtui::RectF{};
        h_track_rect_ = jtui::RectF{};
        v_track_h_ = 0.0F;
        h_track_w_ = 0.0F;
        h_max_off_ = max_h_off;

        const int scroll_total_rows =
            session_->terminal().scrollback_lines() + snap.rows;
        if (scroll_total_rows > snap.rows) {
            const float v_track_x = f.x + f.width - kBarThick - kBarGap;
            const float v_track_y = f.y + kPad;
            const float v_track_h = f.height - 2.0F * kPad - kBarThick - kBarGap;
            const jtui::RectF v_track{v_track_x, v_track_y, kBarThick, v_track_h};
            ctx.fill_rounded_rect(v_track, c.border, kBarRadius);
            v_track_rect_ = v_track;
            const float ratio = static_cast<float>(snap.rows)
                / static_cast<float>(scroll_total_rows);
            const float thumb_h = std::max(20.0F, v_track_h * ratio);
            const int scroll_max = session_->terminal().scrollback_lines();
            const float pos_frac = (scroll_max > 0)
                ? 1.0F - static_cast<float>(paint_offset)
                          / static_cast<float>(scroll_max)
                : 1.0F;
            const float thumb_y = v_track_y
                + (v_track_h - thumb_h) * pos_frac;
            const jtui::RectF v_thumb{v_track_x, thumb_y, kBarThick, thumb_h};
            ctx.fill_rounded_rect(v_thumb, c.text_secondary, kBarRadius);
            v_thumb_rect_ = v_thumb;
            // 缓存"thumb 可移动距离"而非整条 track:drag 时 frac = dy / 可移动距离,
            // 这样光标拖 X px、thumb 就精准跟 X px。早期写成 v_track_h 整条会让
            // thumb 视觉跟手出现偏差(thumb 越大偏差越明显,横向尤其严重)。
            v_track_h_ = v_track_h - thumb_h;
        }
        if (snap.max_row_width > snap.cols) {
            const float h_track_x = f.x + kPad;
            const float h_track_y = f.y + f.height - kBarThick - kBarGap;
            const float h_track_w = f.width - 2.0F * kPad - kBarThick - kBarGap;
            const jtui::RectF h_track{h_track_x, h_track_y, h_track_w, kBarThick};
            ctx.fill_rounded_rect(h_track, c.border, kBarRadius);
            h_track_rect_ = h_track;
            const float ratio = static_cast<float>(snap.cols)
                / static_cast<float>(snap.max_row_width);
            const float thumb_w = std::max(20.0F, h_track_w * ratio);
            const int h_max = max_h_off;
            const float pos_frac = (h_max > 0)
                ? static_cast<float>(h_scroll_offset_)
                          / static_cast<float>(h_max)
                : 0.0F;
            const float thumb_x = h_track_x
                + (h_track_w - thumb_w) * pos_frac;
            const jtui::RectF h_thumb{thumb_x, h_track_y, thumb_w, kBarThick};
            ctx.fill_rounded_rect(h_thumb, c.text_secondary, kBarRadius);
            h_thumb_rect_ = h_thumb;
            // 同 v_track_h_ 注释:缓存"thumb 可移动距离"。横向 thumb 通常更宽
            // (cols/max_row_width 比通常较高),写错分母时 thumb 跟手偏差非常
            // 明显 — 长行 reflow 后 max_row_width 不大,thumb_w 经常占 track
            // 一半以上,差距 50% 起步。
            h_track_w_ = h_track_w - thumb_w;
        }

        paint_disconnect_banner_(ctx);
    }

private:
    [[nodiscard]] bool is_connected_() const noexcept {
        return session_ != nullptr
            && session_->ssh().state() == SshState::Connected;
    }

    [[nodiscard]] bool is_disconnected_() const noexcept {
        if (session_ == nullptr) return false;
        const SshState st = session_->ssh().state();
        return st == SshState::Failed || st == SshState::Idle;
    }

    void paint_disconnect_banner_(jtui::PaintContext& ctx) const {
        reconnect_rect_ = jtui::RectF{};
        if (!is_disconnected_()) return;

        const auto& c = jtui::theme::colors();
        const jtui::RectF f = frame();
        constexpr float kPad = 12.0F;
        constexpr float kBannerH = 54.0F;
        const float bw = std::max(120.0F, f.width - 2.0F * kPad);
        const jtui::RectF banner{
            f.x + (f.width - bw) * 0.5F,
            f.y + f.height - kBannerH - kPad,
            bw,
            kBannerH};

        jtui::Color bg = c.bg_raised;
        bg.a = 0.96F;
        ctx.fill_rounded_rect(banner, bg, 8.0F);
        ctx.stroke_rounded_rect(
            banner,
            jtui::theme::color_for(jtui::theme::Tone::Danger),
            8.0F,
            1.0F);

        const float text_x = banner.x + 14.0F;
        const float action_w = std::clamp(banner.width * 0.34F, 118.0F, 156.0F);
        const float gap = 12.0F;
        const float text_w = std::max(40.0F,
            banner.width - action_w - gap - 28.0F);

        ctx.draw_text(
            jtui::RectF{text_x, banner.y + 8.0F, text_w, 18.0F},
            tr("session.disconnected"),
            jtui::theme::color_for(jtui::theme::Tone::Danger),
            jtui::TextAlignment::Leading,
            13.0F,
            true);

        std::string detail = session_->ssh().error_message();
        if (detail.empty()) detail = tr("session.history_preserved");
        ctx.draw_text(
            jtui::RectF{text_x, banner.y + 28.0F, text_w, 18.0F},
            detail,
            c.text_muted,
            jtui::TextAlignment::Leading,
            12.0F);

        reconnect_rect_ = jtui::RectF{
            banner.x + banner.width - action_w - 12.0F,
            banner.y + 12.0F,
            action_w,
            30.0F};
        ctx.fill_rounded_rect(
            reconnect_rect_,
            jtui::theme::color_for(jtui::theme::Tone::Accent),
            6.0F);
        ctx.draw_text(
            reconnect_rect_,
            tr("session.press_enter_reconnect"),
            c.bg_base,
            jtui::TextAlignment::Center,
            12.0F,
            true);
    }

    bool handle_key_down(std::int32_t vk, bool ctrl, bool shift, bool alt) {
        const bool connected = is_connected_();
        // Ctrl+Shift+C / V: copy / paste. MUST come before the plain
        // Ctrl+letter mapping or Ctrl+Shift+C would be interpreted as the
        // C0 control char 0x03 (= SIGINT) and we'd never reach the copy.
        if (ctrl && shift && !alt && vk == 'C') {
            do_copy();
            return true;
        }
        if (ctrl && shift && !alt && vk == 'V') {
            if (!connected) return true;
            do_paste();
            return true;
        }
        // Ctrl+Shift+F → open the find bar. Caught BEFORE the plain
        // Ctrl+letter mapping below or it would emit ^F (= 0x06 ACK,
        // forward-char in readline) to the remote shell instead.
        if (ctrl && shift && !alt && vk == 'F') {
            TerminalFindState::open();
            return true;
        }
        // Ctrl++ / Ctrl+- / Ctrl+0: zoom font. VK_OEM_PLUS = 0xBB (= / +
        // key on US layout), VK_OEM_MINUS = 0xBD, also numpad VK_ADD =
        // 0x6B / VK_SUBTRACT = 0x6D. Reset goes to 0x30 ('0').
        if (ctrl && !alt
            && (vk == 0xBB || vk == 0x6B
                || (shift && vk == 0xBB))) {
            zoom_font(+1.0F);
            return true;
        }
        if (ctrl && !alt && (vk == 0xBD || vk == 0x6D)) {
            zoom_font(-1.0F);
            return true;
        }
        if (ctrl && !alt && !shift && vk == '0') {
            zoom_font_reset();
            return true;
        }
        // While the user is scrolled into scrollback (offset > 0), repurpose
        // Home / End to navigate the buffer instead of forwarding to the
        // shell — Home jumps to the oldest history row, End snaps back to
        // the live tail. In live view (offset == 0) we keep the original
        // behaviour so Home/End still work as line-edit keys in bash.
        if (!ctrl && !alt && !shift
            && (vk == 0x24 || vk == 0x23)
            && scrollback_offset_ > 0) {
            const int max_off = session_->terminal().scrollback_lines();
            const int new_off = (vk == 0x24) ? max_off : 0;
            if (new_off != scrollback_offset_) {
                set_scrollback_offset_(new_off);
                mark_dirty(jtui::DirtyFlags::Paint);
            }
            return true;
        }

        // PgUp / PgDn — 智能路由:
        //   - alt-screen 活跃(vim/less/htop 在跑) → 转发给远端,TUI 自己处理。
        //   - 主屏(bash prompt) → 本地翻 scrollback 一页(终端通行做法)。
        //   - Shift + PgUp/PgDn → **始终**本地翻页(xterm 兼容,用户在 TUI
        //     里也能临时看历史)。
        // page step = 当前 view 行数;view 还没量到时 fallback 24。
        if (!ctrl && !alt
            && (vk == 0x21 || vk == 0x22)
            && (shift || !session_->terminal().is_alt_screen())) {
            const int max_off = session_->terminal().scrollback_lines();
            const int page = (last_rows_ > 0) ? last_rows_ : 24;
            int new_off = scrollback_offset_;
            if (vk == 0x21) new_off += page;  // PgUp:看更早 → offset 增大
            else            new_off -= page;  // PgDn:回到 live → offset 减小
            new_off = std::clamp(new_off, 0, max_off);
            if (new_off != scrollback_offset_) {
                set_scrollback_offset_(new_off);
                mark_dirty(jtui::DirtyFlags::Paint);
            }
            return true;
        }

        if (!connected) {
            if (!ctrl && !alt && !shift && (vk == 0x0D || vk == 0x20)) {
                OpenedSessions::reconnect_active();
                return true;
            }
            return true;
        }

        if (ctrl && !alt && !shift && vk >= 'A' && vk <= 'Z') {
            const char ch = static_cast<char>(vk - 'A' + 1);
            session_->ssh().write(std::string(1, ch));
            return true;
        }

        const char* seq = nullptr;
        char single = 0;
        switch (vk) {
        case 0x0D: single = '\r';      break;
        case 0x08: single = '\x7f';    break;
        case 0x1B: single = '\x1b';    break;
        case 0x09:                     // VK_TAB
            // wants_tab() 把 Tab 路由到这里。Shift+Tab → CSI Z (xterm
            // back-tab,readline reverse-complete);普通 Tab → \t,
            // shell 自己做补全。
            if (shift) seq = "\x1b[Z";
            else       single = '\t';
            break;
        case 0x25: seq = "\x1b[D";     break;
        case 0x26: seq = "\x1b[A";     break;
        case 0x27: seq = "\x1b[C";     break;
        case 0x28: seq = "\x1b[B";     break;
        case 0x24: seq = "\x1b[H";     break;
        case 0x23: seq = "\x1b[F";     break;
        case 0x21: seq = "\x1b[5~";    break;
        case 0x22: seq = "\x1b[6~";    break;
        case 0x2E: seq = "\x1b[3~";    break;
        default:   return false;
        }
        if (seq != nullptr) {
            session_->ssh().write(seq);
        } else {
            session_->ssh().write(std::string(1, single));
        }
        return true;
    }

    [[nodiscard]] std::pair<int, int> compute_grid() const noexcept {
        constexpr float kPad = 12.0F;
        const float fs = font_size();
        const float kCellW = fs * 0.55F;
        const float kLineH = fs * 1.385F;
        const jtui::RectF f = frame();
        const float content_w = f.width  - 2.0F * kPad;
        const float content_h = f.height - 2.0F * kPad;
        if (content_w <= 0.0F || content_h <= 0.0F) return {0, 0};
        const int cols = static_cast<int>(content_w / kCellW);
        const int rows = static_cast<int>(content_h / kLineH);
        return {cols, rows};
    }

    // Build menu items based on current state (selection / clipboard) and
    // hand them to the global context-menu singleton at the click point.
    //
    // CRITICAL: callbacks must NOT capture `this` raw. The menu state's
    // open() emits a signal that drives a window rebuild via app.post() —
    // by the time the menu actually paints (and the user clicks an item),
    // the TerminalView that opened it has been destroyed and a fresh one
    // built in its place. Captured `[this]` would dangle and UAF on click.
    // Instead, we capture session_ by value (shared_ptr keeps the Session
    // alive) plus any per-click data computed up front, like the selection
    // snapshot text.
    void open_context_menu(jtui::PointF pos) {
        const auto [lo_abs, lo_c, hi_abs, hi_c] = normalised_selection_abs();
        const bool has_selection =
            (lo_abs != hi_abs) || (lo_c != hi_c);

        // Pre-compute the selected text NOW (captured by value into the
        // copy / paste-selection lambdas). The selection itself lives on
        // the widget, which dies during the rebuild — so capturing it by
        // reference would dangle just like `[this]`.
        std::string selection_text;
        if (has_selection) selection_text = collect_selection_text();
        auto session = session_;  // shared_ptr by value, outlives rebuild

        std::vector<MenuItem> items;
        const bool connected = session
            && session->ssh().state() == SshState::Connected;
        items.push_back(MenuItem{tr("menu.copy"),
                                   tr("menu.shortcut_copy"),
                                   [selection_text]() {
                                       if (!selection_text.empty())
                                           write_clipboard_text(selection_text);
                                   },
                                   has_selection, false});
        items.push_back(MenuItem{tr("menu.paste"),
                                   tr("menu.shortcut_paste"),
                                   [session]() {
                                       if (!session) return;
                                       paste_clipboard_to_ssh(session->ssh());
                                   },
                                   connected, false});
        items.push_back(MenuItem{tr("menu.paste_selection"),
                                   {},
                                   [session, selection_text]() {
                                       if (!session || selection_text.empty()) return;
                                       session->ssh().write(selection_text);
                                   },
                                   connected && has_selection, false});
        items.push_back(MenuItem{{}, {}, {}, true, true});  // separator
        items.push_back(MenuItem{tr("menu.find"),
                                   tr("menu.shortcut_find"),
                                   []() { TerminalFindState::open(); },
                                   true, false});
        items.push_back(MenuItem{{}, {}, {}, true, true});  // separator
        items.push_back(MenuItem{tr("menu.zoom_in"),
                                   tr("menu.shortcut_zoom_in"),
                                   [session]() {
                                       if (session)
                                           bump_font_size(*session, +1.0F);
                                   },
                                   true, false});
        items.push_back(MenuItem{tr("menu.zoom_out"),
                                   tr("menu.shortcut_zoom_out"),
                                   [session]() {
                                       if (session)
                                           bump_font_size(*session, -1.0F);
                                   },
                                   true, false});
        items.push_back(MenuItem{tr("menu.zoom_reset"),
                                   tr("menu.shortcut_zoom_reset"),
                                   [session]() {
                                       if (session)
                                           session->set_terminal_font_size(
                                               kDefaultFontSize);
                                   },
                                   true, false});
        items.push_back(MenuItem{{}, {}, {}, true, true});
        items.push_back(MenuItem{tr("menu.clear_buffer"), {},
                                   [session]() {
                                       if (session)
                                           session->terminal().clear();
                                   },
                                   true, false});

        ContextMenuState::open(pos, std::move(items));
    }

    // Free helper used by the menu lambdas — bumps the session's font_size
    // by `delta`, clamped to [8, 32]. No-op if the new value equals the
    // current. Keeping the logic in one place so the menu and the keyboard
    // shortcut path don't drift.
    static void bump_font_size(Session& session, float delta) {
        const float cur = session.terminal_font_size();
        const float next = std::clamp(cur + delta, 8.0F, 32.0F);
        if (next == cur) return;
        session.set_terminal_font_size(next);
    }

    // Static so the menu can use it from a session-only capture (no `this`
    // dependency). Reads clipboard, normalises CRLF, writes to the session's
    // SSH channel.
    static void paste_clipboard_to_ssh(SshSession& ssh) {
        std::string text = read_clipboard_text();
        if (text.empty()) return;
        std::string norm;
        norm.reserve(text.size());
        for (std::size_t i = 0; i < text.size(); ++i) {
            const char ch = text[i];
            if (ch == '\r') {
                if (i + 1 < text.size() && text[i + 1] == '\n') continue;
                norm.push_back('\n');
            } else {
                norm.push_back(ch);
            }
        }
        ssh.write(norm);
    }

    // Walk the current selection and gather the text. Used both by do_copy
    // (which writes to the clipboard) and at right-click time to snapshot
    // the selection into the menu lambdas (which run after the widget that
    // owned the selection has been destroyed by the menu-open rebuild).
    [[nodiscard]] std::string collect_selection_text() const {
        std::string out;
        if (session_ == nullptr) return out;
        const auto [lo_abs, lo_c, hi_abs, hi_c] = normalised_selection_abs();
        if (lo_abs == hi_abs && lo_c == hi_c) return out;

        auto& term = session_->terminal();
        const std::int64_t pushed =
            static_cast<std::int64_t>(term.total_rows_pushed());
        const int max_off = term.scrollback_lines();

        // 按 abs 行遍历;同一个 offset 对应的 snapshot 可以拿到 rows 行,
        // 所以缓存最近一次 snapshot,abs_r 落在它的覆盖范围内就直接复用,
        // 跨范围时换一份。snapshot_at(offset) 的 viewport 行 0 对应 abs
        // 行 (pushed - offset),最多覆盖 snap.rows 行(到 pushed - offset
        // + snap.rows - 1)。
        TerminalState::Frame snap{};
        std::int64_t snap_top_abs = 0;  // snap 的 row 0 对应的 abs 行号
        bool snap_valid = false;

        for (std::int64_t abs_r = lo_abs; abs_r <= hi_abs; ++abs_r) {
            // 需要换 snapshot 吗? 当前 snap 覆盖 [snap_top_abs,
            // snap_top_abs + snap.rows)。
            if (!snap_valid
                || abs_r < snap_top_abs
                || abs_r >= snap_top_abs + snap.rows) {
                // 计算需要的 offset。abs_r >= pushed → live(offset=0);
                // 否则 offset = pushed - abs_r。再用这个 offset 取 snapshot,
                // 该 snap 顶行 abs = (pushed - clamped_off)。
                int wanted_off = 0;
                if (abs_r < pushed) {
                    const std::int64_t off64 = pushed - abs_r;
                    if (off64 > static_cast<std::int64_t>(max_off)) {
                        // scrollback 已经把这条行顶掉了,跳过 — 选区会出
                        // 现"空白行",但不写入伪造内容。
                        if (abs_r < hi_abs) out.push_back('\n');
                        continue;
                    }
                    wanted_off = static_cast<int>(off64);
                }
                snap = term.snapshot_at(wanted_off);
                if (snap.cells.empty() || snap.cols <= 0 || snap.rows <= 0) {
                    snap_valid = false;
                    if (abs_r < hi_abs) out.push_back('\n');
                    continue;
                }
                snap_top_abs = pushed - static_cast<std::int64_t>(wanted_off);
                snap_valid = true;
            }
            const int view_r = static_cast<int>(abs_r - snap_top_abs);
            if (view_r < 0 || view_r >= snap.rows) {
                if (abs_r < hi_abs) out.push_back('\n');
                continue;
            }
            const int col_lo = (abs_r == lo_abs) ? lo_c : 0;
            const int col_hi = (abs_r == hi_abs)
                ? std::min(hi_c, snap.cols - 1)
                : (snap.cols - 1);
            int last_glyph = col_lo - 1;
            for (int cc = col_lo; cc <= col_hi && cc < snap.cols; ++cc) {
                const TermCell& cell =
                    snap.cells[static_cast<std::size_t>(view_r) * snap.cols + cc];
                if (cell.ch != 0 && cell.ch != U' ') last_glyph = cc;
            }
            for (int cc = col_lo;
                 cc <= col_hi && cc <= last_glyph && cc < snap.cols; ++cc) {
                const TermCell& cell =
                    snap.cells[static_cast<std::size_t>(view_r) * snap.cols + cc];
                if (cell.ch == 0) continue;
                encode_utf8(cell.ch, out);
            }
            // wrap 接续行判断:行 abs_r+1 如果是 auto-wrap 来的(abs_r 写满
            // 行尾触发),逻辑上跟 abs_r 是同一行 — 不插 \n,直接拼接
            // (abs_r 的 trailing space 已经被 last_glyph 跳过)。
            // 仅对 live grid 范围有效(is_row_wrapped 只
            // 看 live row;scrollback 没保留 wrap 信息,退回普通 \n 行为)。
            if (abs_r < hi_abs) {
                bool next_wrapped = false;
                const std::int64_t next_abs = abs_r + 1;
                if (next_abs >= pushed) {
                    const int live_row = static_cast<int>(next_abs - pushed);
                    next_wrapped = term.is_row_wrapped(live_row);
                }
                if (!next_wrapped) out.push_back('\n');
            }
        }
        return out;
    }

    // Paste the currently selected terminal text directly into the SSH
    // channel without round-tripping through the system clipboard.
    void do_paste_selection() {
        if (session_ == nullptr) return;
        const std::string text = collect_selection_text();
        if (!text.empty()) session_->ssh().write(text);
    }

    // Bump font size on the SESSION (not the widget) and force a PTY
    // resize next tick. Reads through font_size() so the keyboard
    // shortcut and the menu path agree on the source of truth.
    void zoom_font(float delta) {
        if (session_ == nullptr) return;
        const float cur = session_->terminal_font_size();
        const float next = std::clamp(cur + delta, 8.0F, 32.0F);
        if (next == cur) return;
        session_->set_terminal_font_size(next);
        last_cols_ = 0;
        last_rows_ = 0;
        mark_dirty(jtui::DirtyFlags::Paint);
    }

    void zoom_font_reset() {
        if (session_ == nullptr) return;
        if (session_->terminal_font_size() == kDefaultFontSize) return;
        session_->set_terminal_font_size(kDefaultFontSize);
        last_cols_ = 0;
        last_rows_ = 0;
        mark_dirty(jtui::DirtyFlags::Paint);
    }

    [[nodiscard]] float font_size() const noexcept {
        return (session_ != nullptr)
                   ? session_->terminal_font_size()
                   : kDefaultFontSize;
    }

    // Pixel position → cell (row, col), clamped to grid bounds.
    [[nodiscard]] std::pair<int, int> pos_to_cell(jtui::PointF p) const noexcept {
        constexpr float kPad = 12.0F;
        const float fs = font_size();
        const float kCellW = fs * 0.55F;
        const float kLineH = fs * 1.385F;
        const jtui::RectF f = frame();
        const auto [cols, rows] = compute_grid();
        if (cols <= 0 || rows <= 0) return {0, 0};
        const float dx = p.x - (f.x + kPad);
        const float dy = p.y - (f.y + kPad);
        int col = static_cast<int>(dx / kCellW);
        int row = static_cast<int>(dy / kLineH);
        if (col < 0) col = 0;
        if (row < 0) row = 0;
        if (col >= cols) col = cols - 1;
        if (row >= rows) row = rows - 1;
        return {row, col};
    }

    // 滚动位置写回 Session — rebuild 后新 widget 构造时读回来,避免视
    // 图跳回 live tail / 横向跳回左对齐。两个 offset 都用 atomic int,写
    // 操作只设 widget 字段 + 同步 atomic,没锁开销。
    void set_scrollback_offset_(int v) noexcept {
        scrollback_offset_ = v;
        if (session_ != nullptr)
            session_->set_terminal_scrollback_offset(v);
    }
    // const — paint() 里 clamp h_scroll_offset_ 需要走这里,所以本函数
    // 也走 const 路径(scrollback_offset_/h_scroll_offset_ 都标了 mutable
    // 或本身可写,shared_ptr<Session> 取地址不深 const)。
    void set_h_scroll_offset_(int v) const noexcept {
        h_scroll_offset_ = v;
        if (session_ != nullptr)
            session_->set_terminal_h_scroll_offset(v);
    }

    // 选区状态镜像到 Session — 右键菜单 / 主题切换都会重建整窗,新
    // TerminalView 构造时从 Session 读回这份状态。所以每次选区字段变
    // 化后都要调一下,否则 rebuild 后高亮丢失。
    void sync_selection_to_session_() noexcept {
        if (session_ == nullptr) return;
        Session::TerminalSelection s;
        s.anchor_abs_row = sel_anchor_abs_row_;
        s.anchor_col = sel_anchor_col_;
        s.cursor_abs_row = sel_cursor_abs_row_;
        s.cursor_col = sel_cursor_col_;
        s.has_anchor = has_anchor_;
        session_->set_terminal_selection(s);
    }

    // 把 anchor / cursor 排成 reading order (top-left → bottom-right),
    // 行号是绝对行号 (TerminalState::total_rows_pushed() 体系)。
    [[nodiscard]] std::tuple<std::int64_t, int, std::int64_t, int>
    normalised_selection_abs() const noexcept {
        std::int64_t lo_r = sel_anchor_abs_row_;
        int lo_c = sel_anchor_col_;
        std::int64_t hi_r = sel_cursor_abs_row_;
        int hi_c = sel_cursor_col_;
        if (lo_r > hi_r || (lo_r == hi_r && lo_c > hi_c)) {
            std::swap(lo_r, hi_r);
            std::swap(lo_c, hi_c);
        }
        return {lo_r, lo_c, hi_r, hi_c};
    }

    // viewport row r (0-based,以当前 scrollback_offset_ 为前提) 对应的
    // 绝对行号。live grid 顶端的 r=0 (offset=0) 等于 total_rows_pushed。
    [[nodiscard]] std::int64_t abs_row_at_view(int r) const noexcept {
        if (session_ == nullptr) return 0;
        return static_cast<std::int64_t>(
                   session_->terminal().total_rows_pushed())
            + static_cast<std::int64_t>(r)
            - static_cast<std::int64_t>(scrollback_offset_);
    }

    // 给当前 viewport 中行 view_r 算它在 [lo_abs..hi_abs] 选区内覆盖的
    // 列段,落在 viewport 外或者不在选区中则返回 nullopt。snap_cols 用来
    // clamp 段的上限。
    [[nodiscard]] std::optional<std::pair<int, int>>
    selection_segment_for_view_row(int view_r, int snap_cols,
                                    std::int64_t lo_abs, int lo_c,
                                    std::int64_t hi_abs, int hi_c)
        const noexcept {
        if (snap_cols <= 0) return std::nullopt;
        const std::int64_t abs_r = abs_row_at_view(view_r);
        if (abs_r < lo_abs || abs_r > hi_abs) return std::nullopt;
        int seg_lo = 0;
        int seg_hi = snap_cols - 1;
        if (lo_abs == hi_abs) {
            seg_lo = lo_c;
            seg_hi = hi_c;
        } else if (abs_r == lo_abs) {
            seg_lo = lo_c;
        } else if (abs_r == hi_abs) {
            seg_hi = hi_c;
        }
        if (seg_lo < 0) seg_lo = 0;
        if (seg_hi >= snap_cols) seg_hi = snap_cols - 1;
        if (seg_lo > seg_hi) return std::nullopt;
        return std::make_pair(seg_lo, seg_hi);
    }

    // Copy selected cells to the system clipboard.
    void do_copy() {
        const std::string text = collect_selection_text();
        if (!text.empty()) write_clipboard_text(text);
    }

    // Paste clipboard text into the SSH channel.
    void do_paste() {
        if (session_ == nullptr) return;
        paste_clipboard_to_ssh(session_->ssh());
    }

    // Block-element sub-rect (Unicode 2580-2595). x/y/w/h as fractions of
    // the cell; alpha for shaded blocks. nullopt = not a block char.
    struct BlockSubRect {
        float x_pct, y_pct, w_pct, h_pct, alpha;
    };
    static std::optional<BlockSubRect> block_char_subrect(char32_t cp) noexcept {
        switch (cp) {
        case U'▀': return BlockSubRect{0.0F, 0.0F,    1.0F, 0.5F,    1.0F};   // ▀
        case U'▁': return BlockSubRect{0.0F, 7.0F/8,  1.0F, 1.0F/8,  1.0F};   // ▁
        case U'▂': return BlockSubRect{0.0F, 6.0F/8,  1.0F, 2.0F/8,  1.0F};   // ▂
        case U'▃': return BlockSubRect{0.0F, 5.0F/8,  1.0F, 3.0F/8,  1.0F};   // ▃
        case U'▄': return BlockSubRect{0.0F, 0.5F,    1.0F, 0.5F,    1.0F};   // ▄
        case U'▅': return BlockSubRect{0.0F, 3.0F/8,  1.0F, 5.0F/8,  1.0F};   // ▅
        case U'▆': return BlockSubRect{0.0F, 2.0F/8,  1.0F, 6.0F/8,  1.0F};   // ▆
        case U'▇': return BlockSubRect{0.0F, 1.0F/8,  1.0F, 7.0F/8,  1.0F};   // ▇
        case U'█': return BlockSubRect{0.0F, 0.0F,    1.0F, 1.0F,    1.0F};   // █
        case U'▉': return BlockSubRect{0.0F, 0.0F,    7.0F/8, 1.0F,  1.0F};   // ▉
        case U'▊': return BlockSubRect{0.0F, 0.0F,    6.0F/8, 1.0F,  1.0F};   // ▊
        case U'▋': return BlockSubRect{0.0F, 0.0F,    5.0F/8, 1.0F,  1.0F};   // ▋
        case U'▌': return BlockSubRect{0.0F, 0.0F,    0.5F, 1.0F,    1.0F};   // ▌
        case U'▍': return BlockSubRect{0.0F, 0.0F,    3.0F/8, 1.0F,  1.0F};   // ▍
        case U'▎': return BlockSubRect{0.0F, 0.0F,    2.0F/8, 1.0F,  1.0F};   // ▎
        case U'▏': return BlockSubRect{0.0F, 0.0F,    1.0F/8, 1.0F,  1.0F};   // ▏
        case U'▐': return BlockSubRect{0.5F, 0.0F,    0.5F, 1.0F,    1.0F};   // ▐
        case U'░': return BlockSubRect{0.0F, 0.0F,    1.0F, 1.0F,    0.25F};  // ░
        case U'▒': return BlockSubRect{0.0F, 0.0F,    1.0F, 1.0F,    0.50F};  // ▒
        case U'▓': return BlockSubRect{0.0F, 0.0F,    1.0F, 1.0F,    0.75F};  // ▓
        case U'▔': return BlockSubRect{0.0F, 0.0F,    1.0F, 1.0F/8,  1.0F};   // ▔
        case U'▕': return BlockSubRect{7.0F/8, 0.0F,  1.0F/8, 1.0F,  1.0F};   // ▕
        default: return std::nullopt;
        }
    }

    static void encode_utf8(char32_t cp, std::string& out) {
        if (cp < 0x80) {
            out.push_back(static_cast<char>(cp));
        } else if (cp < 0x800) {
            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp < 0x10000) {
            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp < 0x110000) {
            out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    }

    // Cell-aware color resolver. Routes truecolor cells (TermColor::Rgb) to
    // their sidecar RGB; everything else falls through to the palette
    // resolver below.
    static jtui::Color resolve_cell_color(const TermCell& cell, bool is_fg,
                                            const jtui::theme::SemanticColor& c) {
        const TermColor tc = is_fg ? cell.fg : cell.bg;
        if (tc == TermColor::Rgb) {
            const TermRgb& rgb = is_fg ? cell.fg_rgb : cell.bg_rgb;
            return jtui::Color{
                static_cast<float>(rgb.r) / 255.0F,
                static_cast<float>(rgb.g) / 255.0F,
                static_cast<float>(rgb.b) / 255.0F,
                1.0F};
        }
        return resolve_color(tc, is_fg, c);
    }

    // xterm 256-color palette → concrete Color. Default folds back to theme
    // tokens so light/dark mode stays readable. Slots 0-15 use canonical
    // xterm-color values (work on both backgrounds). Slots 16-231 are the
    // 6×6×6 RGB cube, 232-255 the 24-step grayscale ramp.
    static jtui::Color resolve_color(TermColor tc, bool is_fg,
                                      const jtui::theme::SemanticColor& c) {
        const std::uint16_t idx = static_cast<std::uint16_t>(tc);
        if (idx >= 256) {
            // Dark 主题下默认前景比 c.text_primary 略灰,跟主流终端体感一致
            // (Win Terminal #CCCCCC / iTerm2 #C7C7C7 / VSCode #CCCCCC),长时
            // 间盯屏不刺眼。Light 主题保留主题原色 — 浅底深字本来就柔,无需
            // 再调。仅前景生效;背景仍走 c.bg_base 跟 widget 主题统一。
            if (is_fg
                && jtui::theme::Theme::mode()
                       == jtui::theme::ThemeMode::Dark) {
                return jtui::Color{0.80F, 0.80F, 0.80F, 1.0F};
            }
            return is_fg ? c.text_primary : c.bg_base;
        }
        if (idx < 16) {
            // Standard xterm 16-color palette.
            struct Rgb { float r, g, b; };
            static constexpr Rgb kAnsi16[16] = {
                {0.000F, 0.000F, 0.000F},  // Black
                {0.804F, 0.000F, 0.000F},  // Red
                {0.000F, 0.804F, 0.000F},  // Green
                {0.804F, 0.804F, 0.000F},  // Yellow
                {0.000F, 0.000F, 0.933F},  // Blue
                {0.804F, 0.000F, 0.804F},  // Magenta
                {0.000F, 0.804F, 0.804F},  // Cyan
                {0.898F, 0.898F, 0.898F},  // White
                {0.502F, 0.502F, 0.502F},  // BrightBlack
                {1.000F, 0.000F, 0.000F},  // BrightRed
                {0.000F, 1.000F, 0.000F},  // BrightGreen
                {1.000F, 1.000F, 0.000F},  // BrightYellow
                {0.361F, 0.361F, 1.000F},  // BrightBlue
                {1.000F, 0.000F, 1.000F},  // BrightMagenta
                {0.000F, 1.000F, 1.000F},  // BrightCyan
                {1.000F, 1.000F, 1.000F},  // BrightWhite
            };
            const Rgb& p = kAnsi16[idx];
            return jtui::Color{p.r, p.g, p.b, 1.0F};
        }
        if (idx < 232) {
            // 6×6×6 RGB cube. Component values are xterm's standard
            // [0, 95, 135, 175, 215, 255] for steps 0..5.
            static constexpr int kStep[6] = {0, 95, 135, 175, 215, 255};
            const int cube = idx - 16;
            const int r = kStep[(cube / 36) % 6];
            const int g = kStep[(cube / 6) % 6];
            const int b = kStep[cube % 6];
            return jtui::Color{
                static_cast<float>(r) / 255.0F,
                static_cast<float>(g) / 255.0F,
                static_cast<float>(b) / 255.0F,
                1.0F};
        }
        // 232-255: grayscale ramp. xterm uses 8 + 10*(idx-232).
        const int gray = 8 + 10 * (idx - 232);
        const float v = static_cast<float>(gray) / 255.0F;
        return jtui::Color{v, v, v, 1.0F};
    }

    static constexpr float kDefaultFontSize = 16.0F;

    std::shared_ptr<Session> session_;
    mutable std::uint64_t last_gen_{0};
    int last_cols_{0};
    int last_rows_{0};

    // Cached font size — used by tick() to detect when the session-stored
    // font size changed (menu zoom path) so we can repaint + re-negotiate
    // PTY size without an explicit observer.
    mutable float last_font_size_ {kDefaultFontSize};

    // 横向滚动偏移(cell 单位)。reflow 后长行的 cell 数可能 > view_cols,
    // paint 从 cell h_scroll_offset_ 开始画。Shift+滚轮调整。
    // 由 paint 中 clamp 到 [0, max_row_width - view_cols]。0 = 左对齐(初始)。
    mutable int h_scroll_offset_ {0};

    // 滚动条 thumb hit-test 区域 + track 尺寸(paint 时存,on_event 用)。
    // mutable 因为 paint 是 const。v_track_rect_/h_track_rect_ 是完整 track
    // 矩形,给"track 空白处点击 → 同方向 PageUp/PageDown"用。
    mutable jtui::RectF v_thumb_rect_ {};
    mutable jtui::RectF h_thumb_rect_ {};
    mutable jtui::RectF v_track_rect_ {};
    mutable jtui::RectF h_track_rect_ {};
    mutable jtui::RectF reconnect_rect_ {};
    mutable float v_track_h_ {0.0F};
    mutable float h_track_w_ {0.0F};
    mutable int h_max_off_ {0};
    // thumb 拖拽态:鼠标按住 thumb 时进入,MouseUp 退出。
    bool v_dragging_ {false};
    bool h_dragging_ {false};
    float drag_start_y_ {0.0F};
    float drag_start_x_ {0.0F};
    int drag_start_v_off_ {0};
    int drag_start_h_off_ {0};

    // Scrollback view position (rows back from live tail). 0 = live.
    int scrollback_offset_ {0};

    // 选区锚点 / 光标 — 行号用 TerminalState::total_rows_pushed() 的绝对
    // 坐标(单调累加)。这样 scroll / scrollback 满载丢行 / 拖拽时 viewport
    // 移位 都不会让 anchor 失效。col 还是 viewport 列号(横向滚动 cell-grid
    // 下选区先简化:横向滚动期间不允许跨 h_offset 选,本期不处理)。
    // 空选区 = (sel_anchor_abs_row_ == sel_cursor_abs_row_ &&
    //          sel_anchor_col_ == sel_cursor_col_)。
    // has_anchor_ 首次 MouseDown 后置 true,给 Ctrl+左键扩展用 — 没 anchor
    // 时 Ctrl+左键退化成开新选区。
    std::int64_t sel_anchor_abs_row_ {0};
    int sel_anchor_col_ {0};
    std::int64_t sel_cursor_abs_row_ {0};
    int sel_cursor_col_ {0};
    bool has_anchor_ {false};
    bool selecting_ {false};

    // 拖拽过程最后一次鼠标位置 — tick() 用它判鼠标是否出了内容区上下
    // 边,触发边缘自动滚动。on_mouse_move 维护。
    jtui::PointF last_drag_pos_ {0.0F, 0.0F};

    // Last seen TerminalFindState::generation() — bumped on every find
    // mutation. tick() compares to trigger a repaint of the match
    // highlights without re-running the search.
    std::uint64_t last_find_gen_ {0};
};

}  // namespace jtcli
