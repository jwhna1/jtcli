#pragma once

#include <atomic>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <string_view>
#include <vector>

#include "app/terminal/vt_parser.hpp"
#include "jtui/jtui.hpp"

namespace jtcli {

// xterm 256-color palette index + sentinels. Stored as uint16_t in Cell.
//   0..15   — basic ANSI 16 (8 normal + 8 bright)
//   16..231 — 6×6×6 RGB cube
//   232..255 — 24-step grayscale ramp
//   256     — Default (folds back to theme.text_primary / theme.bg_base)
//   257     — Rgb (24-bit truecolor, value lives in Cell::fg_rgb / bg_rgb)
enum class TermColor : std::uint16_t {
    Black = 0, Red, Green, Yellow, Blue, Magenta, Cyan, White,
    BrightBlack, BrightRed, BrightGreen, BrightYellow,
    BrightBlue, BrightMagenta, BrightCyan, BrightWhite,
    Default = 256,
    Rgb     = 257,
};

// 24-bit truecolor for TermColor::Rgb cells. Three bytes keeps Cell size
// reasonable; renderer converts to jtui::Color (4×float) at paint time.
struct TermRgb {
    std::uint8_t r {0};
    std::uint8_t g {0};
    std::uint8_t b {0};
    [[nodiscard]] constexpr bool operator==(const TermRgb& other) const noexcept {
        return r == other.r && g == other.g && b == other.b;
    }
};

// Per-cell attribute bits. Bold is currently the only one we honour at
// render time; underline / inverse / italic land later.
namespace term_attr {
constexpr std::uint8_t kBold      = 1u << 0;
constexpr std::uint8_t kUnderline = 1u << 1;
constexpr std::uint8_t kInverse   = 1u << 2;
}  // namespace term_attr

// One screen cell. ch is a raw Unicode code-point (UTF-32 internally;
// renderer encodes back to UTF-8 for draw_text). fg_rgb / bg_rgb only
// matter when fg / bg == TermColor::Rgb, but we always carry them so a
// single struct copy is enough to snapshot a cell.
struct TermCell {
    char32_t      ch     {U' '};
    TermColor     fg     {TermColor::Default};
    TermColor     bg     {TermColor::Default};
    std::uint8_t  attrs  {0};
    TermRgb       fg_rgb {};
    TermRgb       bg_rgb {};
};

// East-Asian-Wide / fullwidth detection. Returns true for code points that
// take TWO cells in a typical monospace terminal (CJK ideographs, Hangul,
// Hiragana / Katakana, fullwidth forms, emoji presentation). Conservative
// subset of UAX #11 — narrow / ambiguous chars stay 1-wide. Used both by
// the parser (to advance cursor by 2 / write a trail cell) and by the
// renderer (to allocate 2× kCellW for the glyph rect).
[[nodiscard]] bool is_wide_codepoint(char32_t cp) noexcept;

// Per-session terminal screen. Cell grid sized to (rows × cols), driven
// by VtParser fed from the SshSession reader thread. TerminalView calls
// snapshot() to pull a copy of the visible frame for painting; generation
// bumps on every parser tick, letting the view repaint via RealtimeSource.
//
// Phase 1 has no scrollback — when the cursor steps below the last row
// the top row scrolls off and is dropped. Scrollback history (mouse-wheel
// up to view past output) is a follow-up task.
class TerminalState : public jtui::RealtimeSource<int>, public VtParser::Sink {
public:
    TerminalState();

    TerminalState(const TerminalState&) = delete;
    TerminalState& operator=(const TerminalState&) = delete;

    void append(std::string_view bytes);
    void clear();

    // Resize the cell grid. Cursor clamps in-bounds. Out-of-range new
    // sizes (≤ 0) are no-ops. Cheap if size matches current.
    void set_size(int cols, int rows);

