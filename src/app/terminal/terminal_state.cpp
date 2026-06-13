#include "app/terminal/terminal_state.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include "app/clipboard.hpp"

namespace jtcli {

namespace {

// Tab stop every 8 columns — matches xterm default.
constexpr int kTabStop = 8;

}  // namespace

// Public free function (declared in terminal_state.hpp) — also used by
// TerminalView's renderer to allocate 2× kCellW for wide glyph rects.
bool is_wide_codepoint(char32_t cp) noexcept {
    if (cp < 0x1100U) return false;
    return
        (cp >= 0x1100U  && cp <= 0x115FU)  ||  // Hangul Jamo
        (cp >= 0x2329U  && cp <= 0x232AU)  ||  // angle brackets
        // Dingbats 星号子区 (U+2720-U+274F),只覆盖 npm / Claude Code spinner
        // 实际用到的 SIX/EIGHT POINTED BLACK STAR 类字符
        // (U+2722 / U+2736 / U+273B / U+273D 等)。
        // 注:Misc Symbols (U+2600-U+26FF) 和 Dingbats 其它子区里大部分
        // 字符(✓ U+2713 / ✗ U+2717 / ❌ U+274C / ➤ U+27A4 ...)在 mono
        // 字体里实际渲染 1 cell — claude TUI / npm 菜单大量用它们做装饰
        // 前缀,误标 wide 会让后面所有字符整体右移,跟 TUI 下一帧重绘的
        // 光标定位错位 → "消息行重复 / 菜单文字叠字"。区间收紧到 stars
        // 子段后这些 1-cell 字符回归正常,spinner 切半的修复仍生效。
        (cp >= 0x2720U  && cp <= 0x274FU)  ||  // Dingbats stars subblock
        (cp >= 0x2E80U  && cp <= 0x303EU)  ||  // CJK Radicals + Kangxi + symbols
        (cp >= 0x3041U  && cp <= 0x33FFU)  ||  // Hiragana, Katakana, Bopomofo, …
        (cp >= 0x3400U  && cp <= 0x4DBFU)  ||  // CJK Unified Ext A
        (cp >= 0x4E00U  && cp <= 0x9FFFU)  ||  // CJK Unified
        (cp >= 0xA000U  && cp <= 0xA4CFU)  ||  // Yi
        (cp >= 0xA960U  && cp <= 0xA97FU)  ||  // Hangul Jamo Ext-A
        (cp >= 0xAC00U  && cp <= 0xD7A3U)  ||  // Hangul Syllables
        (cp >= 0xF900U  && cp <= 0xFAFFU)  ||  // CJK Compat Ideographs
        (cp >= 0xFE30U  && cp <= 0xFE4FU)  ||  // CJK Compat Forms
        (cp >= 0xFE50U  && cp <= 0xFE6FU)  ||  // Small / fullwidth punct
        (cp >= 0xFF00U  && cp <= 0xFF60U)  ||  // Fullwidth ASCII
        (cp >= 0xFFE0U  && cp <= 0xFFE6U)  ||  // Fullwidth signs
        (cp >= 0x1F300U && cp <= 0x1F64FU) ||  // Emoji (misc/symbols/emoticons)
        (cp >= 0x1F900U && cp <= 0x1F9FFU) ||  // Supplemental symbols / emoji
        (cp >= 0x20000U && cp <= 0x2FFFDU) ||  // CJK Ext B-F
        (cp >= 0x30000U && cp <= 0x3FFFDU);    // CJK Ext G
}

TerminalState::TerminalState()
    : parser_{std::make_unique<VtParser>(*this)} {
    storage_cols_ = cols_;
    cells_.assign(static_cast<std::size_t>(storage_cols_) * rows_, TermCell{});
    row_wrapped_.assign(static_cast<std::size_t>(rows_), false);
    scroll_top_ = 0;
    scroll_bot_ = rows_ - 1;
}

void TerminalState::append(std::string_view bytes) {
    if (bytes.empty()) return;
    {
        std::lock_guard<std::mutex> lk(mu_);
        parser_->feed(bytes);
    }
    bump_generation_();
}

void TerminalState::clear() {
    {
        std::lock_guard<std::mutex> lk(mu_);
        parser_->reset();
        clear_grid_locked_();
        scrollback_.clear();
        saved_main_cells_.clear();
        on_alt_ = false;
        cur_r_ = 0;
        cur_c_ = 0;
        pen_ = TermCell{};
        saved_cursor_valid_ = false;
        scroll_top_ = 0;
        scroll_bot_ = rows_ - 1;
    }
    bump_generation_();
}

void TerminalState::set_size(int cols, int rows) {
    if (cols <= 0 || rows <= 0) return;
    std::lock_guard<std::mutex> lk(mu_);
    if (cols == cols_ && rows == rows_) return;

    // 2026-05-13 进化版 reflow:**不切 chunks**。旧 active 区按 row_wrapped_
    // 拼成 logical lines 后,每条 line 作为一整行写到新 cells_,**不再按
    // new_cols 切**。这样缩小窗口时长行被原样保留,视觉上不再有"短尾
    // 空白 chunk"。新 storage_cols_ = max(view_cols, longest_logical_line);
    // 长行保存在 storage 里,TerminalView paint 按 view_cols 截显(超出
    // 部分靠横向滚动看)。
    //
    // 旧版"切 chunks"算法:见 git log 2026-05-12 提交。
    //
    // 算法步骤:
    //   1. 取 active 区(0..cur_r_),按 row_wrapped_ 拼成 logical lines,
    //      每条 line 末尾 strip default-blank padding。同时记 cursor 在所属
    //      line 的线性位置。
    //   2. 算 new_storage_cols = max(new_cols, longest_logical_line)。
    //   3. 每条 logical line 整条作为一新 row,**不切 chunks**;长行(>=new_cols)
    //      被原样保留在 cells_ row 内,view 外靠横向滚动看。
    //   4. 总行数 > new_rows 时,顶部 overflow 推 scrollback(scrollback row
    //      也可能比 view_cols 长,反正 view 也支持横向滚动)。
    //   5. 写入新 cells_(stride=new_storage_cols)+ row_wrapped_(reflow 后
    //      每条 line 是独立硬行,全 false)。
    //   6. cursor:new_row = cursor_logical_idx (相对 overflow),new_col = cursor_linear。
    const int old_cols = cols_;          // view cols(bash auto-wrap 边界)
    const int old_storage_cols = storage_cols_;  // cells_ row stride
    const int old_rows = rows_;
    const int old_active = std::clamp(cur_r_ + 1, 0, old_rows);
    const int cursor_r = std::clamp(cur_r_, 0, old_rows - 1);
    const int cursor_c = std::clamp(cur_c_, 0, old_storage_cols - 1);

    auto is_blank = [](const TermCell& c) noexcept {
        return c.ch == U' ';
    };

    // === 步骤 1:active 区 → logical lines + cursor 线性位置 ===
    struct Logical { std::vector<TermCell> cells; };
    std::vector<Logical> lines;
    int cursor_line_idx = -1;
    int cursor_linear = 0;
    for (int r = 0; r < old_active; ++r) {
        const bool wrapped = (r > 0)
            && r < static_cast<int>(row_wrapped_.size())
            && row_wrapped_[r];
        if (r == 0 || !wrapped) {
            lines.emplace_back();
        }
        const std::size_t cur_line_len_before = lines.back().cells.size();
        // 算该 row 真实内容长度:从末尾找最后一个非 ' ' cell。
        // 不能直接拼 old_storage_cols(可能 > old_cols,bash 在 cols 边界
        // auto-wrap,row 的 [cols, storage_cols) 区间永远是 default,拼进去
        // 会把 default 嵌到 logical line 中段产生空白)。
        //
        // 例(多次 reflow 后 storage=200, view=140):row r 写满 140 cells
        // 后 auto-wrap,row 长度 200 但实际内容只 [0,140)。如果 row r+1 也
        // 是 wrapped 来,row r+1 内容只在 [0, wrap_count)。
        // 此处只拼 [0, row_content_len),logical line 拼接干净。
        int row_content_len = old_storage_cols;
        const auto* row_ptr = &cells_[
            static_cast<std::size_t>(r) * old_storage_cols];
        while (row_content_len > 0
               && row_ptr[row_content_len - 1].ch == U' ') {
            --row_content_len;
        }
        // 如果是 wrap 接续行(下一行 wrapped),保证至少拼 old_cols(因为
        // wrap 触发意味着前一行写满 cols,前一行内容长 = cols,不该被截短)
        const bool next_wrapped = (r + 1 < old_active)
            && (r + 1 < static_cast<int>(row_wrapped_.size()))
            && row_wrapped_[r + 1];
        if (next_wrapped && row_content_len < old_cols) {
            row_content_len = old_cols;
        }
        const auto row_begin = cells_.begin()
            + static_cast<std::ptrdiff_t>(r) * old_storage_cols;
        lines.back().cells.insert(lines.back().cells.end(),
            row_begin, row_begin + row_content_len);
        if (r == cursor_r) {
            cursor_line_idx = static_cast<int>(lines.size()) - 1;
            cursor_linear = static_cast<int>(cur_line_len_before) + cursor_c;
        }
    }
    // 每条 logical line strip trailing blanks。删 default ch==U' ' 的尾部 cell。
    for (auto& line : lines) {
        while (!line.cells.empty() && is_blank(line.cells.back())) {
            line.cells.pop_back();
        }
    }
    if (cursor_line_idx >= 0
        && cursor_line_idx < static_cast<int>(lines.size())) {
        const int len = static_cast<int>(lines[cursor_line_idx].cells.size());
        if (cursor_linear > len) cursor_linear = len;
    }

    // === 步骤 1.5:长行中段 default 空格压缩 ===
    // 部分服务端程序输出的日志带"字段对齐"padding(连续多空格),
    // 在 140 cols 时被 wrap 切到 cell 90~120 视觉不显眼;reflow 长行
    // 拼回一整行后,中段大段空白在最大化窗口下变得突兀。这里
    // **对超过 new_cols 的长行**做"连续 >=5 个 default-space 缩到 1"。
    // 短行(<=new_cols)不动 — 保护 ASCII 表格 / ls -l 等列对齐输出。
    //
    // cursor_linear 跟着压缩:cursor 落在压缩段内 → clamp 到段前位置;
    // 落在压缩段后 → 减去删减量。绝大多数场景 cursor 在最后一条 logical
    // line(空 prompt 行,无压缩),不受影响。
    //
    // 违反 VT 透传规范 — 视觉体验为先。
    constexpr int kSpaceRunMin = 5;
    auto is_default_space = [](const TermCell& c) noexcept {
        return c.ch == U' ' && c.fg == TermColor::Default
            && c.bg == TermColor::Default && c.attrs == 0;
    };
    for (std::size_t li = 0; li < lines.size(); ++li) {
        auto& cells = lines[li].cells;
        if (static_cast<int>(cells.size()) <= cols) continue;  // 短行不动
        std::vector<TermCell> compacted;
        compacted.reserve(cells.size());
        int total_removed_before_cursor = 0;
        int run_start = -1;
        for (int i = 0; i <= static_cast<int>(cells.size()); ++i) {
            const bool eob = (i == static_cast<int>(cells.size()));
            const bool is_sp = !eob && is_default_space(cells[i]);
            if (is_sp) {
                if (run_start < 0) run_start = i;
                continue;
            }
            // run 结束(碰到非空格 / 末尾)
            if (run_start >= 0) {
                const int run_len = i - run_start;
                if (run_len >= kSpaceRunMin) {
                    // 保留 1 个 default space 代替
                    compacted.push_back(TermCell{});
                    const int removed = run_len - 1;
                    // cursor 调整:cursor 落在压缩段内 → clamp 到段前
                    //             cursor 落在段后 → 减去 removed
                    if (static_cast<int>(li) == cursor_line_idx) {
                        if (cursor_linear > run_start
                            && cursor_linear < run_start + run_len) {
                            cursor_linear = run_start + 1;
                        } else if (cursor_linear >= run_start + run_len) {
                            cursor_linear -= removed;
                        }
                    }
                    total_removed_before_cursor += removed;
                } else {
                    // 短 run,原样保留
                    for (int k = run_start; k < i; ++k) {
                        compacted.push_back(cells[k]);
                    }
                }
                run_start = -1;
            }
            if (!eob) compacted.push_back(cells[i]);
        }
        (void)total_removed_before_cursor;
        cells = std::move(compacted);
    }

    // === 步骤 2:算 new_storage_cols ===
    int new_storage_cols = cols;
    for (const auto& line : lines) {
        if (static_cast<int>(line.cells.size()) > new_storage_cols) {
            new_storage_cols = static_cast<int>(line.cells.size());
        }
    }

    // === 步骤 3+4:每条 logical line → 一个新 row,overflow 推 scrollback ===
    const int total_new = static_cast<int>(lines.size());
    const int overflow = std::max(0, total_new - rows);
    if (!on_alt_) {
        for (int r = 0; r < overflow; ++r) {
            // scrollback 保存这条 logical line 原始长度的 cells(不 pad)。
            // 跟主 grid 的 storage_cols 解耦 — scrollback row 长度可能 < 也可能
            // > 当前 storage_cols,snapshot 时按 row.size() copy 处理。
            scrollback_.push_back(std::move(lines[r].cells));
            ++total_rows_pushed_;
            if (scrollback_.size() > kMaxScrollback) {
                scrollback_.pop_front();
            }
        }
    }

    // === 步骤 5:写入新 cells_ + row_wrapped_ ===
    cols_ = cols;
    rows_ = rows;
    storage_cols_ = new_storage_cols;
    cells_.assign(static_cast<std::size_t>(storage_cols_) * rows_, TermCell{});
    row_wrapped_.assign(static_cast<std::size_t>(rows_), false);
    const int kept = std::min(rows_, total_new - overflow);
    for (int r = 0; r < kept; ++r) {
        const auto& src = lines[overflow + r].cells;
        const std::size_t copy_w = std::min<std::size_t>(
            src.size(), static_cast<std::size_t>(storage_cols_));
        std::copy_n(src.begin(), copy_w,
                     cells_.begin() + static_cast<std::ptrdiff_t>(r) * storage_cols_);
        // reflow 出的 row 都是"硬行"(用 \n 切的 logical line 边界),wrapped=false
        row_wrapped_[r] = false;
    }

    // === 步骤 6:cursor 坐标调整 ===
    // cursor_c 必须 clamp 到 cols_-1(视口宽度),不是 storage_cols_。因为
    // bash 收到 SIGWINCH 后只知道 new_cols=cols_,会重画 prompt 在 cur_c_=0。
    // 如果我们把 cur_c_ 放在长行末尾(> cols_),bash 的下一字符 put_char
    // 触发的 wrap 检查会把光标推到错误位置。
    if (cursor_line_idx >= 0) {
        const int new_r = cursor_line_idx - overflow;
        cur_r_ = std::clamp(new_r, 0, rows_ - 1);
        cur_c_ = std::clamp(cursor_linear, 0, cols_ - 1);
    } else {
        cur_r_ = std::clamp(cur_r_, 0, rows_ - 1);
        cur_c_ = std::clamp(cur_c_, 0, cols_ - 1);
    }

    // Resize 后 scroll region 跟随重置成全屏 — 应用收到 SIGWINCH 后
    // 一般会重新 set_scroll_region 自己关心的范围(less/vim 都这么做),
    // 强行把旧 region 按比例缩放反而容易跟应用预期对不上。
    scroll_top_ = 0;
    scroll_bot_ = rows_ - 1;

    bump_generation_();
}

TerminalState::Frame TerminalState::snapshot_at(int offset, int h_offset) const {
    std::lock_guard<std::mutex> lk(mu_);
    Frame f;
    f.cols = cols_;
    f.rows = rows_;
    // Frame.cells size = cols × rows(view 尺寸,stride=cols)。snapshot 内部
    // 从源 cells_(stride=storage_cols)按 (h_offset, h_offset+cols) 范围
    // copy 到 f.cells。h_offset 是横向滚动量,长行超 cols 部分靠这个 offset
    // 看。max_row_width 仍然按真实长行宽度算,给 view 判滚动条用。
    f.cells.assign(static_cast<std::size_t>(cols_) * rows_, TermCell{});

    const int back = std::max(0, std::min(offset,
                                            static_cast<int>(scrollback_.size())));
    f.live = (back == 0);

    if (h_offset < 0) h_offset = 0;

    int max_w = 0;

    auto strip_blank_right = [](const TermCell* row, int width) {
        int rw = width;
        while (rw > 0 && row[rw - 1].ch == U' ') --rw;
        return rw;
    };

    // Top-anchor view(恢复 VT 标准):view dst=0 对应 live row 0(或 scrollback
    // 倒数 back 行起)。bash 写不满 view 时,底部留空白让用户感觉"还能继续
    // 输出"。这是 xterm / iTerm 默认行为。
    for (int dst = 0; dst < rows_; ++dst) {
        const int src = static_cast<int>(scrollback_.size()) + dst - back;
        if (src < 0) continue;
        if (src < static_cast<int>(scrollback_.size())) {
            const auto& row = scrollback_[static_cast<std::size_t>(src)];
            const int row_len = static_cast<int>(row.size());
            if (row_len > max_w) max_w = row_len;
            if (h_offset < row_len) {
                const int avail = row_len - h_offset;
                const std::size_t copy = std::min(avail, cols_);
                std::copy_n(row.begin() + h_offset, copy,
                             f.cells.begin() + static_cast<std::ptrdiff_t>(dst) * cols_);
            }
        } else {
            const int live_row = src - static_cast<int>(scrollback_.size());
            const TermCell* row_ptr =
                cells_.data() + static_cast<std::size_t>(live_row) * storage_cols_;
            const int row_len = strip_blank_right(row_ptr, storage_cols_);
            if (row_len > max_w) max_w = row_len;
            if (h_offset < storage_cols_) {
                const int avail = storage_cols_ - h_offset;
                const std::size_t copy = std::min(avail, cols_);
                std::copy_n(row_ptr + h_offset, copy,
                             f.cells.begin() + static_cast<std::ptrdiff_t>(dst) * cols_);
            }
        }
    }
    f.max_row_width = max_w;

    if (f.live) {
        // top-anchor:cursor 直接用 cur_r_ 作 view row 索引(view dst=cur_r_)
        f.cursor_row = cur_r_;
        f.cursor_col = cur_c_ - h_offset;
    } else {
        // No caret shown when viewing history — the live cursor is below
        // the visible window and doesn't make sense in this context.
        f.cursor_row = -1;
        f.cursor_col = -1;
    }
    return f;
}

int TerminalState::scrollback_lines() const {
    std::lock_guard<std::mutex> lk(mu_);
    return static_cast<int>(scrollback_.size());
}

std::optional<int> TerminalState::latest() const {
    return static_cast<int>(generation_.load(std::memory_order_acquire));
}

std::uint64_t TerminalState::generation() const noexcept {
    return generation_.load(std::memory_order_acquire);
}

// ---- Sink callbacks ---------------------------------------------------------
// All called under mu_ from append(). Generation bump happens once after
// feed() returns so a single chunk produces one repaint, not N.

void TerminalState::put_char(char32_t cp) {
    const bool wide = is_wide_codepoint(cp);
    const int needed = wide ? 2 : 1;

    if (cur_c_ + needed > cols_) {
        // Hit the right margin — wrap. For wide chars we need 2 cells;
        // wrap when only 1 col remains. Most VT-aware programs CR/LF
        // themselves but `echo`-ing long lines / `cat` of wide logs hit
        // this path.
        cur_c_ = 0;
        if (cur_r_ >= rows_ - 1) {
            scroll_up_locked_(1);
        } else {
            ++cur_r_;
        }
        // 关键标记:这是 auto-wrap 来的下一行,跟前一行逻辑上是同一行的延续。
        // set_size 时 reflow 算法看到 wrapped=true 会把连续 wrapped 行拼成
        // logical line 重新切。显式换行 (carriage_return / newline / cursor_to)
        // 不动 row_wrapped_,目标行保持 "硬行" 语义。
        if (cur_r_ >= 0 && cur_r_ < static_cast<int>(row_wrapped_.size())) {
            row_wrapped_[cur_r_] = true;
        }
    }

    TermCell& lead = at_locked_(cur_r_, cur_c_);
    lead.ch = cp;
    lead.fg = pen_.fg;
    lead.bg = pen_.bg;
    lead.attrs = pen_.attrs;
    lead.fg_rgb = pen_.fg_rgb;
    lead.bg_rgb = pen_.bg_rgb;

    if (wide) {
        // Trailing half: empty glyph (renderer pushes a space which the
        // wide-glyph naturally overlaps), but copy fg/bg/attrs/rgb so any
        // bg fill / inverse paints contiguously across both cells.
        TermCell& trail = at_locked_(cur_r_, cur_c_ + 1);
        trail.ch = U'\0';
        trail.fg = pen_.fg;
        trail.bg = pen_.bg;
        trail.attrs = pen_.attrs;
        trail.fg_rgb = pen_.fg_rgb;
        trail.bg_rgb = pen_.bg_rgb;
    }

    cur_c_ += needed;
}

void TerminalState::backspace() {
    if (cur_c_ > 0) --cur_c_;
}

void TerminalState::carriage_return() {
    cur_c_ = 0;
}

void TerminalState::newline() {
    // 尊重 scroll region:cur_r 在 region 底时,只滚 region 内行;否则
    // 简单 ++cur_r 即可。region 之外的行(典型如 vim 顶部命令行 / less
    // 底部 status bar)不会被 touched。
    if (cur_r_ >= scroll_bot_) {
        scroll_up_locked_(1);
    } else if (cur_r_ < rows_ - 1) {
        ++cur_r_;
    }
}

void TerminalState::tab() {
    const int next = ((cur_c_ / kTabStop) + 1) * kTabStop;
    cur_c_ = std::min(next, cols_ - 1);
}

void TerminalState::bell() {
    // jtUI has no audio API and we don't render a visual bell. Silent.
}

void TerminalState::cursor_up(int n) {
    cur_r_ = std::max(0, cur_r_ - n);
}

void TerminalState::cursor_down(int n) {
    cur_r_ = std::min(rows_ - 1, cur_r_ + n);
}

void TerminalState::cursor_left(int n) {
    cur_c_ = std::max(0, cur_c_ - n);
}

void TerminalState::cursor_right(int n) {
    cur_c_ = std::min(cols_ - 1, cur_c_ + n);
}

void TerminalState::cursor_to(int row, int col) {
    // CSI rows / cols are 1-based; clamp to grid.
    const int r = std::max(0, std::min(rows_ - 1, row - 1));
    const int c = std::max(0, std::min(cols_ - 1, col - 1));
    cur_r_ = r;
    cur_c_ = c;
}

void TerminalState::cursor_to_col(int col) {
    const int c = std::max(0, std::min(cols_ - 1, col - 1));
    cur_c_ = c;
}

void TerminalState::save_cursor() {
    saved_cur_r_ = cur_r_;
    saved_cur_c_ = cur_c_;
    saved_pen_ = pen_;
    saved_cursor_valid_ = true;
}

void TerminalState::restore_cursor() {
    if (!saved_cursor_valid_) {
        // xterm convention: restore with no prior save → home + default pen.
        // Mirror it so prompt frameworks that issue a stray CSI u after
        // reconnect don't leave the cursor wherever it landed.
        cur_r_ = 0;
        cur_c_ = 0;
        pen_ = TermCell{};
        return;
    }
    // Clamp to current grid — a resize could have shrunk us since the save.
    cur_r_ = std::clamp(saved_cur_r_, 0, rows_ - 1);
    cur_c_ = std::clamp(saved_cur_c_, 0, cols_ - 1);
    pen_ = saved_pen_;
}

void TerminalState::erase_in_display(int mode) {
    // mode 0: cursor → end-of-screen
    // mode 1: start-of-screen → cursor
    // mode 2: entire screen
    auto blank = [&](int r, int c) {
        TermCell& cell = at_locked_(r, c);
        cell = TermCell{};
        cell.bg = pen_.bg;
        cell.bg_rgb = pen_.bg_rgb;  // honour current bg (incl. truecolor)
    };
    switch (mode) {
    case 0:
        for (int c = cur_c_; c < cols_; ++c) blank(cur_r_, c);
        for (int r = cur_r_ + 1; r < rows_; ++r) {
            for (int c = 0; c < cols_; ++c) blank(r, c);
        }
        break;
    case 1:
        for (int r = 0; r < cur_r_; ++r) {
            for (int c = 0; c < cols_; ++c) blank(r, c);
        }
        for (int c = 0; c <= cur_c_ && c < cols_; ++c) blank(cur_r_, c);
        break;
    case 2:
    case 3:  // 3 = also erase scrollback (we don't have any → same effect)
        for (int r = 0; r < rows_; ++r) {
            for (int c = 0; c < cols_; ++c) blank(r, c);
        }
        break;
    default: break;
    }
}

void TerminalState::erase_in_line(int mode) {
    auto blank = [&](int c) {
        TermCell& cell = at_locked_(cur_r_, c);
        cell = TermCell{};
        cell.bg = pen_.bg;
        cell.bg_rgb = pen_.bg_rgb;
    };
    switch (mode) {
    case 0:
        for (int c = cur_c_; c < cols_; ++c) blank(c);
        break;
    case 1:
        for (int c = 0; c <= cur_c_ && c < cols_; ++c) blank(c);
        break;
    case 2:
        for (int c = 0; c < cols_; ++c) blank(c);
        break;
    default: break;
    }
}

void TerminalState::delete_chars(int n) {
    // DCH:从光标位置开始删 N 个 cell,右侧字符向左移 N 列,行尾补 N 个
    // blank cell(bg = pen_.bg)。光标位置不变,操作只影响当前行,只在
    // [cur_c_, cols_) view 区间内动 — 不动 storage 末尾长行残留(那段
    // 靠 reflow 维护,DCH 概念上是 view editing 指令)。
    //
    // bash readline 替换更短的历史命令(或行内删字符 Ctrl-W/Ctrl-D)走这条
    // 路径擦尾巴,不发 CSI K。没实现 → 旧命令尾巴留在 cells,新短命令
    // overwrite 前段后视觉上看到拼接残留。
    //
    // wide-char 边界 edge case 不特殊处理:cell 数据按值复制,如果切到
    // 半个宽字符,左移后会出现孤立的 trail/lead — 视觉上是空 cell,跟
    // xterm 行为一致。
    if (n <= 0) return;
    if (cur_r_ < 0 || cur_r_ >= rows_) return;
    if (cur_c_ < 0 || cur_c_ >= cols_) return;

    const int max_n = cols_ - cur_c_;
    if (n > max_n) n = max_n;

    // 把 [cur_c_ + n, cols_) 区间左移到 [cur_c_, cols_ - n)
    for (int c = cur_c_; c < cols_ - n; ++c) {
        at_locked_(cur_r_, c) = at_locked_(cur_r_, c + n);
    }
    // 在 [cols_ - n, cols_) 填空白,带当前 pen bg
    for (int c = cols_ - n; c < cols_; ++c) {
        TermCell& cell = at_locked_(cur_r_, c);
        cell = TermCell{};
        cell.bg = pen_.bg;
        cell.bg_rgb = pen_.bg_rgb;
    }
}

void TerminalState::set_sgr(const std::vector<int>& params) {
    // Empty params == implicit reset (CSI m == CSI 0 m).
    if (params.empty() || (params.size() == 1 && params[0] == 0)) {
        pen_ = TermCell{};
        return;
    }
    // Walk params left-to-right. Skip 256-color / truecolor sub-sequences
    // (param 38;5;n / 38;2;r;g;b and 48; counterparts) — Phase 1 limit.
    for (std::size_t i = 0; i < params.size(); ++i) {
        const int p = params[i];
        if (p == 0) {
            pen_ = TermCell{};
        } else if (p == 1) {
            pen_.attrs |= term_attr::kBold;
        } else if (p == 4) {
            pen_.attrs |= term_attr::kUnderline;
        } else if (p == 7) {
            pen_.attrs |= term_attr::kInverse;
        } else if (p == 22) {
            pen_.attrs &= ~term_attr::kBold;
        } else if (p == 24) {
            pen_.attrs &= ~term_attr::kUnderline;
        } else if (p == 27) {
            pen_.attrs &= ~term_attr::kInverse;
        } else if (p >= 30 && p <= 37) {
            pen_.fg = static_cast<TermColor>(p - 30);  // Black..White
        } else if (p == 38) {
            // Extended fg. 38;5;n = 256-color palette, 38;2;r;g;b = truecolor.
            if (i + 1 < params.size()) {
                if (params[i + 1] == 5 && i + 2 < params.size()) {
                    const int idx = params[i + 2];
                    if (idx >= 0 && idx <= 255) {
                        pen_.fg = static_cast<TermColor>(idx);
                    }
                    i += 2;
                } else if (params[i + 1] == 2 && i + 4 < params.size()) {
                    pen_.fg = TermColor::Rgb;
                    pen_.fg_rgb.r = static_cast<std::uint8_t>(
                        std::clamp(params[i + 2], 0, 255));
                    pen_.fg_rgb.g = static_cast<std::uint8_t>(
                        std::clamp(params[i + 3], 0, 255));
                    pen_.fg_rgb.b = static_cast<std::uint8_t>(
                        std::clamp(params[i + 4], 0, 255));
                    i += 4;
                } else {
                    i += 1;
                }
            }
        } else if (p == 39) {
            pen_.fg = TermColor::Default;
        } else if (p >= 40 && p <= 47) {
            pen_.bg = static_cast<TermColor>(p - 40);
        } else if (p == 48) {
            if (i + 1 < params.size()) {
                if (params[i + 1] == 5 && i + 2 < params.size()) {
                    const int idx = params[i + 2];
                    if (idx >= 0 && idx <= 255) {
                        pen_.bg = static_cast<TermColor>(idx);
                    }
                    i += 2;
                } else if (params[i + 1] == 2 && i + 4 < params.size()) {
                    pen_.bg = TermColor::Rgb;
                    pen_.bg_rgb.r = static_cast<std::uint8_t>(
                        std::clamp(params[i + 2], 0, 255));
                    pen_.bg_rgb.g = static_cast<std::uint8_t>(
                        std::clamp(params[i + 3], 0, 255));
                    pen_.bg_rgb.b = static_cast<std::uint8_t>(
                        std::clamp(params[i + 4], 0, 255));
                    i += 4;
                } else {
                    i += 1;
                }
            }
        } else if (p == 49) {
            pen_.bg = TermColor::Default;
        } else if (p >= 90 && p <= 97) {
            pen_.fg = static_cast<TermColor>(8 + (p - 90));  // BrightBlack..BrightWhite
        } else if (p >= 100 && p <= 107) {
            pen_.bg = static_cast<TermColor>(8 + (p - 100));
        }
        // Other codes (italic, slow blink, framed, ...) — silently ignored.
    }
}

void TerminalState::scroll_up_locked_(int n) {
    if (n <= 0 || rows_ == 0) return;

    // 滚动只发生在 [scroll_top_, scroll_bot_] 闭区间内。region != 全屏
    // 时,这是 partial-screen scroll(less / vim 主屏幕模式下的内容区
    // 滚动),不入 scrollback —— 那不是 history,是 status bar 之上 /
    // 之下的临时内容。region == 全屏才入 scrollback。
    const int top = std::clamp(scroll_top_, 0, rows_ - 1);
    const int bot = std::clamp(scroll_bot_, top, rows_ - 1);
    const int region_h = bot - top + 1;
    const int rows_to_drop = std::min(n, region_h);
    // 这里的 row_w 是 cells_ 的 storage stride,即 storage_cols_。push 到
    // scrollback 时也是整 row(storage_cols_ 宽,可能比 cols_ 宽 — 长行 reflow
    // 残留)。
    const std::size_t row_w = static_cast<std::size_t>(storage_cols_);
    const bool full_screen_region = (top == 0 && bot == rows_ - 1);

    // Push each row that's about to scroll off the top of the region into
    // scrollback, oldest-first。alt-screen 永远不入(vim/less/htop 重绘
    // 频繁,会污染历史);非全屏 region 也不入。
    if (!on_alt_ && full_screen_region) {
        for (int r = top; r < top + rows_to_drop; ++r) {
            std::vector<TermCell> row(
                cells_.begin() + r * row_w,
                cells_.begin() + (r + 1) * row_w);
            scrollback_.push_back(std::move(row));
            ++total_rows_pushed_;
            if (scrollback_.size() > kMaxScrollback) {
                scrollback_.pop_front();
            }
        }
    }

    // 把 region 内 [top+n, bot] 行往上挪 n 行 → [top, bot-n]。
    // row_wrapped_ 同步挪,否则 set_size 看到的 wrap 关系跟实际内容错位。
    if (rows_to_drop < region_h) {
        for (int r = top; r <= bot - rows_to_drop; ++r) {
            std::copy_n(cells_.begin() + (r + rows_to_drop) * row_w,
                         row_w,
                         cells_.begin() + r * row_w);
            if (r < static_cast<int>(row_wrapped_.size())
                && (r + rows_to_drop) < static_cast<int>(row_wrapped_.size())) {
                row_wrapped_[r] = row_wrapped_[r + rows_to_drop];
            }
        }
    }
    // 清空 region 底部的 n 行,用当前 pen 的 bg;新空白行是 "硬行" 不是 wrap 延续。
    const int blank_start = std::max(top, bot - rows_to_drop + 1);
    for (int r = blank_start; r <= bot; ++r) {
        for (int c = 0; c < cols_; ++c) {
            TermCell& cell = at_locked_(r, c);
            cell = TermCell{};
            cell.bg = pen_.bg;
            cell.bg_rgb = pen_.bg_rgb;
        }
        if (r < static_cast<int>(row_wrapped_.size())) {
            row_wrapped_[r] = false;
        }
    }
}

void TerminalState::set_scroll_region(int top, int bot) {
    // 注:这是 VtParser::Sink 回调,**已在 append() 持 mu_ 的栈帧内**(见
    // 本文件 §"Sink callbacks" 区块注释:"All called under mu_ from append()")。
    // 早期版本这里又写了一个 lock_guard,2026-05-13 vim 启动时崩 — vim 一上来
    // 就发 CSI <top>;<bot> r,reader 线程同一次 append() 内 mu_ 被二次上锁,
    // std::mutex 非 recursive,MSVC 抛 std::system_error 没人 catch 直接
    // terminate→abort。
    //
    // 同样不该 bump_generation_ —— append() 整段处理完后会在返回前统一 bump
    // 一次(见 append() 末尾),Sink callback 里再 bump 是双重开销 + 跟其它
    // Sink 风格不一致(其它如 set_sgr / set_mode / save_cursor 都不 bump)。
    //
    // VtParser 传 1-based 行号,-1 表示「缺省 → 全屏」。先归一化到 0-based
    // 内部坐标,无效值兜底成全屏。top > bot 时也是 reset 全屏(xterm 行为)。
    const int t0 = (top  <= 0) ? 0          : (top - 1);
    const int b0 = (bot  <= 0) ? rows_ - 1  : (bot - 1);
    if (t0 < 0 || b0 < 0 || t0 >= rows_ || b0 >= rows_ || t0 >= b0) {
        scroll_top_ = 0;
        scroll_bot_ = rows_ - 1;
    } else {
        scroll_top_ = t0;
        scroll_bot_ = b0;
    }
    // DECSTBM 副作用:cursor 移到 region 顶左角(home),跟 xterm/VT100
    // 一致 — 应用通常 set_scroll_region 后立刻画 status bar / 内容区,
    // 期望从已知位置起绘。
    cur_r_ = scroll_top_;
    cur_c_ = 0;
}

void TerminalState::clear_grid_locked_() {
    // 清屏时把 storage 缩回视口宽度 — 长行残留只属于 reflow 历史,clear
    // 后正常无超长行,storage_cols_ = cols_ 节省内存。
    storage_cols_ = cols_;
    cells_.assign(static_cast<std::size_t>(storage_cols_) * rows_, TermCell{});
    row_wrapped_.assign(static_cast<std::size_t>(rows_), false);
}

void TerminalState::set_mode(int param, bool enabled) {
    // Lock-free entry — VtParser feeds always under mu_, so we're already
    // inside the lock when this fires.
    switch (param) {
    case 47:    // older alt-screen (no cursor save)
    case 1047:  // alt-screen with on-exit clear
    case 1049:  // alt-screen + cursor save / restore
        if (enabled && !on_alt_) {
            // Snapshot main, then move main into saved_, fill cells_ with
            // a fresh blank alt buffer at current cols/rows。alt 期间
            // storage_cols_ 重置为 cols_(alt buffer 简单不带长行残留)。
            saved_main_cells_        = std::move(cells_);
            saved_main_wrapped_      = std::move(row_wrapped_);
            saved_main_storage_cols_ = storage_cols_;
            saved_main_cur_r_        = cur_r_;
            saved_main_cur_c_        = cur_c_;
            saved_main_pen_          = pen_;
            storage_cols_ = cols_;
            cells_.assign(static_cast<std::size_t>(storage_cols_) * rows_, TermCell{});
            row_wrapped_.assign(static_cast<std::size_t>(rows_), false);
            cur_r_ = 0;
            cur_c_ = 0;
            pen_ = TermCell{};
            on_alt_ = true;
        } else if (!enabled && on_alt_) {
            // Restore main. saved_main_cells_ 在 storage stride = saved_main_storage_cols_
            // 下 size = saved_main_storage_cols_ × old_rows。alt 期间 resize 过会让
            // cols_/rows_ 变化 — 此时 best-effort 切回 cols_ 视口宽度,长行残留丢失
            // (alt 程序退出后通常立即重画 prompt 不依赖历史精确度)。
            storage_cols_ = cols_;
            const std::size_t want =
                static_cast<std::size_t>(storage_cols_) * rows_;
            if (saved_main_cells_.size() == want
                && saved_main_storage_cols_ == storage_cols_) {
                cells_ = std::move(saved_main_cells_);
            } else {
                cells_.assign(want, TermCell{});
                // best-effort:flat prefix
                const std::size_t copy =
                    std::min(saved_main_cells_.size(), want);
                std::copy_n(saved_main_cells_.begin(), copy,
                             cells_.begin());
            }
            if (saved_main_wrapped_.size() == static_cast<std::size_t>(rows_)) {
                row_wrapped_ = std::move(saved_main_wrapped_);
            } else {
                row_wrapped_.assign(static_cast<std::size_t>(rows_), false);
            }
            saved_main_cells_.clear();
            saved_main_wrapped_.clear();
            cur_r_ = std::min(saved_main_cur_r_, rows_ - 1);
            cur_c_ = std::min(saved_main_cur_c_, cols_ - 1);
            pen_ = saved_main_pen_;
            on_alt_ = false;
        }
        break;
    case 25:
        // Cursor visibility (?25h / ?25l). Ignored for now — the caret
        // we paint is always shown when focused.
        break;
    default:
        // 1, 7, 12, 1000, 2004, etc. — line-wrap, blink, mouse reporting,
        // bracketed paste. Phase 3 territory.
        break;
    }
}

void TerminalState::set_clipboard(std::string text) {
    // OSC 52: 远端把文本推到本地剪贴板。在 parser 锁内跑,但
    // write_clipboard_text 是 Win32 API 调用(OpenClipboard等),
    // 耗时极短(< 1ms),不会造成锁饥饿。
    if (!text.empty()) {
        write_clipboard_text(text);
    }
}

}  // namespace jtcli
