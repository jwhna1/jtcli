#pragma once

#include <algorithm>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "app/clipboard.hpp"
#include "app/editor_state.hpp"
#include "app/i18n.hpp"
#include "app/log.hpp"
#include "app/terminal/terminal_state.hpp"
#include "jtui/jtui.hpp"

namespace jtcli {

// In-app 远端文件编辑器。全屏 modal,append 在 root 末尾保证 z-order。
//
// 设计 / 简化:
//   - buffer 来自 EditorState::content() (std::string),paint 时按 '\n' 切
//     成行渲染;keystroke 维护本地 lines_ + 光标,变化时 set_content 推
//     state。其它 modal 同步走 g_signal -> rebuild,这边因为编辑高频,
//     不走 rebuild —— EditorView 自己 mark_dirty(Paint) 即可,EditorState
//     的 signal 只用于「打开新文件 / 关闭」这种结构变更。
//   - 等宽字体 (Consolas) 渲染,光标用一根 1px 竖线。
//   - 选区暂不支持 (用户编辑器需求多样,选区+复制粘贴是后续工作)。
//   - Tab 键插入 4 个空格 (jtUI 的 wants_tab 正好用上)。
//   - 保存按钮 / Ctrl+S 都触发 EditorState::save_async。
//   - 关闭按钮 / Esc:dirty 时弹 ConfirmDialog 让用户决定保存/丢弃/取消。
class EditorView : public jtui::Widget {
public:
    EditorView(float window_w, float window_h)
        : window_w_{window_w}, window_h_{window_h} {
        // 初始 buffer 来自 state。loading 时 state.content 是空的,等
        // 加载完成 signal 触发 rebuild,新 EditorView 拿到新 content。
        load_lines_from_state_();
    }

    [[nodiscard]] std::string_view type_name() const noexcept override {
        return "EditorView";
    }
    [[nodiscard]] bool accepts_focus() const noexcept override { return true; }
    [[nodiscard]] bool wants_tab() const noexcept override {
        return enabled() && !EditorState::loading();
    }

    // IME 候选窗位置跟随光标 — jtUI 在 WM_IME_STARTCOMPOSITION 调本方法
    // 拿光标客户区坐标,ImmSetCompositionWindow 把输入法候选框定位到这里。
    // 返回光标 baseline 下方一点(跟系统输入法默认习惯一致)。
    [[nodiscard]] jtui::PointF ime_caret_position() const override {
        const auto br = body_rect_();
        const float num_w = kLineNoW;
        if (cur_row_ < scroll_row_
            || cur_row_ >= scroll_row_ + visible_rows_()
            || cur_row_ >= static_cast<int>(lines_.size())) {
            // 光标不在可见区,fallback 到 body 左上(IME 至少有个去处)
            return jtui::PointF{br.x + num_w, br.y};
        }
        float visual_x = 0.0F;
        if (cur_col_ > 0) {
            const auto& cline = lines_[static_cast<std::size_t>(cur_row_)];
            visual_x = visual_x_for_byte_(cline, cur_col_);
        }
        const float caret_x = br.x + num_w + visual_x;
        // baseline 下方:row 顶部 + line_h(让 IME 在光标下方一行)
        const float caret_y = br.y
            + static_cast<float>(cur_row_ - scroll_row_ + 1) * kLineH;
        return jtui::PointF{caret_x, caret_y};
    }

    // 给 main.cpp 的 Ctrl+V 全局 shortcut 调 — TextInput 走 append_char,
    // EditorView 走完整粘贴(剪贴板 → 选区替换 → 多行拆 \n)。jtUI 的
    // try_invoke_shortcut 先于 widget dispatch,如果 shortcut 不调它就被
    // 吞掉,EditorView 在 on_event 收不到 KeyEvent。
    void external_paste_clipboard() { paste_clipboard_(); mark_dirty(jtui::DirtyFlags::Paint); }
    void external_save_async() const { EditorState::save_async(); }
    void external_select_all() { select_all_(); mark_dirty(jtui::DirtyFlags::Paint); }
    void external_undo() { undo_(); mark_dirty(jtui::DirtyFlags::Paint); }

    bool tick(float /*delta*/) override {
        // state.content 跟本地 lines_ 是否一致 — 不一致(加载完成 / 外部
        // 修改)重新加载。dirty=false 才同步,避免覆盖用户当前编辑。
        if (!EditorState::dirty()) {
            const std::string& sc = EditorState::content();
            std::string local = compose_();
            if (local != sc) {
                load_lines_from_state_();
                cur_row_ = std::min<int>(cur_row_, static_cast<int>(lines_.size()) - 1);
                if (cur_row_ < 0) cur_row_ = 0;
                cur_col_ = std::min<int>(cur_col_,
                    cur_row_ < static_cast<int>(lines_.size())
                        ? static_cast<int>(lines_[cur_row_].size()) : 0);
                clamp_scroll_();
                mark_dirty(jtui::DirtyFlags::Paint);
            }
        }
        // 「保存并关闭」按下后,等 save_async 完成 (dirty=false &&
        // !save_in_flight) 后自动关闭。期间错误也终止 (避免 save 失败
        // 还自动关把改动丢了)。
        if (pending_close_after_save_) {
            if (!EditorState::error().empty()) {
                pending_close_after_save_ = false;  // save 失败,留在编辑器
            } else if (!EditorState::dirty()
                       && !EditorState::save_in_flight()) {
                pending_close_after_save_ = false;
                EditorState::close();
            }
        }
        return true;
    }

    void on_click(jtui::PointF p) override {
        if (mouse_dragged_) {
            mouse_dragged_ = false;
            return;
        }

        // Inline 右键菜单优先级最高 — 点菜单内的 item 触发,点外面关菜单。
        if (ctx_menu_open_) {
            const auto card = ctx_menu_rect_();
            if (!card.contains(p)) {
                close_context_menu_();
                return;
            }
            auto items = ctx_menu_build_items_();
            for (int i = 0; i < static_cast<int>(items.size()); ++i) {
                if (items[static_cast<std::size_t>(i)].separator) continue;
                if (!items[static_cast<std::size_t>(i)].enabled) continue;
                if (ctx_item_rect_(i).contains(p)) {
                    auto cb = items[static_cast<std::size_t>(i)].on_click;
                    close_context_menu_();
                    if (cb) cb();
                    return;
                }
            }
            return;  // 菜单内但没命中 item
        }

        // Close-confirm 面板优先 — 打开时所有 click 都给它处理。
        if (close_confirm_open_) {
            const auto card = confirm_card_rect_();
            if (confirm_save_btn_().contains(p)) {
                // 「保存并关闭」 — 触发 save,完成后 close。简化:同步等
                // save_async 完成会复杂,直接 save_async + 关闭面板,关闭
                // 留给用户保存完后再点(状态栏会显示「saved」)。
                EditorState::save_async();
                close_confirm_open_ = false;
                pending_close_after_save_ = true;
                mark_dirty(jtui::DirtyFlags::Paint);
                return;
            }
            if (confirm_discard_btn_().contains(p)) {
                close_confirm_open_ = false;
                EditorState::close();
                return;
            }
            if (confirm_cancel_btn_().contains(p)
                || !card.contains(p)) {
                close_confirm_open_ = false;
                mark_dirty(jtui::DirtyFlags::Paint);
                return;
            }
            return;  // 面板内部其它点击吃掉
        }

        // Title bar 区域:保存 / 关闭 按钮
        if (save_btn_rect_().contains(p)) {
            EditorState::save_async();
            return;
        }
        if (close_btn_rect_().contains(p)) {
            attempt_close_();
            return;
        }
        if (!card_rect_().contains(p)) {
            attempt_close_();
            return;
        }
        // 点 card 内任意区域:回到主编辑模式 → 显式拿键盘焦点
        // (jtUI 默认 click 不设 focus,只 dispatch event,如果不显式
        // request_focus_,后续键盘事件全部漏掉,EditorView 看起来就像
        // 「不能输入」)。
        request_focus_();

        // 点 buffer 区域 → 移动光标
        const auto br = body_rect_();
        if (br.contains(p)) {
            const float rel_x = p.x - br.x - kLineNoW;
            const float rel_y = p.y - br.y;
            const int row = static_cast<int>(rel_y / kLineH) + scroll_row_;
            if (row >= 0 && row < static_cast<int>(lines_.size())) {
                cur_row_ = row;
                cur_col_ = locate_col_from_x_measured_(
                    lines_[static_cast<std::size_t>(row)], rel_x);
                mark_dirty(jtui::DirtyFlags::Paint);
            }
        }
    }

    // 行内 byte_pos → 像素 x。编辑器跟终端一样走 cell 坐标:
    // hit-test / 选区高亮 / 光标 / 文本绘制全部使用同一个 visual cell。
    [[nodiscard]] float visual_x_for_byte_(const std::string& line, int byte_pos) const {
        if (byte_pos <= 0 || line.empty()) return 0.0F;
        return static_cast<float>(visual_cells_for_byte_(line, byte_pos)) * kCellW;
    }

