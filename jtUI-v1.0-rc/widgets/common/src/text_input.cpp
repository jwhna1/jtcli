#include "hui/widgets/common/text_input.hpp"

#include <algorithm>

#include "hui/app/application.hpp"
#include "hui/theme/theme.hpp"

// jtUI TextInput 实现
// 维护：jtai 团队（曾能混 <jwhna1@gmail.com>）

namespace hui {

namespace {

// v1 用单字节宽度估算（Latin / 半角 ASCII 的近似）。font_size = 13pt 在 96 DPI 下,
// DirectWrite Segoe UI 实测平均字符宽 5-5.5px(数字+符号偏窄,字母偏宽)。
// 估算偏小 → 光标可能落在文字内部 1-2px(几乎看不出);估算偏大 → 光标远离
// 文字末尾(几个字符宽,视觉很难看)。两害取偏小:5.0F。
// 真精确算需要接 IDWriteTextLayout::GetMetrics 暴露 measureText API,
// 当前 v1 简化用估算。
constexpr float kCharAdvance = 5.0F;

// Windows 虚拟键码（避免 include windows.h 在跨平台代码里）
constexpr std::int32_t kVkBack = 0x08;
constexpr std::int32_t kVkLeft = 0x25;
constexpr std::int32_t kVkRight = 0x27;
constexpr std::int32_t kVkHome = 0x24;
constexpr std::int32_t kVkEnd = 0x23;
constexpr std::int32_t kVkDelete = 0x2E;
constexpr std::int32_t kVkLetterC = 0x43;  // VK 'C'

// 静态注入点 — 跟 hpp 注释 + jtUI 解耦原则一致。所有 TextInput 共享一个
// writer / handler;jtcli 启动一次注入,生命周期与 Application 同长。空回
// 调表示"宿主未配置",事件仍消费但什么都不做。
TextInput::ClipboardWriter   g_clipboard_writer{};
TextInput::RightClickHandler g_right_click_handler{};

// UTF-32 → UTF-8. Writes up to 4 bytes into `out` and returns the count,
// or 0 for invalid code points (surrogate halves / out-of-range). 5-byte
// buffer expected by callers (4 bytes max + paranoia NUL slot).
int encode_utf8_codepoint(char32_t cp, char out[5]) {
    if (cp < 0x80U) {
        out[0] = static_cast<char>(cp);
        return 1;
    }
    if (cp < 0x800U) {
        out[0] = static_cast<char>(0xC0U | (cp >> 6));
        out[1] = static_cast<char>(0x80U | (cp & 0x3FU));
        return 2;
    }
    if (cp < 0x10000U) {
        if (cp >= 0xD800U && cp <= 0xDFFFU) return 0;
        out[0] = static_cast<char>(0xE0U | (cp >> 12));
        out[1] = static_cast<char>(0x80U | ((cp >> 6) & 0x3FU));
        out[2] = static_cast<char>(0x80U | (cp & 0x3FU));
        return 3;
    }
    if (cp < 0x110000U) {
        out[0] = static_cast<char>(0xF0U | (cp >> 18));
        out[1] = static_cast<char>(0x80U | ((cp >> 12) & 0x3FU));
        out[2] = static_cast<char>(0x80U | ((cp >> 6) & 0x3FU));
        out[3] = static_cast<char>(0x80U | (cp & 0x3FU));
        return 4;
    }
    return 0;
}

} // namespace

void TextInput::set_placeholder(std::string placeholder) {
    placeholder_ = std::move(placeholder);
    mark_dirty(DirtyFlags::Paint);
}

void TextInput::set_text(std::string text) {
    if (text_.set(std::move(text))) {
        // 业务方 set_text 通常是初始化或重置：把光标放末尾，清选区。
        cursor_pos_ = text_.get().size();
        selection_anchor_ = cursor_pos_;
        mark_dirty(DirtyFlags::Paint);
    }
}

void TextInput::append_char(char value) {
    insert_char_at_cursor(value);
}

void TextInput::backspace() {
    if (has_selection()) {
        delete_selection();
        return;
    }
    if (cursor_pos_ == 0) {
        return;
    }
    std::string next = text();
    // Walk back to the start of the previous UTF-8 character. Continuation
    // bytes have the top two bits == 10 (mask 0xC0 == 0x80) — keep stepping
    // until we hit a lead byte. This way one Backspace deletes one full
    // glyph (CJK = 3 bytes, BMP = 1-3, supplementary = 4) rather than
    // leaving mojibake mid-sequence.
    std::size_t back = cursor_pos_;
    do {
        --back;
    } while (back > 0
             && (static_cast<unsigned char>(next[back]) & 0xC0U) == 0x80U);
    next.erase(back, cursor_pos_ - back);
    replace_text(std::move(next), back);
}

void TextInput::set_label(std::string label) {
    label_ = std::move(label);
    mark_dirty(DirtyFlags::Paint);
}

void TextInput::set_helper_text(std::string helper) {
    helper_ = std::move(helper);
    mark_dirty(DirtyFlags::Paint);
}

void TextInput::set_leading(std::string content) {
    leading_ = std::move(content);
    mark_dirty(DirtyFlags::Paint);
}

void TextInput::set_trailing(std::string content) {
    trailing_ = std::move(content);
    mark_dirty(DirtyFlags::Paint);
}

void TextInput::set_state(TextInputState state) noexcept {
    if (state_ == state) return;
    state_ = state;
    mark_dirty(DirtyFlags::Paint);
}

std::size_t TextInput::byte_index_at_x(float x) const noexcept {
    // 复用 paint() 的 text_left 计算 — 保证字符索引跟视觉位置严格对齐,
    // 否则用户点哪光标就该落到哪个字间隙。leading/trailing slot 也得算进去。
    const float field_x = frame().x;
    constexpr float kSlotW  = 24.0F;
    constexpr float kPad    = 12.0F;
    const float text_left = field_x + kPad
                            + (leading_.empty() ? 0.0F : kSlotW + 6.0F);
    const std::string& t = text();
    if (x <= text_left || t.empty()) return 0;
    const float dx = x - text_left;

    // 按 UTF-8 字符边界遍历,measure_text_width 每一步实测前缀宽度,
    // 找点击落在哪两字符之间(用半字符规则:落字符前半归该字符,后半归
    // 下一字符,跟 Win/Mac 直觉一致)。kCharAdvance 估算路径 Latin 长串
    // 偏 1-2 字符,实测路径精确到亚像素。密码态测的是 BULLET 串。
    //
    // O(N) 次 measure,每次 O(N) 字符串拷贝,总体 O(N^2);典型 input
    // 文本几十字符,鼠标点击是低频事件,实测无可感卡顿。Application
    // 不可用(stub build)时退回 kCharAdvance 估算保不至于完全失灵。
    Application* app = Application::instance();
    if (app == nullptr) {
        std::size_t idx = static_cast<std::size_t>(dx / kCharAdvance + 0.5F);
        if (idx >= t.size()) return t.size();
        while (idx < t.size()
               && (static_cast<unsigned char>(t[idx]) & 0xC0U) == 0x80U) {
            ++idx;
        }
        return idx;
    }

    auto measure_prefix = [&](std::size_t prefix_bytes) -> float {
        if (prefix_bytes == 0) return 0.0F;
        std::string seg;
        if (password_) {
            seg.reserve(prefix_bytes * 3);
            for (std::size_t i = 0; i < prefix_bytes; ++i) seg += "\xe2\x80\xa2";
        } else {
            seg = t.substr(0, prefix_bytes);
        }
        return app->measure_text_width(seg, /*font_family=*/{},
                                         /*font_size=*/13.0F, /*bold=*/false);
    };

    std::size_t prev_boundary = 0;
    float prev_w = 0.0F;
    std::size_t i = 0;
    while (i < t.size()) {
        // 找下一个 UTF-8 字符起始位置(跳过 continuation bytes 10xxxxxx)
        std::size_t next = i + 1;
        while (next < t.size()
               && (static_cast<unsigned char>(t[next]) & 0xC0U) == 0x80U) {
            ++next;
        }
        const float w = measure_prefix(next);
        if (w >= dx) {
            // 这一字符跨过了点击位置。看 dx 落字符的哪半边。
            const float mid = (prev_w + w) * 0.5F;
            return (dx < mid) ? prev_boundary : next;
        }
        prev_boundary = next;
        prev_w = w;
        i = next;
    }
    // 点击位置在所有字符之右 → 落到末尾
    return t.size();
}

std::string TextInput::selected_text() const {
    if (selection_anchor_ == cursor_pos_) return {};
    const std::size_t lo = selection_min();
    const std::size_t hi = selection_max();
    const std::string& t = text_.get();
    if (lo >= t.size()) return {};
    return t.substr(lo, hi - lo);
}

void TextInput::set_clipboard_writer(ClipboardWriter writer) {
    g_clipboard_writer = std::move(writer);
}

void TextInput::set_right_click_handler(RightClickHandler handler) {
    g_right_click_handler = std::move(handler);
}

void TextInput::set_password(bool password) noexcept {
    if (password_ == password) return;
    password_ = password;
    mark_dirty(DirtyFlags::Paint);
}

void TextInput::set_cursor_pos(std::size_t pos, bool extend_selection) noexcept {
    const std::size_t clamped = std::min(pos, text().size());
    if (cursor_pos_ == clamped && (extend_selection || selection_anchor_ == cursor_pos_)) {
        return;
    }
    cursor_pos_ = clamped;
    if (!extend_selection) {
        selection_anchor_ = cursor_pos_;
    }
    mark_dirty(DirtyFlags::Paint);
}

bool TextInput::on_text_input(char value) {
    if (!enabled() || value < 32 || value >= 127) {
        return false;
    }

    insert_char_at_cursor(value);
    return true;
}

bool TextInput::on_key_down(std::int32_t key_code) {
    return handle_key_down(key_code, /*shift=*/false);
}

bool TextInput::on_event(Event& ev) {
    EventBase& base = event_base(ev);
    if (base.phase != EventPhase::Target) {
        return Widget::on_event(ev);
    }

    // KeyDown：从 KeyEvent 读 shift 位决定是否扩选区；走 handle_key_down，绕开
    // 旧 on_key_down(key) 这条丢失 modifier 的路径。
    if (auto* key = std::get_if<KeyEvent>(&ev)) {
        if (key->kind == EventKind::KeyDown && enabled()) {
            // Ctrl+C: 复制选区到宿主剪贴板。必须在 TextInput 内部消费,不
            // 能走 Application::register_shortcut — 全局 Ctrl+C 会被吞掉
            // 永远到不了终端,破坏 SIGINT 语义。密码态拒绝(防止明文外泄)。
            // 无选区时也消费事件(返回 true) — 否则上层 widget 可能误处理。
            if (key->ctrl && !key->shift && !key->alt
                && key->key_code == kVkLetterC) {
                if (!password_ && has_selection() && g_clipboard_writer) {
                    g_clipboard_writer(selected_text());
                }
                base.handled = true;
                return true;
            }
            const bool consumed = handle_key_down(key->key_code, key->shift);
            if (consumed) {
                base.handled = true;
            }
            return consumed;
        }
        return false;
    }

    // 鼠标 — 三类:Right MouseDown 派发右键 handler;Left MouseDown 移光标
    // 并 arm 拖选;Left MouseUp 结束拖选。Left/Right Move 走 on_mouse_move
    // 虚函数(参考 §pointer-move-routing),不在这里处理。
    if (auto* m = std::get_if<MouseEvent>(&ev)) {
        if (m->kind == EventKind::MouseDown
            && m->button == MouseButton::Right
            && enabled()
            && g_right_click_handler) {
            g_right_click_handler(*this, m->position);
            base.handled = true;
            return true;
        }
        if (m->kind == EventKind::MouseDown
            && m->button == MouseButton::Left
            && enabled()) {
            const std::size_t idx = byte_index_at_x(m->position.x);
            // 单击:把光标移到 idx,清选区(extend_selection=false)。anchor
            // 跟着 cursor 走 → on_mouse_move 拖动时再 extend → 形成选区。
            set_cursor_pos(idx, /*extend_selection=*/false);
            dragging_ = true;
            base.handled = true;
            return true;
        }
        if (m->kind == EventKind::MouseUp
            && m->button == MouseButton::Left) {
            // Up 时即便没拖动也复位 — 没影响,且能兜底"拖到 widget 外松开
            // 又回来"的边界 case。
            dragging_ = false;
            base.handled = true;
            return true;
        }
    }

    // 字符输入:默认 dispatch 已经能调 on_text_input,但这里我们要自己处理"先删
    // 选区再插入"的语义,避免 on_text_input 被调时 cursor 状态错位。
    //
    // 接受任何 ≥ 0x20 的码点(放行 CJK / Latin / 标点 / Emoji)。低于 0x20 的控
    // 制字符(Tab / CR / 等)由 KeyEvent 路径处理。0x7F (DEL) 也走 KeyEvent。
    if (auto* text = std::get_if<TextInputEvent>(&ev)) {
        if (enabled() && text->code_point >= 32U && text->code_point != 0x7FU) {
            char buf[5] = {0};
            const int n = encode_utf8_codepoint(text->code_point, buf);
            if (n > 0) {
                insert_bytes_at_cursor(std::string(buf, static_cast<std::size_t>(n)));
                base.handled = true;
                return true;
            }
        }
        return false;
    }

    return Widget::on_event(ev);
}

void TextInput::insert_char_at_cursor(char value) {
    if (has_selection()) {
        delete_selection();
    }
    std::string next = text();
    next.insert(next.begin() + static_cast<std::ptrdiff_t>(cursor_pos_), value);
    replace_text(std::move(next), cursor_pos_ + 1U);
}

void TextInput::insert_bytes_at_cursor(const std::string& utf8) {
    if (has_selection()) {
        delete_selection();
    }
    if (utf8.empty()) return;
    std::string next = text();
    next.insert(cursor_pos_, utf8);
    replace_text(std::move(next), cursor_pos_ + utf8.size());
}

void TextInput::delete_selection() {
    const std::size_t lo = selection_min();
    const std::size_t hi = selection_max();
    if (lo == hi) {
        return;
    }
    std::string next = text();
    next.erase(lo, hi - lo);
    replace_text(std::move(next), lo);
}

void TextInput::replace_text(std::string new_text, std::size_t new_cursor) {
    const bool changed = text_.set(std::move(new_text));
    cursor_pos_ = std::min(new_cursor, text_.get().size());
    selection_anchor_ = cursor_pos_;
    if (changed) {
        mark_dirty(DirtyFlags::Paint);
    } else {
        // text 没变但光标可能动过（例如 Home/End），仍要刷一次 paint。
        mark_dirty(DirtyFlags::Paint);
    }
}

bool TextInput::handle_key_down(std::int32_t key_code, bool shift) {
    if (!enabled()) {
        return false;
    }

    switch (key_code) {
    case kVkBack:
        if (has_selection()) {
            delete_selection();
            return true;
        }
        if (cursor_pos_ == 0) {
            return false;
        }
        backspace();
        return true;

    case kVkDelete:
        if (has_selection()) {
            delete_selection();
            return true;
        }
        if (cursor_pos_ >= text().size()) {
            return false;
        }
        {
            std::string next = text();
            next.erase(cursor_pos_, 1U);
            replace_text(std::move(next), cursor_pos_);
        }
        return true;

    case kVkLeft: {
        const std::size_t target = cursor_pos_ > 0 ? cursor_pos_ - 1U : cursor_pos_;
        set_cursor_pos(target, shift);
        return true;
    }

    case kVkRight: {
        const std::size_t target = cursor_pos_ < text().size() ? cursor_pos_ + 1U : cursor_pos_;
        set_cursor_pos(target, shift);
        return true;
    }

    case kVkHome:
        set_cursor_pos(0, shift);
        return true;

    case kVkEnd:
        set_cursor_pos(text().size(), shift);
        return true;

    default:
        return false;
    }
}

void TextInput::on_mouse_move(PointF position) {
    // 仅在 Left 按下后的拖动期间才扩选区;hover-move 不动光标。anchor 已
    // 在 MouseDown 时被 set_cursor_pos(extend=false) 设到落点,这里只移
    // cursor_pos_ → selection_min/max 自然就是拖动范围。
    if (!dragging_ || !enabled()) return;
    const std::size_t idx = byte_index_at_x(position.x);
    set_cursor_pos(idx, /*extend_selection=*/true);
}

void TextInput::paint(PaintContext& context) const {
    const auto& c = theme::colors();

    // 字段框体：根据 state 选边框色，先于 focus 态。
    Color border_default = c.field_border;
    Color border_focus = c.field_border_focus;
    Color helper_color = c.text_muted;
    switch (state_) {
    case TextInputState::Default: break;
    case TextInputState::Error:
        border_default = c.danger;
        border_focus = c.danger_hover;
        helper_color = c.danger;
        break;
    case TextInputState::Success:
        border_default = c.success;
        border_focus = c.success;
        helper_color = c.success;
        break;
    }

    // 主字段区域：如果有 label/helper，字段区只占中间一段 height。
    const float label_h = label_.empty() ? 0.0F : 18.0F;
    const float helper_h = helper_.empty() ? 0.0F : 16.0F;
    const RectF field{
        frame().x,
        frame().y + label_h,
        frame().width,
        frame().height - label_h - helper_h,
    };

    if (!label_.empty()) {
        const Color label_color = enabled() ? c.text_secondary : c.text_disabled;
        context.draw_text(RectF{frame().x, frame().y, frame().width, label_h},
                          label_, label_color, TextAlignment::Leading, 12.0F, true);
    }

    const Color border = focused() ? border_focus : border_default;
    const Color background = focused() ? c.field_bg_active
                                       : (hovered() ? c.field_bg_hover : c.field_bg);

    context.fill_rounded_rect(field, background, theme::radius().md);
    context.stroke_rounded_rect(field, border, theme::radius().md, focused() ? 1.5F : 1.0F);

    // leading/trailing icon 槽各占 24px，文本区居中夹在中间。
    const float slot_w = 24.0F;
    const float padding = 12.0F;
    const bool has_leading = !leading_.empty();
    const bool has_trailing = !trailing_.empty();

    if (has_leading) {
        context.draw_text(
            RectF{field.x + padding, field.y, slot_w, field.height},
            leading_, c.text_muted, TextAlignment::Center, 13.0F, false);
    }
    if (has_trailing) {
        context.draw_text(
            RectF{field.x + field.width - padding - slot_w, field.y, slot_w, field.height},
            trailing_, c.text_muted, TextAlignment::Center, 13.0F, false);
    }

    const float text_left = field.x + padding + (has_leading ? slot_w + 6.0F : 0.0F);
    const float text_right = field.x + field.width - padding
                           - (has_trailing ? slot_w + 6.0F : 0.0F);
    const RectF text_rect{text_left, field.y, text_right - text_left, field.height};

    // 密码态替换为 • 字符，长度保持
    std::string display_text;
    if (text().empty()) {
        display_text = placeholder_;
    } else if (password_) {
        display_text.reserve(text().size() * 3);  // UTF-8 '•' = 3 bytes
        for (std::size_t i = 0; i < text().size(); ++i) {
            display_text += "\xe2\x80\xa2";  // U+2022 BULLET
        }
    } else {
        display_text = text();
    }

    // 选区高亮 — 走 Application::measure_text_width 实测,避免 kCharAdvance
    // 估算导致长串 ASCII / 数字 / 标点选区漏盖末尾几字符(典型 bug:IP 地址
    // "156.239.24.58" 全选,高亮只覆盖前 9 字符,尾部 "4.58" 外露 — 因为
    // Segoe UI 下 Latin 实际 advance > kCharAdvance)。
    //
    // 注意 paint 后面会把光标 "|" 字符插入 render_text 的 cursor_pos_ 处,
    // **所有 byte 偏移 > cursor_pos_ 的字符整体右移一个 "|" 宽度**。如果
    // 选区是"从末尾反向选回开头"(anchor 在末尾,cursor 在 0),"|" 在最
    // 前面,所有被选字符都被往右推 — 必须把这个偏移加到 visual_x_of_byte。
    // 否则高亮末端少盖一个 "|" 宽度,视觉上最后一两字外露。
    //
    // 密码态:display_text 是每 byte 一个 BULLET(U+2022)的流,所以测
    // 的不是 text() 本身,而是 selection 区间对应的 BULLET 串。
    if (focused() && has_selection() && !text().empty()) {
        const std::size_t cp = std::min(cursor_pos_, text().size());
        auto measure_range = [&](std::size_t lo, std::size_t hi) -> float {
            if (hi <= lo) return 0.0F;
            std::string seg;
            if (password_) {
                seg.reserve((hi - lo) * 3);
                for (std::size_t i = lo; i < hi; ++i) seg += "\xe2\x80\xa2";
            } else {
                const std::size_t cap = std::min(hi, text().size());
                if (cap <= lo) return 0.0F;
                seg = text().substr(lo, cap - lo);
            }
            if (Application* app = Application::instance()) {
                return app->measure_text_width(seg, /*font_family=*/{},
                                                 /*font_size=*/13.0F,
                                                 /*bold=*/false);
            }
            // Application 不可用(测试 stub):退回估算,避免 0 宽看不见选区。
            return static_cast<float>(hi - lo) * kCharAdvance;
        };
        // "|" 宽度 — cursor 在选区起点(case B:cp==selection_min < selection_max)
        // 时,render_text 把所有被选字符整体右移一个 "|" 宽,选区右边界必须
        // 加上这个量;cursor 在选区尾部(case A)时,"|" 在选区之后,不影响。
        // 通用公式:byte b 的视觉 x = measure(text[0..b)) + (b > cp ? "|"宽 : 0)。
        auto measure_pipe_width = [&]() -> float {
            if (Application* app = Application::instance()) {
                return app->measure_text_width("|", /*font_family=*/{},
                                                 /*font_size=*/13.0F,
                                                 /*bold=*/false);
            }
            return kCharAdvance;
        };
        const float pipe_w = measure_pipe_width();
        auto visual_x_of_byte = [&](std::size_t b) -> float {
            float x = measure_range(0, b);
            if (b > cp) x += pipe_w;
            return x;
        };
        const float lo_x = text_left + visual_x_of_byte(selection_min());
        const float hi_x = text_left + visual_x_of_byte(selection_max());
        const float clamped_hi = std::min(hi_x, text_right);
        if (clamped_hi > lo_x) {
            context.fill_rect(
                RectF{lo_x, field.y + 6.0F, clamped_hi - lo_x, field.height - 12.0F},
                c.accent_soft);
        }
    }

    // 光标精确定位 — 把 "|" 当字符插到 cursor_pos 对应位置,让 DirectWrite
    // 自己测 advance,cursor x 永远精确。
    //
    //   * 非密码态:cp 是 byte 索引,直接 substr 拼。
    //   * 密码态:cp 也是 byte 索引,但 display_text 是 BULLET 流(每 byte
    //     一个 "•"),所以"插到 cp 个 BULLET 之后"等价于插到 byte cp 对应
    //     的视觉位置。原实现走单独 cursor_line_x = text_left + cp * 5px
    //     估算,实测 BULLET 比 5px 宽 2-3px,长密码累积偏差,光标会落后于
    //     真实字符末尾(用户输入 30 位后能差出 60-90px,光标"跑到中间")。
    //     现在改成跟非密码同款 — DirectWrite 实测每个 BULLET 宽度,"|"
    //     绝对精确。
    //   * placeholder (text().empty()) 时仍画 cursor_line,因为没文字可
    //     插 "|"。
    std::string render_text = display_text;
    bool draw_cursor_line = false;
    float cursor_line_x = text_left;
    if (focused() && !text().empty()) {
        const std::size_t cp = std::min(cursor_pos_, text().size());
        if (password_) {
            std::string masked;
            masked.reserve(text().size() * 3 + 1);
            for (std::size_t i = 0; i < cp; ++i) masked += "\xe2\x80\xa2";
            masked += "|";
            for (std::size_t i = cp; i < text().size(); ++i) masked += "\xe2\x80\xa2";
            render_text = std::move(masked);
        } else {
            render_text = text().substr(0, cp) + "|" + text().substr(cp);
        }
    } else if (focused() && text().empty()) {
        // placeholder 占位时画 cursor_line — 没字符可承载 "|"
        draw_cursor_line = true;
        cursor_line_x = text_left;
    }

    const Color text_color = text().empty() ? c.text_muted : c.text_primary;
    context.draw_text(text_rect, render_text, text_color, TextAlignment::Leading, 13.0F);

    if (draw_cursor_line) {
        context.line(PointF{cursor_line_x, field.y + 8.0F},
                     PointF{cursor_line_x, field.y + field.height - 8.0F},
                     c.text_primary, 1.0F);
    }

    if (!helper_.empty()) {
        context.draw_text(
            RectF{frame().x, field.y + field.height + 2.0F, frame().width, helper_h},
            helper_, helper_color, TextAlignment::Leading, 11.0F);
    }
}

} // namespace hui