    // Snapshot of the current frame for rendering — copies to keep the
    // mutex hold short and avoid races during paint.
    //
    // 2026-05-13 改造:Frame.cells 是 view 视口大小(cols × rows)的扁平
    // 扫描出。snapshot_at(v_offset, h_offset) 内部从 cells_(stride=storage_cols_)
    // 按 (h_offset, h_offset+cols) 范围 copy 进 Frame.cells,view 直接画
    // size=cols 的行。max_row_width 告诉 TerminalView 长行最长宽度,用来
    // 算横向滚动条范围 + clamp h_scroll_offset 上限。
    struct Frame {
        int cols {0};            // 视口列数
        int rows {0};            // 视口行数
        int max_row_width {0};   // 行内容最长一条的宽度,横向滚动范围
        std::vector<TermCell> cells;  // size == cols * rows(view 视图)
        int cursor_row {0};
        int cursor_col {0};
        // True only when offset == 0 (looking at "live" tail). When false,
        // renderer hides the caret since it's drawing scrollback history.
        bool live {true};
    };
    [[nodiscard]] Frame snapshot() const { return snapshot_at(0, 0); }

    // Snapshot scrolled `offset` rows back from the live grid. offset == 0
    // returns the live grid (== snapshot()). offset == 1 returns a frame
    // whose top-most row is the most-recent scrollback row, then bottom
    // rows from the live grid. Larger offsets walk further into history.
    // Clamped to scrollback_lines().
    //
    // h_offset:横向滚动偏移(cell 单位),Frame.cells 内只填 [h_offset,
    // h_offset+cols) 这一段。长行超出 view_cols 部分通过这个偏移看。
    [[nodiscard]] Frame snapshot_at(int offset, int h_offset = 0) const;

    // How many rows currently sit in scrollback (= max valid offset).
    [[nodiscard]] int scrollback_lines() const;

    // 单调累加:这个 TerminalState 实例从创建开始,scrollback_ 一共 push 过多
    // 少行(包括被 cap 顶掉的旧行)。TerminalView 用它做绝对行号锚定 —
    // 选区 anchor 存绝对行号即可跨 scroll/cap-drop 保持稳定。clear() 之后
    // 不归零(已 clear 的内容选不到,继续累加不会跟新内容碰撞)。
    [[nodiscard]] std::uint64_t total_rows_pushed() const noexcept {
        std::lock_guard<std::mutex> lk(mu_);
        return total_rows_pushed_;
    }

    // True when the terminal is on the alternate screen (DECSET ?47/?1047/?1049
    // active). vim / less / htop / man 等 TUI 跑起来都会进 alt-screen。
    // TerminalView 用这个判断 PgUp/PgDn 该走本地 scrollback 还是转发给远端:
    // alt-screen 时转发(TUI 自己处理),主屏时本地翻历史。
    [[nodiscard]] bool is_alt_screen() const noexcept {
        std::lock_guard<std::mutex> lk(mu_);
        return on_alt_;
    }

    // 查询某 live row 是否是被前一行 auto-wrap 接续来的。给 TerminalView
    // 复制选区用 — wrap 接续行应该跟前一行视为同一逻辑行(无 \n)。
    // row 超出范围或不是 live row 返回 false。
    [[nodiscard]] bool is_row_wrapped(int row) const {
        std::lock_guard<std::mutex> lk(mu_);
        if (row < 0 || row >= static_cast<int>(row_wrapped_.size())) return false;
        return row_wrapped_[row];
    }

    // RealtimeSource<int> — generation as a sentinel; renderer reads
    // snapshot() directly. Same pattern as the old line-buffer impl.
    [[nodiscard]] std::optional<int> latest() const override;
    [[nodiscard]] std::uint64_t generation() const noexcept override;

    // VtParser::Sink callbacks. All run under mu_ via append().
    void put_char(char32_t cp) override;
    void backspace() override;
    void carriage_return() override;
    void newline() override;
    void tab() override;
    void bell() override;
    void cursor_up(int n) override;
    void cursor_down(int n) override;
    void cursor_left(int n) override;
    void cursor_right(int n) override;
    void cursor_to(int row, int col) override;
    void cursor_to_col(int col) override;
    void save_cursor() override;
    void restore_cursor() override;
    void erase_in_display(int mode) override;
    void erase_in_line(int mode) override;
    void delete_chars(int n) override;
    void set_sgr(const std::vector<int>& params) override;
    void set_mode(int param, bool enabled) override;
    void set_scroll_region(int top, int bot) override;
    void set_clipboard(std::string text) override;

private:
    void scroll_up_locked_(int n);
    void clear_grid_locked_();
    // cells_ 寻址用 storage_cols_ 作 row stride,>= cols_(视口宽度)。
    // put_char 等只会写到 cur_c_ < cols_ 的 cell(因为 auto-wrap 在 cols_ 触发),
    // 但 storage_cols_ 之后的 cell 永远不会被新内容写到 — 只有 reflow 时长行
    // 才能用到这部分存储。
    [[nodiscard]] TermCell& at_locked_(int r, int c) {
        return cells_[static_cast<std::size_t>(r) * storage_cols_ + c];
    }
    [[nodiscard]] const TermCell& at_locked_(int r, int c) const {
        return cells_[static_cast<std::size_t>(r) * storage_cols_ + c];
    }
    void bump_generation_() {
        generation_.fetch_add(1, std::memory_order_release);
    }