    // 鼠标点击反向:按 cell 半字符边界吸附,与绘制和复制共用同一坐标系。
    [[nodiscard]] int locate_col_from_x_measured_(const std::string& line, float x) const {
        if (line.empty() || x <= 0.0F) return 0;
        int bp = 0;
        int cells = 0;
        while (bp < static_cast<int>(line.size())) {
            const int next_bp = utf8_next_(line, bp);
            const char32_t cp = decode_utf8_at_(line, bp);
            const int w = visual_width_for_codepoint_(cp);
            const float mid_x = (static_cast<float>(cells) + static_cast<float>(w) * 0.5F)
                * kCellW;
            if (x < mid_x) return bp;
            cells += w;
            bp = next_bp;
        }
        return static_cast<int>(line.size());
    }

    // 鼠标点击反向 (cell 估算 fallback):用 cell-based 视觉宽度规则,
    // 半字符 hit-test。app 实例不可用时兜底。
    [[nodiscard]] int locate_col_from_x_(const std::string& line, float x) const {
        if (line.empty() || x <= 0.0F) return 0;
        int bp = 0;
        float vx = 0.0F;
        while (bp < static_cast<int>(line.size())) {
            const unsigned char b = static_cast<unsigned char>(
                line[static_cast<std::size_t>(bp)]);
            float char_w;
            int next_bp;
            if (b < 0x80) {
                char_w = kCellW;
                next_bp = bp + 1;
            } else {
                char_w = kCellW * 2.0F;
                next_bp = utf8_next_(line, bp);
            }
            if (x < vx + char_w * 0.5F) return bp;
            vx += char_w;
            bp = next_bp;
        }
        return static_cast<int>(line.size());
    }

    // 显式 request 键盘焦点 — jtUI 鼠标点击不会自动 set_focus,我们得
    // 主动从 widget 内 reach out 到 Window。
    void request_focus_() {
        auto* app = jtui::Application::instance();
        if (app == nullptr) return;
        const auto& wins = app->windows();
        if (wins.empty()) return;
        wins[0]->set_focused_widget(this);
    }

    // 注意:不再 override on_text_input(char) — jtUI 的 widget.hpp 默认
    // on_event 把 TextInputEvent 转给 on_text_input(char) 时只取 code_point
    // 低 8 位,中文 (code_point > 0xFF) 直接被丢掉 + ASCII 也走 widget.hpp
    // 默认路径而不是我们的 on_event。统一在 on_event 里处理 TextInputEvent
    // 拿完整 char32_t,然后 UTF-32 → UTF-8 写进 buffer。

