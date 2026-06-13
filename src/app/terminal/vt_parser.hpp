#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace jtcli {

// Minimal DEC ANSI / xterm parser. Implements the subset needed to make
// `clear`, `ls --color`, bash prompt redraw and a basic vim splash work
// without garbled output:
//
//   * UTF-8 decoding in the Ground state
//   * C0 controls (BS, HT, LF/VT/FF, CR, BEL)
//   * ESC ... (single-char escape, mostly ignored)
//   * CSI <params> <final>
//       cursor moves: A (up) B (down) C (right) D (left) G (col)
//       cursor pos:   H, f
//       erase:        J (display) K (line)
//       SGR:          m  (8-color FG/BG + bold + reset; 256/truecolor TODO)
//   * OSC ... BEL | ESC \   (consumed and ignored — title etc.)
//
// Anything else falls through silently. Non-goals for Phase 1: scrollback
// regions, alternate screen, modes, mouse reports — they get added later
// once the cell grid is solid.
//
// State machine reference:
//   https://www.vt100.net/emu/dec_ansi_parser
//   https://invisible-island.net/xterm/ctlseqs/ctlseqs.html
//
// All callbacks fire synchronously from feed(); the Sink is expected to
// be the owning TerminalState which guards its own mutex.
class VtParser {
public:
    struct Sink {
        virtual ~Sink() = default;

        // Printable code-point. Sink applies current pen (SGR) to a Cell
        // and advances cursor (handling line wrap on its own — parser
        // doesn't know cols).
        virtual void put_char(char32_t cp) = 0;

        // C0 controls.
        virtual void backspace() = 0;
        virtual void carriage_return() = 0;
        virtual void newline() = 0;
        virtual void tab() = 0;
        virtual void bell() = 0;

        // Cursor moves. Relative deltas — sink clamps to grid.
        virtual void cursor_up(int n) = 0;
        virtual void cursor_down(int n) = 0;
        virtual void cursor_left(int n) = 0;
        virtual void cursor_right(int n) = 0;

        // Absolute cursor placement (1-based as per CSI). Sink converts
        // to its own 0-based coords and clamps.
        virtual void cursor_to(int row, int col) = 0;
        virtual void cursor_to_col(int col) = 0;

        // CSI s / u (SCO save / restore cursor — also DECSC/DECRC variants).
        // vim, less, fzf and assorted prompt frameworks (powerline, starship)
        // wrap repaint blocks in `ESC [ s ... ESC [ u` to anchor the cursor
        // before drawing decorations and snap it back after. Without this
        // pair their cursor lands wherever the last decoration ended.
        virtual void save_cursor() = 0;
        virtual void restore_cursor() = 0;

        // Erase. mode is 0=below/right of cursor, 1=above/left of cursor,
        // 2=entire screen/line.
        virtual void erase_in_display(int mode) = 0;
        virtual void erase_in_line(int mode) = 0;

        // CSI Ps P — DCH (Delete Character)。删除从光标开始的 N 个字符,
        // 右侧字符向左移 N 列,行尾补 N 个空白 cell(bg = pen_.bg)。光标
        // 位置不变,N 默认 1。bash readline 在替换更短的历史命令时(差量
        // 重画路径)走这条擦尾巴,不发 CSI K。没实现这条 → 旧命令尾巴
        // 留在 cells 里,新短命令 overwrite 前段后会看到拼接残留。
        virtual void delete_chars(int n) = 0;

        // SGR — params is the raw integer list from the CSI command. Sink
        // walks it and updates its pen (bold, fg, bg, reset, ...).
        virtual void set_sgr(const std::vector<int>& params) = 0;

        // CSI ? Ps h / l (DEC private mode set / reset). Phase 2 routes
        // 47 / 1047 / 1049 (alt-screen) here. Other modes ignored unless
        // the sink chooses to handle them.
        virtual void set_mode(int param, bool enabled) = 0;

        // CSI Ps ; Ps r — DECSTBM (Set Top and Bottom Margins,即 scroll
        // region)。top/bot 为 1-based 行号,top<=0 / bot<=0 由 sink clamp
        // 到 [1, rows] 默认全屏。vim / less / htop / mc 在主屏幕模式下
        // (没切 alt-screen,如 `less` 不带 -X) 用 scroll region 做 status
        // bar 锁定 + 内容区滚动。没这条支持的话 less 翻页时 status bar
        // 会随内容一起滚走。
        virtual void set_scroll_region(int top, int bot) = 0;

        // OSC 52 剪贴板序列。tmux / screen 用 `ESC ] 52 ; c ; <base64>`
        // 把远端复制的内容推到本地剪贴板。text 已经 base64 解码为
        // UTF-8 明文;sink 负责调系统剪贴板 API 写入。
        virtual void set_clipboard(std::string text) = 0;
    };

    explicit VtParser(Sink& sink) : sink_{sink} {}

    void feed(std::string_view bytes);

    // Reset state — called on disconnect / clear so any half-parsed
    // sequence doesn't bleed into the next session.
    void reset() noexcept;

private:
    enum class State : std::uint8_t {
        Ground,
        Esc,
        CsiParam,
        OscString,
        // SCS (Select Character Set) intermediate:ESC ( <id> 形式的
        // 字符集选择。下一个字节是 charset id (B=ASCII, 0=DEC special
        // graphics, etc.),消费后回 Ground。
        EscIntermediateLParen,
    };

    // 当前 G0 字符集。put_char 在 emit 之前根据 charset 映射码点 — 比如
    // mc / lazygit / nnn 这类 TUI 切到 DEC special graphics 后,发出的
    // 0x71 (ASCII 'q') 表示 ─ 横线;0x6A 表示 ┘ 右下角;等等。映射不对
    // 的话画框线变成乱码字母 (出现 `qqqxqqq` 之类的字符串)。
    enum class CharSet : std::uint8_t {
        Ascii,
        DecSpecialGraphics,
    };

    void on_csi_dispatch_(char final_byte);
    void push_param_();
    void dispatch_osc_();

    Sink& sink_;
    State state_ {State::Ground};

    // CSI parameter accumulation. params_ holds the resolved integers for
    // `;`-separated arguments; current_param_ is the digits accumulated
    // since the last separator (-1 means "no digits yet" → defaults to 0).
    std::vector<int> params_;
    int current_param_ {-1};
    // CSI private-mode marker (e.g. `?` in CSI ?25h). We capture but
    // mostly ignore — needed so `CSI ?25l` (hide cursor) silently no-ops
    // instead of being dispatched as a regular CSI command.
    bool csi_private_ {false};

    // UTF-8 multi-byte decode. When we see a leading byte ≥ 0x80 we
    // accumulate continuation bytes into utf8_acc_; once utf8_remaining_
    // hits 0 we emit the resolved code-point as put_char.
    int utf8_remaining_ {0};
    char32_t utf8_acc_ {0};

    // G0 字符集状态。仅当 CharSet::DecSpecialGraphics 时才走映射;
    // ASCII (默认) 直通。
    CharSet g0_ {CharSet::Ascii};

    // OSC payload buffer。进入 OscString 状态后逐字节累积,终止时
    // (BEL / ESC \) 整段 dispatch_osc_() 解析命令号和参数。
    std::string osc_buf_;
};

}  // namespace jtcli