    mutable std::mutex mu_;
    int cols_ {80};
    int rows_ {24};
    // 扁平 row-major cells,stride = storage_cols_。storage_cols_ >= cols_。
    // 默认情况下 storage_cols_ == cols_(没有 reflow 长行残留时),resize
    // 后若发现 reflow 出的 logical line 比新 cols_ 长,storage_cols_ 调到
    // 该最长行宽度,长行内容完整存进 cells_ 该 row 区间,视口外靠横向滚动看。
    int storage_cols_ {80};
    std::vector<TermCell> cells_;
    // Auto-wrap 标记 — row_wrapped_[r]=true 表示 row r 是被前一行写满行尾
    // 触发的"自动续行",逻辑上跟 r-1 同一行;false 表示 r 是由显式 \n / CR
    // / cursor_to 等开新行的"硬行"。put_char auto-wrap 路径维护它,set_size
    // reflow 用它把连续 wrapped 行拼成 logical line 后按 new_cols 重新切。
    // 大小恒等于 rows_。
    std::vector<bool> row_wrapped_;
    int cur_r_ {0};
    int cur_c_ {0};
    TermCell pen_ {};  // attributes applied to subsequent put_char

    // Rows that scrolled off the top, oldest at front, newest at back.
    // Each row is exactly cols_ cells wide at the time it was pushed (we
    // don't reflow on resize — phase 2). Capped at kMaxScrollback to
    // bound memory; oldest rows drop when full. Not appended to while
    // on_alt_ — alt screen is ephemeral.
    std::deque<std::vector<TermCell>> scrollback_;
    static constexpr std::size_t kMaxScrollback = 5000;

    // 单调累加,等于"曾经 push 进 scrollback_ 的行数"。给 TerminalView 做
    // 绝对行号锚定用 — 即使 scrollback_ 满载丢掉了旧行,这个计数器也只
    // 增不减,新选区的 abs row id 永远不会跟旧的混。
    std::uint64_t total_rows_pushed_ {0};

    // Alt screen support (DECSET ?47 / ?1047 / ?1049). When `on_alt_` is
    // true, cells_ holds the alt buffer; saved_main_* are the main grid's
    // state at the time we entered alt and are restored on exit. Programs
    // like vim / less / htop swap to alt to avoid polluting scrollback.
    bool on_alt_ {false};
    std::vector<TermCell> saved_main_cells_;
    std::vector<bool> saved_main_wrapped_;
    int saved_main_storage_cols_ {0};
    int saved_main_cur_r_ {0};
    int saved_main_cur_c_ {0};
    TermCell saved_main_pen_ {};

    // Single-slot SCO/DEC cursor save (CSI s/u and ESC 7/8). Stores cursor
    // position + pen attributes; xterm-style cross-buffer save isn't split
    // per main/alt because most TUIs don't depend on that nuance and the
    // alt-screen ?1049 enter/exit already handles its own snapshot.
    int saved_cur_r_ {0};
    int saved_cur_c_ {0};
    TermCell saved_pen_ {};
    bool saved_cursor_valid_ {false};

    // DECSTBM (scroll region) 内部 0-based 闭区间。默认 [0, rows_-1] 等
    // 价于「整屏滚动」,跟原来无 region 行为一致。newline / scroll_up
    // 在 region 内滚,region 之外的行不被 touched (vim status bar /
    // less 底部命令栏靠这个保留)。region != 全屏时 scroll 不入 scrollback
    // (不是 history,是 partial-screen 滚动)。
    int scroll_top_ {0};
    int scroll_bot_ {23};  // set_size 会 reset 成 rows_-1

    std::atomic<std::uint64_t> generation_ {0};
    std::unique_ptr<VtParser> parser_;  // unique_ptr because Sink ref captured
};

}  // namespace jtcli