    bool on_key_down(std::int32_t vk) override {
        if (EditorState::loading()) return true;

        // Ctrl 修饰 — jtUI 的 on_key_down 不带 modifier 参数,所以这里
        // 不能直接判 Ctrl+S。改在 on_event 里识别 ctrl,但 jtUI 一般
        // dispatch_key_down 也走 on_event 链,我们在那边处理 Ctrl。
        // 这里仅处理无修饰键。
        // 输入 / 删除类操作:有选区先 delete_selection_ 再做单字符操作。
        // 方向键 / Home/End:无 Shift 时清选区(简化 Windows 习惯);Shift+
        // 方向键扩选目前未在 on_key_down 实现(jtUI 这层 vk 不带 modifier),
        // 用 Ctrl+A 全选 / 鼠标拖选作为替代。
        switch (vk) {
        case 0x08: {                                 // Backspace
            // 诊断:用户报告 BS "删后面标点也吞一位"。dump 状态+前后字符
            // 16 进制方便定位是不是双触发 / cur_col_ 越界 / utf8_prev 错位。
            const std::size_t r = static_cast<std::size_t>(
                std::max(0, std::min(cur_row_, static_cast<int>(lines_.size()) - 1)));
            const std::string& dl = r < lines_.size() ? lines_[r] : std::string{};
            auto hex = [](const std::string& s, int lo, int hi) {
                std::string out;
                lo = std::max(0, lo); hi = std::min(hi, static_cast<int>(s.size()));
                for (int i = lo; i < hi; ++i) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "%02X ",
                                  static_cast<unsigned>(static_cast<unsigned char>(s[i])));
                    out += buf;
                }
                return out;
            };
            LOG_INFO(std::string{"ED-BS pre row="} + std::to_string(cur_row_)
                     + " col=" + std::to_string(cur_col_)
                     + " len=" + std::to_string(dl.size())
                     + " has_sel=" + (has_selection_() ? "1" : "0")
                     + " anchor=" + std::to_string(sel_anchor_row_)
                     + "/" + std::to_string(sel_anchor_col_)
                     + " bytes[" + std::to_string(std::max(0, cur_col_ - 4))
                     + "," + std::to_string(std::min<int>(static_cast<int>(dl.size()),
                                                          cur_col_ + 4)) + ")="
                     + hex(dl, cur_col_ - 4, cur_col_ + 4));
            push_undo_();
            if (has_selection_()) delete_selection_();
            else backspace_();
            const std::size_t r2 = static_cast<std::size_t>(
                std::max(0, std::min(cur_row_, static_cast<int>(lines_.size()) - 1)));
            const std::string& dl2 = r2 < lines_.size() ? lines_[r2] : std::string{};
            LOG_INFO(std::string{"ED-BS post row="} + std::to_string(cur_row_)
                     + " col=" + std::to_string(cur_col_)
                     + " len=" + std::to_string(dl2.size())
                     + " bytes[" + std::to_string(std::max(0, cur_col_ - 4))
                     + "," + std::to_string(std::min<int>(static_cast<int>(dl2.size()),
                                                          cur_col_ + 4)) + ")="
                     + hex(dl2, cur_col_ - 4, cur_col_ + 4));
            break;
        }
        case 0x2E:                                   // Delete
            push_undo_();
            if (has_selection_()) delete_selection_();
            else delete_forward_();
            break;
        case 0x0D:                                   // Enter
            push_undo_();
            if (has_selection_()) delete_selection_();
            insert_newline_();
            break;
        case 0x09:                                   // Tab → 4 空格
            push_undo_();
            if (has_selection_()) delete_selection_();
            insert_chars_("    ");
            break;
        case 0x25:                                   // Left
            clear_selection_();
            if (cur_row_ < static_cast<int>(lines_.size())) {
                cur_col_ = utf8_prev_(lines_[static_cast<std::size_t>(cur_row_)],
                                       cur_col_);
            }
            break;
        case 0x27:                                   // Right
            clear_selection_();
            if (cur_row_ < static_cast<int>(lines_.size())) {
                cur_col_ = utf8_next_(lines_[static_cast<std::size_t>(cur_row_)],
                                       cur_col_);
            }
            break;
        case 0x26:                                   // Up
            clear_selection_();
            if (cur_row_ > 0) {
                --cur_row_;
                cur_col_ = clamp_byte_to_boundary_(
                    lines_[static_cast<std::size_t>(cur_row_)], cur_col_);
            }
            break;
        case 0x28:                                   // Down
            clear_selection_();
            if (cur_row_ + 1 < static_cast<int>(lines_.size())) {
                ++cur_row_;
                cur_col_ = clamp_byte_to_boundary_(
                    lines_[static_cast<std::size_t>(cur_row_)], cur_col_);
            }
            break;
        case 0x24:                                   // Home
            clear_selection_();
            cur_col_ = 0;
            break;
        case 0x23:                                   // End
            clear_selection_();
            cur_col_ = line_len_(cur_row_);
            break;
        case 0x21:                                   // PgUp
            clear_selection_();
            cur_row_ = std::max(0, cur_row_ - 20);
            cur_col_ = clamp_byte_to_boundary_(
                lines_[static_cast<std::size_t>(cur_row_)], cur_col_);
            break;
        case 0x22:                                   // PgDn
            clear_selection_();
            cur_row_ = std::min<int>(static_cast<int>(lines_.size()) - 1,
                                      cur_row_ + 20);
            cur_col_ = clamp_byte_to_boundary_(
                lines_[static_cast<std::size_t>(cur_row_)], cur_col_);
            break;
        case 0x1B:                                   // Esc
            if (ctx_menu_open_) {
                close_context_menu_();
            } else if (close_confirm_open_) {
                close_confirm_open_ = false;
                mark_dirty(jtui::DirtyFlags::Paint);
            } else {
                attempt_close_();
            }
            return true;
        default: return false;
        }
        ensure_cursor_visible_();
        flush_to_state_();
        mark_dirty(jtui::DirtyFlags::Paint);
        return true;
    }

    bool on_event(jtui::Event& ev) override {
        jtui::EventBase& base = jtui::event_base(ev);

        // TextInputEvent — 完整 UTF-32 码点。中英文都走这里,自己拼 UTF-8
        // 写进 buffer。避开 jtUI 默认 widget on_event 的 code_point > 0xFF
        // 丢弃逻辑。
        if (auto* text = std::get_if<jtui::TextInputEvent>(&ev)) {
            if (base.phase == jtui::EventPhase::Target) {
                LOG_INFO(std::string{"ED-EV TextInput cp=0x"}
                         + [](char32_t v) {
                               char b[12];
                               std::snprintf(b, sizeof(b), "%X", static_cast<unsigned>(v));
                               return std::string{b};
                           }(text->code_point));
                if (close_confirm_open_) { base.handled = true; return true; }
                if (EditorState::loading() || EditorState::save_in_flight()) {
                    base.handled = true;
                    return true;
                }
                insert_codepoint_(text->code_point);
                flush_to_state_();
                mark_dirty(jtui::DirtyFlags::Paint);
                base.handled = true;
                return true;
            }
        }

        // KeyEvent:Ctrl+A/C/V/X/S 全部接管。Capture phase 优先抢,确保
        // 即使 jtUI 别处的 shortcut 注册了 Ctrl+V (面向 TextInput) 也不
        // 会让 EditorView focus 时拦截不到 — KeyEvent 在 dispatch 链上,
        // 我们 Target/Bubble 两阶段都尝试 handle。
        if (auto* key = std::get_if<jtui::KeyEvent>(&ev)) {
            if (key->kind == jtui::EventKind::KeyDown
                && (base.phase == jtui::EventPhase::Target
                    || base.phase == jtui::EventPhase::Bubble)) {
                LOG_INFO(std::string{"ED-EV KeyDown vk=0x"}
                         + [](std::int32_t v) {
                               char b[12];
                               std::snprintf(b, sizeof(b), "%X", static_cast<unsigned>(v));
                               return std::string{b};
                           }(key->key_code)
                         + " ctrl=" + (key->ctrl ? "1" : "0")
                         + " phase="
                         + (base.phase == jtui::EventPhase::Target ? "T" : "B"));
                if (key->ctrl && !close_confirm_open_) {
                    bool consumed = false;
                    bool need_flush = false;
                    switch (key->key_code) {
                    case 'A':
                        select_all_();
                        consumed = true;
                        break;
                    case 'C':
                        copy_selection_();
                        consumed = true;
                        break;
                    case 'X':
                        if (!EditorState::loading() && !EditorState::save_in_flight()) {
                            cut_selection_();
                            need_flush = false;  // cut_selection 自己 flush
                        }
                        consumed = true;
                        break;
                    case 'V':
                        paste_clipboard_();  // 自己 flush
                        consumed = true;
                        break;
                    case 'S':
                        EditorState::save_async();
                        consumed = true;
                        break;
                    case 'Z':
                        undo_();
                        consumed = true;
                        break;
                    default:
                        break;
                    }
                    if (consumed) {
                        if (need_flush) flush_to_state_();
                        ensure_cursor_visible_();
                        mark_dirty(jtui::DirtyFlags::Paint);
                        base.handled = true;
                        return true;
                    }
                }
            }
        }

        if (auto* m = std::get_if<jtui::MouseEvent>(&ev)) {
            // 鼠标滚轮垂直滚动。
            if (m->kind == jtui::EventKind::MouseWheel
                && base.phase == jtui::EventPhase::Target) {
                const int step = (m->wheel_delta > 0.0F) ? -3 : 3;
                scroll_row_ = std::max(0, scroll_row_ + step);
                clamp_scroll_();
                mark_dirty(jtui::DirtyFlags::Paint);
                base.handled = true;
                return true;
            }
            // 滚动条交互(优先级在 selection 之前,因为 thumb / track 在 body
            // rect 内右边一条)。thumb hit → 启动拖动;track 非 thumb hit →
            // page-jump 跳转 click 位置对应的 scroll_row_。
            if (m->kind == jtui::EventKind::MouseDown
                && m->button == jtui::MouseButton::Left
                && base.phase == jtui::EventPhase::Target
                && !close_confirm_open_
                && !ctx_menu_open_) {
                const auto thumb = scrollbar_thumb_rect_();
                const auto track = scrollbar_track_rect_();
                if (thumb.width > 0.0F && thumb.contains(m->position)) {
                    sb_dragging_ = true;
                    sb_drag_thumb_offset_y_ = m->position.y - thumb.y;
                    base.handled = true;
                    return true;
                }
                if (track.contains(m->position)) {
                    // 点 track 空白 → 把 thumb 中心移到 click 位置
                    const float ratio = (m->position.y - track.y) / track.height;
                    const int total = static_cast<int>(lines_.size());
                    const int max_row = std::max(0, total - visible_rows_());
                    scroll_row_ = static_cast<int>(
                        std::max(0.0F, std::min(1.0F, ratio))
                            * static_cast<float>(max_row));
                    clamp_scroll_();
                    mark_dirty(jtui::DirtyFlags::Paint);
                    base.handled = true;
                    return true;
                }
            }

            // 左键 MouseDown — 设 anchor + cur,启动 dragging 让 on_mouse_move
            // 更新 cur 产生选区。
            // 重要:菜单打开时跳过 selection 重置 — 让事件 fall through 到
            // on_click,由 ctx_menu 分支命中 item cb。否则用户右键开菜单
            // (此时已有选区),左键点菜单的「复制」item 时,我们先把 anchor
            // 重设到点击位置 → 选区丢失 → cb 调 copy_selection_ has_selection_
            // 已经 false 早退,看着像「菜单不工作」。
            if (m->kind == jtui::EventKind::MouseDown
                && m->button == jtui::MouseButton::Left
                && base.phase == jtui::EventPhase::Target
                && !close_confirm_open_
                && !ctx_menu_open_) {
                const auto br = body_rect_();
                if (br.contains(m->position)
                    && !EditorState::loading()) {
                    request_focus_();
                    const float rel_x = m->position.x - br.x - kLineNoW;
                    const float rel_y = m->position.y - br.y;
                    const int row = static_cast<int>(rel_y / kLineH) + scroll_row_;
                    if (row >= 0 && row < static_cast<int>(lines_.size())) {
                        const int new_col = locate_col_from_x_measured_(
                            lines_[static_cast<std::size_t>(row)], rel_x);
                        // 单击不留 anchor — 之前的写法 MouseDown 立刻设
                        // anchor=cur=click 位置,看起来 has_selection_()
                        // 返回 false 没问题,但**后续任何键盘操作改 cur
                        // 不会同步 anchor**:按一次 BS → cur 移到 N-1,
                        // anchor 还停在 N → anchor != cur → has_sel=true
                        // → 第二次 BS 走 delete_selection 把 [N-1,N) 这
                        // 一字符(光标右边一位)删掉。表现就是用户报告的
                        // "纯键盘 BS 没事,鼠标点击之后 BS 会吃后面字符"。
                        // 修复:MouseDown 一律 clear anchor,先存 click 位
                        // 置到 press_row/col;等 mouse 真位移超过阈值才在
                        // mouse_move 里把 anchor 设到 press 位置开启选区。
                        cur_row_ = row;
                        cur_col_ = new_col;
                        clear_selection_();
                        mouse_selecting_ = true;
                        mouse_press_pt_ = m->position;
                        mouse_press_row_ = row;
                        mouse_press_col_ = new_col;
                        mouse_dragged_ = false;
                        mark_dirty(jtui::DirtyFlags::Paint);
                    }
                }
            }
            // 右键 MouseDown — 弹 ContextMenu(全选/复制/粘贴/剪切)。
            if (m->kind == jtui::EventKind::MouseDown
                && m->button == jtui::MouseButton::Right
                && base.phase == jtui::EventPhase::Target
                && !close_confirm_open_) {
                if (card_rect_().contains(m->position)) {
                    open_context_menu_(m->position);
                    base.handled = true;
                    return true;
                }
            }
            // 左键 MouseUp — 结束 dragging。
            if (m->kind == jtui::EventKind::MouseUp
                && m->button == jtui::MouseButton::Left
                && base.phase == jtui::EventPhase::Target) {
                mouse_selecting_ = false;
                if (sb_dragging_) {
                    sb_dragging_ = false;
                    mark_dirty(jtui::DirtyFlags::Paint);
                }
            }
        }
        return jtui::Widget::on_event(ev);
    }

    // 鼠标拖动 — jtUI dispatcher 的 dispatch_pointer_move 在 pressed
    // 状态下直接调本函数(不走 on_event),所以拖选 / 滚动条拖动都得在这里。
    void on_mouse_move(jtui::PointF p) override {
        // 滚动条拖动优先于文本选区拖动。
        if (sb_dragging_) {
            const auto track = scrollbar_track_rect_();
            const int total = static_cast<int>(lines_.size());
            const int vis = visible_rows_();
            if (total <= vis) { sb_dragging_ = false; return; }
            const float thumb_h = std::max(20.0F,
                track.height * static_cast<float>(vis) / static_cast<float>(total));
            // mouse_y - drag_offset = thumb 顶部期望位置
            const float thumb_y_target = p.y - sb_drag_thumb_offset_y_;
            // 算 ratio 反推 scroll_row
            const float track_span = track.height - thumb_h;
            const float ratio = (track_span > 0.0F)
                ? std::max(0.0F, std::min(1.0F,
                    (thumb_y_target - track.y) / track_span))
                : 0.0F;
            const int max_row = std::max(0, total - vis);
            scroll_row_ = static_cast<int>(ratio * static_cast<float>(max_row));
            clamp_scroll_();
            mark_dirty(jtui::DirtyFlags::Paint);
            return;
        }
        if (!mouse_selecting_) return;
        if (EditorState::loading()) return;
        // 单击+抖动抑制:位移阈值 ≈ 4 px(平方比较省 sqrt)。在 DPI 1.0/1.5
        // 下覆盖鼠标 down→up 的天然抖动 + 触摸板单指轻点。超过阈值才认为
        // 是真正"拖选",一旦认定后保持 dragged 直到下一次 MouseDown。
        // 阈值通过的瞬间把 anchor 设到 click 位置,启用选区(MouseDown 之前
        // clear 掉了 anchor 防 stale)。
        if (!mouse_dragged_) {
            const float dx = p.x - mouse_press_pt_.x;
            const float dy = p.y - mouse_press_pt_.y;
            if (dx * dx + dy * dy < 16.0F) return;
            mouse_dragged_ = true;
            sel_anchor_row_ = mouse_press_row_;
            sel_anchor_col_ = mouse_press_col_;
        }
        const auto br = body_rect_();
        const float rel_x = p.x - br.x - kLineNoW;
        const float rel_y = p.y - br.y;
        int row = static_cast<int>(rel_y / kLineH) + scroll_row_;
        // clamp 进 lines 范围(拖出 buffer 区也认为停在最后一行末尾)
        if (row < 0) row = 0;
        if (row >= static_cast<int>(lines_.size())) {
            row = static_cast<int>(lines_.size()) - 1;
        }
        const int new_col = locate_col_from_x_measured_(
            lines_[static_cast<std::size_t>(row)], rel_x);
        if (row != cur_row_ || new_col != cur_col_) {
            cur_row_ = row;
            cur_col_ = new_col;
            ensure_cursor_visible_();
            mark_dirty(jtui::DirtyFlags::Paint);
        }
    }

    // 右键菜单 — EditorView 自管的 inline 菜单。**不**走 ContextMenuState
     // (那会触发 rebuild 销毁 EditorView,callback 内的 [this] dangling
     // 命中 §3.15 UAF)。inline 模式下菜单是 EditorView 自己 paint + 自己
     // 处理 click,widget 生命周期内 [this] 永远安全。
    void open_context_menu_(jtui::PointF p) {
        ctx_menu_open_ = true;
        ctx_menu_pos_ = p;
        mark_dirty(jtui::DirtyFlags::Paint);
    }
    void close_context_menu_() {
        if (!ctx_menu_open_) return;
        ctx_menu_open_ = false;
        mark_dirty(jtui::DirtyFlags::Paint);
    }

    struct InlineMenuItem {
        std::string label;
        std::string shortcut;
        bool enabled;
        bool separator;
        std::function<void()> on_click;
    };

    [[nodiscard]] std::vector<InlineMenuItem> ctx_menu_build_items_() {
        const bool has_sel = has_selection_();
        const bool can_edit = !EditorState::loading() && !EditorState::save_in_flight();
        std::vector<InlineMenuItem> items;
        items.push_back({tr("editor.menu.copy"),       "Ctrl+C", has_sel, false,
            [this]() { copy_selection_(); }});
        items.push_back({tr("editor.menu.cut"),        "Ctrl+X",
            has_sel && can_edit, false,
            [this]() { cut_selection_(); mark_dirty(jtui::DirtyFlags::Paint); }});
        items.push_back({tr("editor.menu.paste"),      "Ctrl+V",
            can_edit, false,
            [this]() { paste_clipboard_(); mark_dirty(jtui::DirtyFlags::Paint); }});
        items.push_back({"", "", true, true, {}});
        items.push_back({tr("editor.menu.select_all"), "Ctrl+A", true, false,
            [this]() { select_all_(); mark_dirty(jtui::DirtyFlags::Paint); }});
        items.push_back({tr("editor.menu.undo"),       "Ctrl+Z",
            !undo_stack_.empty() && can_edit, false,
            [this]() { undo_(); mark_dirty(jtui::DirtyFlags::Paint); }});
        items.push_back({"", "", true, true, {}});
        items.push_back({tr("editor.menu.save"),       "Ctrl+S",
            EditorState::dirty() && !EditorState::save_in_flight(), false,
            []() { EditorState::save_async(); }});
        return items;
    }

    static constexpr float kCtxItemH    = 26.0F;
    static constexpr float kCtxSepH     = 8.0F;
    static constexpr float kCtxMenuW    = 200.0F;
    static constexpr float kCtxMenuPad  = 4.0F;

    [[nodiscard]] jtui::RectF ctx_menu_rect_() const noexcept {
        const auto items = const_cast<EditorView*>(this)->ctx_menu_build_items_();
        float h = kCtxMenuPad * 2.0F;
        for (const auto& it : items) h += it.separator ? kCtxSepH : kCtxItemH;
        // clip 到 window 内,菜单不能超出右下角
        float x = ctx_menu_pos_.x;
        float y = ctx_menu_pos_.y;
        if (x + kCtxMenuW > window_w_) x = window_w_ - kCtxMenuW - 4.0F;
        if (y + h > window_h_) y = window_h_ - h - 4.0F;
        return jtui::RectF{x, y, kCtxMenuW, h};
    }

    [[nodiscard]] jtui::RectF ctx_item_rect_(int idx) const {
        auto items = const_cast<EditorView*>(this)->ctx_menu_build_items_();
        const auto card = ctx_menu_rect_();
        float y = card.y + kCtxMenuPad;
        for (int i = 0; i < idx && i < static_cast<int>(items.size()); ++i) {
            y += items[static_cast<std::size_t>(i)].separator ? kCtxSepH : kCtxItemH;
        }
        const float h = (idx < static_cast<int>(items.size())
                          && items[static_cast<std::size_t>(idx)].separator)
                            ? kCtxSepH : kCtxItemH;
        return jtui::RectF{card.x, y, card.width, h};
    }

    void paint(jtui::PaintContext& ctx) const override {
        const auto& c = jtui::theme::colors();

        // Scrim
        ctx.fill_rect(jtui::RectF{0.0F, 0.0F, window_w_, window_h_},
                      c.bg_overlay);

        const auto card = card_rect_();
        ctx.fill_rounded_rect(card, c.bg_raised, 8.0F);
        ctx.stroke_rounded_rect(card, c.border, 8.0F, 1.0F);

        // Title bar — 文件路径 + dirty 星号 + Save / Close 按钮
        const auto tb = title_rect_();
        ctx.fill_rect(tb, c.bg_surface);
        ctx.fill_rect(jtui::RectF{tb.x, tb.y + tb.height - 1.0F, tb.width, 1.0F},
                      c.border);

        std::string title = EditorState::path();
        if (EditorState::dirty()) title += "  *";
        ctx.draw_text(
            jtui::RectF{tb.x + 14.0F, tb.y, tb.width - 220.0F, tb.height},
            title, c.text_primary,
            jtui::TextAlignment::Leading, 14.0F, /*bold=*/true);

        // Save 按钮
        const auto sb = save_btn_rect_();
        const bool can_save = !EditorState::loading()
                              && !EditorState::save_in_flight()
                              && EditorState::dirty();
        const jtui::Color save_bg = can_save
            ? jtui::theme::color_for(jtui::theme::Tone::Accent)
            : c.bg_raised;
        ctx.fill_rounded_rect(sb, save_bg, 5.0F);
        ctx.stroke_rounded_rect(sb, c.border, 5.0F, 1.0F);
        ctx.draw_text(sb,
            EditorState::save_in_flight()
                ? tr("editor.saving") : tr("editor.save"),
            can_save ? jtui::Color{1.0F, 1.0F, 1.0F, 1.0F} : c.text_muted,
            jtui::TextAlignment::Center, 13.0F, /*bold=*/true);

        // Close 按钮
        const auto cb = close_btn_rect_();
        ctx.stroke_rounded_rect(cb, c.border, 5.0F, 1.0F);
        ctx.draw_text(cb, tr("editor.close"), c.text_primary,
                      jtui::TextAlignment::Center, 13.0F);

        // Body
        const auto br = body_rect_();
        ctx.fill_rect(br, c.bg_base);

        if (EditorState::loading()) {
            ctx.draw_text(
                jtui::RectF{br.x, br.y + br.height * 0.5F - 10.0F, br.width, 20.0F},
                tr("editor.loading"), c.text_muted,
                jtui::TextAlignment::Center, 14.0F);
        } else if (!EditorState::error().empty()) {
            ctx.draw_text(
                jtui::RectF{br.x, br.y + br.height * 0.5F - 10.0F, br.width, 20.0F},
                EditorState::error(),
                jtui::theme::color_for(jtui::theme::Tone::Danger),
                jtui::TextAlignment::Center, 14.0F);
        } else {
            // 行号栏 + 文本主体
            const float num_w = kLineNoW;
            // 选区高亮(画在文字背景层,文字会画在上面)。每行算 visual_x
            // 左右两端用 fill_rect 染 accent_soft。
            const auto selection = normalised_selection_range_();
            for (std::size_t i = 0; i < kVisibleRowsCap; ++i) {
                const std::size_t row_idx = i + static_cast<std::size_t>(scroll_row_);
                if (row_idx >= lines_.size()) break;
                const float y = br.y + static_cast<float>(i) * kLineH;
                if (y > br.y + br.height) break;

                // 选区背景
                if (!selection.empty
                    && static_cast<int>(row_idx) >= selection.sr
                    && static_cast<int>(row_idx) <= selection.er) {
                    const auto& line = lines_[row_idx];
                    int line_sc = (static_cast<int>(row_idx) == selection.sr)
                                      ? selection.sc : 0;
                    int line_ec = (static_cast<int>(row_idx) == selection.er)
                                      ? selection.ec : static_cast<int>(line.size());
                    float x0 = visual_x_for_byte_(line, line_sc);
                    float x1 = visual_x_for_byte_(line, line_ec);
                    // 跨行行末加一点 padding 暗示"到行尾"(更长会盖到滚动条
                    // 区域,跟选区行尾参差不齐没关系 — 那是 visual_x_for_byte_
                    // 之前 cell 估算偏短的 bug,见该函数注释)。
                    if (static_cast<int>(row_idx) < selection.er) {
                        x1 += 8.0F;
                    }
                    ctx.fill_rect(
                        jtui::RectF{br.x + num_w + x0, y,
                                     std::max(2.0F, x1 - x0), kLineH},
                        c.accent_soft);
                }

                // 行号
                char num[16];
                std::snprintf(num, sizeof(num), "%4zu", row_idx + 1);
                ctx.draw_text(
                    jtui::RectF{br.x + 4.0F, y, num_w - 8.0F, kLineH},
                    num, c.text_muted,
                    jtui::TextAlignment::Trailing, 12.5F, false, "Cascadia Mono");

                // 当前光标行高亮 — 有选区时不画,跟选区色一致(都用 accent_soft)
                // 会让用户拖选时分不清"光标停留的整行"和"已被选中的整行";
                // 选区状态下用户关心的是选区边界,不是 cursor 在哪一行。
                if (static_cast<int>(row_idx) == cur_row_ && selection.empty) {
                    ctx.fill_rect(
                        jtui::RectF{br.x + num_w, y,
                                     br.width - num_w - kScrollbarW, kLineH},
                        c.accent_soft);
                }

                // 行文本 — 跟终端一样逐字符落到 cell 网格。这样文本绘制、
                // 选区背景、光标和复制使用同一个坐标模型。
                const auto& line = lines_[row_idx];
                draw_editor_line_(ctx, br.x + num_w, y, line, c.text_primary);
            }

            // 光标 — 一根竖线。用 jtui::Application::measure_text_width 实测
            // (内部 = DWrite layout advance × dpi_scale,跟 paint 路径完全
            // 对齐,无估算误差,无 DPI bug)。
            if (cur_row_ >= scroll_row_
                && cur_row_ < scroll_row_ + static_cast<int>(kVisibleRowsCap)
                && cur_row_ < static_cast<int>(lines_.size())) {
                const auto& cline = lines_[static_cast<std::size_t>(cur_row_)];
                float visual_x = 0.0F;
                if (cur_col_ > 0 && !cline.empty()) {
                    visual_x = visual_x_for_byte_(cline, cur_col_);
                }
                const float cy = br.y + static_cast<float>(cur_row_ - scroll_row_) * kLineH;
                const float cx = br.x + num_w + visual_x;
                if (cx >= br.x + num_w && cx <= br.x + br.width) {
                    ctx.fill_rect(
                        jtui::RectF{cx, cy + 2.0F, 1.5F, kLineH - 4.0F},
                        c.text_primary);
                }
            }

            // 滚动条 — 右边一条 10px 宽,track 浅灰背景,thumb 按比例
            // 显示 + 圆角。lines.size() <= visible 时不显示 thumb。
            const auto track = scrollbar_track_rect_();
            ctx.fill_rect(track, c.bg_surface);
            const auto thumb = scrollbar_thumb_rect_();
            if (thumb.width > 0.0F) {
                jtui::Color thumb_c = c.text_muted;
                if (sb_dragging_) {
                    thumb_c = jtui::theme::color_for(jtui::theme::Tone::Accent);
                }
                ctx.fill_rounded_rect(thumb, thumb_c, 3.0F);
            }
        }

        // 底部状态栏
        const auto status = status_rect_();
        ctx.fill_rect(status, c.bg_surface);
        ctx.fill_rect(jtui::RectF{status.x, status.y, status.width, 1.0F},
                      c.border);
        char info[128];
        std::snprintf(info, sizeof(info), "Ln %d, Col %d  ·  %zu lines",
                      cur_row_ + 1, cur_col_ + 1, lines_.size());
        ctx.draw_text(
            jtui::RectF{status.x + 12.0F, status.y, 240.0F, status.height},
            info, c.text_muted,
            jtui::TextAlignment::Leading, 12.5F);

        const std::string& msg = EditorState::info().empty()
            ? EditorState::error() : EditorState::info();
        if (!msg.empty()) {
            const jtui::Color color = EditorState::info().empty()
                ? jtui::theme::color_for(jtui::theme::Tone::Danger)
                : jtui::theme::color_for(jtui::theme::Tone::Accent);
            ctx.draw_text(
                jtui::RectF{status.x + 260.0F, status.y, status.width - 280.0F,
                             status.height},
                msg, color,
                jtui::TextAlignment::Leading, 12.5F);
        }
        // 快捷键提示
        ctx.draw_text(
            jtui::RectF{status.x + status.width - 200.0F, status.y, 188.0F,
                         status.height},
            tr("editor.shortcut_hint"), c.text_muted,
            jtui::TextAlignment::Trailing, 12.0F);

        // Inline 右键菜单 — 在 close_confirm 之前画(close_confirm 视觉上
         // 应该叠加在最上层)。
        if (ctx_menu_open_) {
            const auto card = ctx_menu_rect_();
            ctx.fill_rounded_rect(card, c.bg_raised, 8.0F);
            ctx.stroke_rounded_rect(card, c.border, 8.0F, 1.0F);
            const auto items = const_cast<EditorView*>(this)->ctx_menu_build_items_();
            for (int i = 0; i < static_cast<int>(items.size()); ++i) {
                const auto& it = items[static_cast<std::size_t>(i)];
                const auto r = ctx_item_rect_(i);
                if (it.separator) {
                    ctx.fill_rect(
                        jtui::RectF{r.x + 12.0F, r.y + r.height * 0.5F,
                                     r.width - 24.0F, 1.0F},
                        c.border);
                    continue;
                }
                const jtui::Color label_color = it.enabled
                    ? c.text_primary : c.text_muted;
                ctx.draw_text(
                    jtui::RectF{r.x + 14.0F, r.y, r.width - 100.0F, r.height},
                    it.label, label_color,
                    jtui::TextAlignment::Leading, 13.5F);
                if (!it.shortcut.empty()) {
                    ctx.draw_text(
                        jtui::RectF{r.x + r.width - 80.0F, r.y, 70.0F, r.height},
                        it.shortcut, c.text_muted,
                        jtui::TextAlignment::Trailing, 12.5F);
                }
            }
        }

        // Close-confirm 面板 — dirty 状态点关闭/Esc 弹出来
        if (close_confirm_open_) {
            // 二次 scrim (本就在 modal 里,再打一层暗化让面板更突出)
            ctx.fill_rect(jtui::RectF{0.0F, 0.0F, window_w_, window_h_},
                          c.bg_overlay);
            const auto cf = confirm_card_rect_();
            ctx.fill_rounded_rect(cf, c.bg_raised, 10.0F);
            ctx.stroke_rounded_rect(cf, c.border, 10.0F, 1.0F);

            // 标题
            ctx.draw_text(
                jtui::RectF{cf.x + 20.0F, cf.y + 18.0F, cf.width - 40.0F, 24.0F},
                tr("editor.confirm.title"), c.text_primary,
                jtui::TextAlignment::Leading, 15.0F, /*bold=*/true);

            // 消息体 — 显示文件名
            std::string msg = tr("editor.confirm.message_prefix");
            const auto& path = EditorState::path();
            const auto slash = path.find_last_of('/');
            msg += (slash == std::string::npos) ? path : path.substr(slash + 1);
            msg += tr("editor.confirm.message_suffix");
            ctx.draw_text(
                jtui::RectF{cf.x + 20.0F, cf.y + 50.0F, cf.width - 40.0F, 60.0F},
                msg, c.text_secondary,
                jtui::TextAlignment::Leading, 13.0F);

            // 三按钮
            const auto cancel = confirm_cancel_btn_();
            ctx.stroke_rounded_rect(cancel, c.border, 6.0F, 1.0F);
            ctx.draw_text(cancel, tr("editor.confirm.cancel"), c.text_primary,
                          jtui::TextAlignment::Center, 13.0F);

            const auto discard = confirm_discard_btn_();
            ctx.fill_rounded_rect(
                discard, jtui::theme::color_for(jtui::theme::Tone::Danger),
                6.0F);
            ctx.draw_text(discard, tr("editor.confirm.discard"),
                          jtui::Color{1.0F, 1.0F, 1.0F, 1.0F},
                          jtui::TextAlignment::Center, 13.0F, /*bold=*/true);

            const auto save = confirm_save_btn_();
            ctx.fill_rounded_rect(
                save, jtui::theme::color_for(jtui::theme::Tone::Accent), 6.0F);
            ctx.draw_text(save, tr("editor.confirm.save_close"),
                          jtui::Color{1.0F, 1.0F, 1.0F, 1.0F},
                          jtui::TextAlignment::Center, 13.0F, /*bold=*/true);
        }
    }

private:
    void load_lines_from_state_() {
        lines_.clear();
        const std::string& s = EditorState::content();
        std::string cur;
        for (char ch : s) {
            if (ch == '\n') {
                lines_.push_back(std::move(cur));
                cur.clear();
            } else if (ch == '\r') {
                continue;  // CRLF -> LF
            } else {
                cur.push_back(ch);
            }
        }
        lines_.push_back(std::move(cur));
        if (lines_.empty()) lines_.emplace_back();
    }

    [[nodiscard]] std::string compose_() const {
        std::string s;
        for (std::size_t i = 0; i < lines_.size(); ++i) {
            s += lines_[i];
            if (i + 1 < lines_.size()) s += '\n';
        }
        return s;
    }

    void flush_to_state_() {
        EditorState::set_content(compose_());
    }

    [[nodiscard]] static char32_t decode_utf8_at_(
        const std::string& s, int byte_pos) noexcept {
        if (byte_pos < 0 || byte_pos >= static_cast<int>(s.size())) return U'\0';
        const auto b0 = static_cast<unsigned char>(s[static_cast<std::size_t>(byte_pos)]);
        if (b0 < 0x80u) return static_cast<char32_t>(b0);
        if ((b0 & 0xE0u) == 0xC0u
            && byte_pos + 1 < static_cast<int>(s.size())) {
            const auto b1 = static_cast<unsigned char>(s[static_cast<std::size_t>(byte_pos + 1)]);
            return static_cast<char32_t>(((b0 & 0x1Fu) << 6u) | (b1 & 0x3Fu));
        }
        if ((b0 & 0xF0u) == 0xE0u
            && byte_pos + 2 < static_cast<int>(s.size())) {
            const auto b1 = static_cast<unsigned char>(s[static_cast<std::size_t>(byte_pos + 1)]);
            const auto b2 = static_cast<unsigned char>(s[static_cast<std::size_t>(byte_pos + 2)]);
            return static_cast<char32_t>(
                ((b0 & 0x0Fu) << 12u) | ((b1 & 0x3Fu) << 6u) | (b2 & 0x3Fu));
        }
        if ((b0 & 0xF8u) == 0xF0u
            && byte_pos + 3 < static_cast<int>(s.size())) {
            const auto b1 = static_cast<unsigned char>(s[static_cast<std::size_t>(byte_pos + 1)]);
            const auto b2 = static_cast<unsigned char>(s[static_cast<std::size_t>(byte_pos + 2)]);
            const auto b3 = static_cast<unsigned char>(s[static_cast<std::size_t>(byte_pos + 3)]);
            return static_cast<char32_t>(
                ((b0 & 0x07u) << 18u)
                | ((b1 & 0x3Fu) << 12u)
                | ((b2 & 0x3Fu) << 6u)
                | (b3 & 0x3Fu));
        }
        return static_cast<char32_t>(b0);
    }

    [[nodiscard]] static int visual_width_for_codepoint_(char32_t cp) noexcept {
        if (cp == U'\t') return 4;
        return is_wide_codepoint(cp) ? 2 : 1;
    }

    [[nodiscard]] static int visual_cells_for_byte_(
        const std::string& line, int byte_pos) noexcept {
        const int limit = clamp_byte_to_boundary_(line, byte_pos);
        int bp = 0;
        int cells = 0;
        while (bp < limit) {
            const char32_t cp = decode_utf8_at_(line, bp);
            cells += visual_width_for_codepoint_(cp);
            bp = utf8_next_(line, bp);
        }
        return cells;
    }

    void draw_editor_line_(jtui::PaintContext& ctx,
                           float origin_x,
                           float y,
                           const std::string& line,
                           jtui::Color color) const {
        int bp = 0;
        int cells = 0;
        while (bp < static_cast<int>(line.size())) {
            const int next_bp = utf8_next_(line, bp);
            const char32_t cp = decode_utf8_at_(line, bp);
            const int w = visual_width_for_codepoint_(cp);
            if (cp != U' ' && cp != U'\t' && cp != U'\0') {
                ctx.draw_text(
                    jtui::RectF{
                        origin_x + static_cast<float>(cells) * kCellW,
                        y,
                        static_cast<float>(w) * kCellW,
                        kLineH},
                    line.substr(static_cast<std::size_t>(bp),
                                static_cast<std::size_t>(next_bp - bp)),
                    color,
                    jtui::TextAlignment::Leading,
                    13.5F,
                    false,
                    "Cascadia Mono",
                    false);
            }
            cells += w;
            bp = next_bp;
        }
    }

    [[nodiscard]] int line_len_(int r) const {
        if (r < 0 || r >= static_cast<int>(lines_.size())) return 0;
        return static_cast<int>(lines_[static_cast<std::size_t>(r)].size());
    }

    // UTF-32 → UTF-8,然后按字节插入 buffer。cur_col_ 前进对应字节数。
    void insert_codepoint_(char32_t cp) {
        if (cp == '\n') { insert_newline_(); return; }
        if (cp == '\t') { insert_chars_("    "); return; }
        if (cp < 0x20) return;  // 其它控制字符忽略
        push_undo_();  // 每次用户输入字符前快照
        // 有选区先删,再插入(Windows 文本框习惯 — 输入时 replace selection)
        if (has_selection_()) delete_selection_();
        if (cur_row_ < 0 || cur_row_ >= static_cast<int>(lines_.size())) return;
        auto& line = lines_[static_cast<std::size_t>(cur_row_)];
        if (cur_col_ < 0) cur_col_ = 0;
        if (cur_col_ > static_cast<int>(line.size())) cur_col_ = static_cast<int>(line.size());

        char buf[5] = {};
        int n = 0;
        if (cp < 0x80) {
            buf[n++] = static_cast<char>(cp);
        } else if (cp < 0x800) {
            buf[n++] = static_cast<char>(0xC0 | (cp >> 6));
            buf[n++] = static_cast<char>(0x80 | (cp & 0x3F));
        } else if (cp < 0x10000) {
            buf[n++] = static_cast<char>(0xE0 | (cp >> 12));
            buf[n++] = static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            buf[n++] = static_cast<char>(0x80 | (cp & 0x3F));
        } else if (cp < 0x110000) {
            buf[n++] = static_cast<char>(0xF0 | (cp >> 18));
            buf[n++] = static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
            buf[n++] = static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            buf[n++] = static_cast<char>(0x80 | (cp & 0x3F));
        } else {
            return;
        }
        line.insert(line.begin() + cur_col_, buf, buf + n);
        cur_col_ += n;
        ensure_cursor_visible_();
    }

    void insert_chars_(const char* s) {
        while (*s) {
            if (cur_row_ < 0 || cur_row_ >= static_cast<int>(lines_.size())) return;
            auto& line = lines_[static_cast<std::size_t>(cur_row_)];
            if (cur_col_ < 0) cur_col_ = 0;
            if (cur_col_ > static_cast<int>(line.size())) cur_col_ = static_cast<int>(line.size());
            line.insert(line.begin() + cur_col_, *s);
            ++cur_col_;
            ++s;
        }
        ensure_cursor_visible_();
    }

    // 找 UTF-8 字符边界。byte_pos 当前在 line 内的字节偏移,返回前一个
    // 字符的起始字节偏移 (光标左移用) / 后一个字符的起始 (光标右移用)。
    static int utf8_prev_(const std::string& s, int byte_pos) {
        if (byte_pos <= 0) return 0;
        int i = byte_pos - 1;
        // 跳过所有 continuation bytes (10xxxxxx)
        while (i > 0
               && (static_cast<unsigned char>(s[static_cast<std::size_t>(i)]) & 0xC0u) == 0x80u) {
            --i;
        }
        return i;
    }
    static int utf8_next_(const std::string& s, int byte_pos) {
        const int n = static_cast<int>(s.size());
        if (byte_pos >= n) return n;
        // 当前字节如果是 lead byte,跳过它 + 后续所有 continuation。
        int i = byte_pos + 1;
        while (i < n
               && (static_cast<unsigned char>(s[static_cast<std::size_t>(i)]) & 0xC0u) == 0x80u) {
            ++i;
        }
        return i;
    }

    // ---- 选区相关 -------------------------------------------------------

    struct SelectionRange {
        int sr {0};
        int sc {0};
        int er {0};
        int ec {0};
        bool empty {true};
    };

    [[nodiscard]] static int clamp_byte_to_boundary_(
        const std::string& line, int byte_pos) noexcept {
        const int n = static_cast<int>(line.size());
        int pos = std::clamp(byte_pos, 0, n);
        while (pos > 0
               && pos < n
               && (static_cast<unsigned char>(line[static_cast<std::size_t>(pos)]) & 0xC0u)
                      == 0x80u) {
            --pos;
        }
        return pos;
    }

    [[nodiscard]] bool has_selection_() const noexcept {
        return sel_anchor_row_ >= 0
            && (sel_anchor_row_ != cur_row_ || sel_anchor_col_ != cur_col_);
    }

    void clear_selection_() {
        sel_anchor_row_ = -1;
        sel_anchor_col_ = 0;
    }

    [[nodiscard]] SelectionRange normalised_selection_range_() const {
        if (lines_.empty() || !has_selection_()) return {};

        const int max_row = static_cast<int>(lines_.size()) - 1;
        int anchor_row = std::clamp(sel_anchor_row_, 0, max_row);
        int caret_row = std::clamp(cur_row_, 0, max_row);
        int anchor_col = clamp_byte_to_boundary_(
            lines_[static_cast<std::size_t>(anchor_row)], sel_anchor_col_);
        int caret_col = clamp_byte_to_boundary_(
            lines_[static_cast<std::size_t>(caret_row)], cur_col_);

        SelectionRange range;
        if (anchor_row < caret_row
            || (anchor_row == caret_row && anchor_col <= caret_col)) {
            range.sr = anchor_row;
            range.sc = anchor_col;
            range.er = caret_row;
            range.ec = caret_col;
        } else {
            range.sr = caret_row;
            range.sc = caret_col;
            range.er = anchor_row;
            range.ec = anchor_col;
        }
        range.empty = range.sr == range.er && range.sc == range.ec;
        return range;
    }

    // 排序后的合法 UTF-8 byte range。绘制、复制、删除都走这里。
    void selection_range_(int& sr, int& sc, int& er, int& ec) const {
        if (!has_selection_()) {
            sr = cur_row_; sc = cur_col_;
            er = cur_row_; ec = cur_col_;
            return;
        }
        const auto range = normalised_selection_range_();
        sr = range.sr;
        sc = range.sc;
        er = range.er;
        ec = range.ec;
    }

    [[nodiscard]] std::string selection_text_() const {
        const auto range = normalised_selection_range_();
        if (range.empty) return {};
        const int sr = range.sr;
        const int sc = range.sc;
        const int er = range.er;
        const int ec = range.ec;
        if (sr == er) {
            return lines_[static_cast<std::size_t>(sr)]
                .substr(static_cast<std::size_t>(sc),
                        static_cast<std::size_t>(ec - sc));
        }
        std::string out;
        out += lines_[static_cast<std::size_t>(sr)].substr(static_cast<std::size_t>(sc));
        out += '\n';
        for (int r = sr + 1; r < er; ++r) {
            out += lines_[static_cast<std::size_t>(r)];
            out += '\n';
        }
        out += lines_[static_cast<std::size_t>(er)].substr(0, static_cast<std::size_t>(ec));
        return out;
    }

    void delete_selection_() {
        const auto range = normalised_selection_range_();
        if (range.empty) return;
        const int sr = range.sr;
        const int sc = range.sc;
        const int er = range.er;
        const int ec = range.ec;
        if (sr == er) {
            lines_[static_cast<std::size_t>(sr)].erase(
                static_cast<std::size_t>(sc),
                static_cast<std::size_t>(ec - sc));
        } else {
            lines_[static_cast<std::size_t>(sr)].erase(static_cast<std::size_t>(sc));
            lines_[static_cast<std::size_t>(sr)] +=
                lines_[static_cast<std::size_t>(er)].substr(static_cast<std::size_t>(ec));
            lines_.erase(lines_.begin() + sr + 1, lines_.begin() + er + 1);
        }
        cur_row_ = sr;
        cur_col_ = sc;
        clear_selection_();
    }

    void select_all_() {
        if (lines_.empty()) return;
        sel_anchor_row_ = 0;
        sel_anchor_col_ = 0;
        cur_row_ = static_cast<int>(lines_.size()) - 1;
        cur_col_ = static_cast<int>(lines_[static_cast<std::size_t>(cur_row_)].size());
    }

    // Undo:用户级修改前 push 一份完整 snapshot,Ctrl+Z 弹栈恢复。
    void push_undo_() {
        UndoSnapshot s;
        s.lines = lines_;
        s.cur_row = cur_row_;
        s.cur_col = cur_col_;
        s.sel_anchor_row = sel_anchor_row_;
        s.sel_anchor_col = sel_anchor_col_;
        undo_stack_.push_back(std::move(s));
        if (undo_stack_.size() > kMaxUndoStack) {
            undo_stack_.erase(undo_stack_.begin());
        }
    }

    void undo_() {
        if (undo_stack_.empty()) return;
        UndoSnapshot s = std::move(undo_stack_.back());
        undo_stack_.pop_back();
        lines_ = std::move(s.lines);
        cur_row_ = s.cur_row;
        cur_col_ = s.cur_col;
        sel_anchor_row_ = s.sel_anchor_row;
        sel_anchor_col_ = s.sel_anchor_col;
        flush_to_state_();
        ensure_cursor_visible_();
    }

    // 复制选区到系统剪贴板。无选区无操作。
    void copy_selection_() {
        if (!has_selection_()) return;
        const std::string text = selection_text_();
        if (!text.empty()) write_clipboard_text(text);
    }

    // 剪切 = 复制 + 删除。
    void cut_selection_() {
        if (!has_selection_()) return;
        push_undo_();
        copy_selection_();
        delete_selection_();
        flush_to_state_();
        ensure_cursor_visible_();
    }

    // 粘贴剪贴板。有选区先删,然后在 cursor 插入(逐字节,\n 走 newline 拆行)。
    void paste_clipboard_() {
        if (EditorState::loading() || EditorState::save_in_flight()) return;
        const std::string text = read_clipboard_text();
        if (text.empty()) return;
        push_undo_();
        if (has_selection_()) delete_selection_();
        // 按行拆开 \r\n / \n
        std::string buf;
        for (char ch : text) {
            if (ch == '\r') continue;
            if (ch == '\n') {
                // 把 buf 的内容当一段插入,然后 newline。
                if (!buf.empty()) insert_chars_(buf.c_str());
                buf.clear();
                insert_newline_();
                continue;
            }
            buf.push_back(ch);
        }
        if (!buf.empty()) insert_chars_(buf.c_str());
        flush_to_state_();
        ensure_cursor_visible_();
    }

    void insert_newline_() {
        if (cur_row_ < 0 || cur_row_ >= static_cast<int>(lines_.size())) return;
        auto& line = lines_[static_cast<std::size_t>(cur_row_)];
        std::string tail = line.substr(static_cast<std::size_t>(cur_col_));
        line.erase(static_cast<std::size_t>(cur_col_));
        lines_.insert(lines_.begin() + cur_row_ + 1, std::move(tail));
        ++cur_row_;
        cur_col_ = 0;
        ensure_cursor_visible_();
    }

    void backspace_() {
        if (cur_col_ > 0) {
            auto& line = lines_[static_cast<std::size_t>(cur_row_)];
            // UTF-8 字符可能 1-4 字节,删整字符 — 找前一个字符起点然后
            // 整段 erase。删一字节会切到 multi-byte 中间产生无效 UTF-8。
            const int prev = utf8_prev_(line, cur_col_);
            line.erase(line.begin() + prev, line.begin() + cur_col_);
            cur_col_ = prev;
        } else if (cur_row_ > 0) {
            // 合并到上一行
            auto& prev = lines_[static_cast<std::size_t>(cur_row_ - 1)];
            const int new_col = static_cast<int>(prev.size());
            prev += lines_[static_cast<std::size_t>(cur_row_)];
            lines_.erase(lines_.begin() + cur_row_);
            --cur_row_;
            cur_col_ = new_col;
        }
        ensure_cursor_visible_();
    }

    void delete_forward_() {
        if (cur_row_ < 0 || cur_row_ >= static_cast<int>(lines_.size())) return;
        auto& line = lines_[static_cast<std::size_t>(cur_row_)];
        if (cur_col_ < static_cast<int>(line.size())) {
            // 删整字符 (1-4 字节)。
            const int nxt = utf8_next_(line, cur_col_);
            line.erase(line.begin() + cur_col_, line.begin() + nxt);
        } else if (cur_row_ + 1 < static_cast<int>(lines_.size())) {
            line += lines_[static_cast<std::size_t>(cur_row_ + 1)];
            lines_.erase(lines_.begin() + cur_row_ + 1);
        }
    }

    void ensure_cursor_visible_() {
        if (cur_row_ < scroll_row_) scroll_row_ = cur_row_;
        const int max_visible = static_cast<int>(kVisibleRowsCap);
        if (cur_row_ >= scroll_row_ + max_visible) {
            scroll_row_ = cur_row_ - max_visible + 1;
        }
        if (cur_col_ < scroll_col_) scroll_col_ = cur_col_;
        const int cols_visible = static_cast<int>(
            (body_rect_().width - kLineNoW) / kCellW);
        if (cur_col_ >= scroll_col_ + cols_visible) {
            scroll_col_ = cur_col_ - cols_visible + 1;
        }
        clamp_scroll_();
    }

    void clamp_scroll_() {
        if (scroll_row_ < 0) scroll_row_ = 0;
        // 之前用固定 kVisibleRowsCap (80) 算 max_row,window 实际可见行数
        // 远小于 80 时 max_row 算大了,文件超过 body 高度但小于 80 行就
        // 滚不到底。改成实际 body_rect_ 高度算 visible_rows。
        const int max_row = std::max(0, static_cast<int>(lines_.size())
                                          - visible_rows_());
        if (scroll_row_ > max_row) scroll_row_ = max_row;
        if (scroll_col_ < 0) scroll_col_ = 0;
    }

    [[nodiscard]] int visible_rows_() const {
        const float h = body_rect_().height;
        return std::max(1, static_cast<int>(h / kLineH));
    }

    // 滚动条 track / thumb rect。thumb 高度按 visible/total 比例算,
    // 最小 20px (太矮抓不住)。total <= visible 时返回空 rect 让 paint
    // 隐藏 thumb。
    [[nodiscard]] jtui::RectF scrollbar_track_rect_() const {
        const auto br = body_rect_();
        return jtui::RectF{br.x + br.width - kScrollbarW, br.y,
                            kScrollbarW, br.height};
    }
    [[nodiscard]] jtui::RectF scrollbar_thumb_rect_() const {
        const auto sb = scrollbar_track_rect_();
        const int total = static_cast<int>(lines_.size());
        const int vis = visible_rows_();
        if (total <= vis) return jtui::RectF{0.0F, 0.0F, 0.0F, 0.0F};
        const float thumb_h = std::max(20.0F,
            sb.height * static_cast<float>(vis) / static_cast<float>(total));
        const int max_row = std::max(1, total - vis);
        const float ratio = std::min(1.0F,
            static_cast<float>(scroll_row_) / static_cast<float>(max_row));
        const float thumb_y = sb.y + (sb.height - thumb_h) * ratio;
        return jtui::RectF{sb.x + 2.0F, thumb_y, sb.width - 4.0F, thumb_h};
    }
    static constexpr float kScrollbarW = 10.0F;

    void attempt_close_() {
        if (EditorState::dirty()) {
            // dirty 时弹内嵌 confirm 面板让用户三选一:
            //   - 保存并关闭 (save_async + 标记 pending_close_after_save_)
            //   - 不保存关闭 (直接 close)
            //   - 取消 (留在编辑器)
            // 用 EditorView 自管的内嵌面板而不是 ConfirmDialog,因为后者
            // 只支持两按钮且会触发整窗 rebuild,跟编辑器并存反而 z-order
            // 复杂。
            close_confirm_open_ = true;
            mark_dirty(jtui::DirtyFlags::Paint);
            return;
        }
        EditorState::close();
    }

    [[nodiscard]] jtui::RectF card_rect_() const noexcept {
        const float pad = 24.0F;
        return jtui::RectF{pad, pad, window_w_ - 2.0F * pad, window_h_ - 2.0F * pad};
    }
    [[nodiscard]] jtui::RectF title_rect_() const noexcept {
        const auto card = card_rect_();
        return jtui::RectF{card.x, card.y, card.width, 44.0F};
    }
    [[nodiscard]] jtui::RectF status_rect_() const noexcept {
        const auto card = card_rect_();
        return jtui::RectF{card.x, card.y + card.height - 28.0F, card.width, 28.0F};
    }
    [[nodiscard]] jtui::RectF body_rect_() const noexcept {
        const auto card = card_rect_();
        return jtui::RectF{
            card.x + 1.0F,
            card.y + 44.0F,
            card.width - 2.0F,
            card.height - 44.0F - 28.0F};
    }
    [[nodiscard]] jtui::RectF save_btn_rect_() const noexcept {
        const auto tb = title_rect_();
        return jtui::RectF{
            tb.x + tb.width - 200.0F,
            tb.y + 6.0F,
            80.0F, 32.0F};
    }
    [[nodiscard]] jtui::RectF close_btn_rect_() const noexcept {
        const auto tb = title_rect_();
        return jtui::RectF{
            tb.x + tb.width - 110.0F,
            tb.y + 6.0F,
            90.0F, 32.0F};
    }

    [[nodiscard]] jtui::RectF confirm_card_rect_() const noexcept {
        constexpr float kW = 460.0F;
        constexpr float kH = 180.0F;
        return jtui::RectF{
            (window_w_ - kW) * 0.5F,
            (window_h_ - kH) * 0.4F,
            kW, kH};
    }
    [[nodiscard]] jtui::RectF confirm_save_btn_() const noexcept {
        const auto card = confirm_card_rect_();
        // 三按钮从右往左:取消 / 不保存 / 保存(右起最 prominent)
        constexpr float kBtnW = 110.0F;
        constexpr float kBtnH = 32.0F;
        constexpr float kPad  = 16.0F;
        constexpr float kGap  = 8.0F;
        const float by = card.y + card.height - kPad - kBtnH;
        const float save_x = card.x + card.width - kPad - kBtnW;
        return jtui::RectF{save_x, by, kBtnW, kBtnH};
    }
    [[nodiscard]] jtui::RectF confirm_discard_btn_() const noexcept {
        const auto save = confirm_save_btn_();
        constexpr float kBtnW = 110.0F;
        constexpr float kGap  = 8.0F;
        return jtui::RectF{save.x - kGap - kBtnW, save.y, kBtnW, save.height};
    }
    [[nodiscard]] jtui::RectF confirm_cancel_btn_() const noexcept {
        const auto discard = confirm_discard_btn_();
        constexpr float kBtnW = 80.0F;
        constexpr float kGap  = 8.0F;
        return jtui::RectF{discard.x - kGap - kBtnW, discard.y,
                            kBtnW, discard.height};
    }

    static constexpr float kLineH    = 18.0F;
    // Cascadia Mono 13.5pt 按终端同款比例映射到 cell 宽度。
    static constexpr float kCellW    = 13.5F * 0.55F;
    static constexpr float kLineNoW  = 56.0F;
    static constexpr std::size_t kVisibleRowsCap = 80;

    float window_w_;
    float window_h_;
    std::vector<std::string> lines_;
    int cur_row_ {0};
    int cur_col_ {0};
    int scroll_row_ {0};
    int scroll_col_ {0};
    bool close_confirm_open_ {false};
    bool pending_close_after_save_ {false};

    // 选区模型 — anchor/active 双指针。anchor_row=-1 表示无选区。
    // 拖动鼠标 / Shift+方向键 时 anchor 不动 cur 走,产生选区高亮。
    // Ctrl+C/X 拷贝/剪切选区,Ctrl+V 粘贴(若有选区先删)。
    int sel_anchor_row_ {-1};
    int sel_anchor_col_ {0};
    bool mouse_selecting_ {false};
    // 「单击+微抖」隐式选区抑制:鼠标 DOWN 立即 anchor=cur,但 dispatcher
    // 按住后会立刻派发若干 MouseMove(哪怕只动 1-2 像素也算移动),
    // locate_col_from_x_measured_ 跨过半字符边界后 cur 漂到相邻 col,
    // 留下 1 字符隐式选区。MouseUp 时若用户其实只是 click,后续 BS 走
    // delete_selection_ 把"光标右边那一位"删掉(2026-05-15 用户报告
    // YAML 编辑器 BS 把后面英文标点也删掉)。
    // 修复:只有 mouse 真位移超过阈值才允许更新 cur 形成选区。
    jtui::PointF mouse_press_pt_ {};
    int mouse_press_row_ {0};
    int mouse_press_col_ {0};
    bool mouse_dragged_ {false};

    // Inline 右键菜单 — EditorView 自管,不走 ContextMenuState (rebuild
    // 会让 [this] dangling,见 §3.15 ContextMenu UAF)。
    bool ctx_menu_open_ {false};
    jtui::PointF ctx_menu_pos_ {};

    // 滚动条拖动
    bool sb_dragging_ {false};
    float sb_drag_thumb_offset_y_ {0.0F};  // mouse_y - thumb_y at MouseDown

    // Undo 栈 — 每次用户级修改前 push 完整 snapshot。Ctrl+Z 弹栈恢复。
    // Cap 50 步避免 buffer 大时吃内存(每 entry = lines copy + 4 int)。
    struct UndoSnapshot {
        std::vector<std::string> lines;
        int cur_row;
        int cur_col;
        int sel_anchor_row;
        int sel_anchor_col;
    };
    std::vector<UndoSnapshot> undo_stack_;
    static constexpr std::size_t kMaxUndoStack = 50;
};

}  // namespace jtcli
