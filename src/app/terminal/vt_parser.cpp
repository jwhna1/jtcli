#include "app/terminal/vt_parser.hpp"

#include <algorithm>
#include <cstdint>
#include <string>
#include <string_view>

namespace jtcli {

namespace {

constexpr unsigned char kEsc = 0x1B;
constexpr unsigned char kBel = 0x07;
constexpr unsigned char kBs  = 0x08;
constexpr unsigned char kHt  = 0x09;
constexpr unsigned char kLf  = 0x0A;
constexpr unsigned char kVt  = 0x0B;
constexpr unsigned char kFf  = 0x0C;
constexpr unsigned char kCr  = 0x0D;

// Returns the number of additional continuation bytes after the lead byte
// for a UTF-8 sequence, or -1 if the byte is invalid as a lead.
int utf8_seq_len(unsigned char lead) noexcept {
    if (lead < 0x80) return 0;
    if ((lead & 0xE0) == 0xC0) return 1;
    if ((lead & 0xF0) == 0xE0) return 2;
    if ((lead & 0xF8) == 0xF0) return 3;
    return -1;  // continuation byte (0x80-0xBF) appearing as lead = invalid
}

// DEC Special Graphics → Unicode 映射(标准 0x5F-0x7E 区间)。返回 0
// 表示「不在映射范围,原样返回」。映射表照 VT100 charset 0 标准定义,
// box drawing 字符走 U+25xx 范围,非 ASCII 字符在 jtUI / DirectWrite
// 渲染时会按 glyph width 为 1 绘制(我们的渲染器对单格 Unicode 已经
// 做过宽度判断)。
char32_t dec_special_graphics_map(char32_t cp) noexcept {
    switch (cp) {
    case 0x5F: return 0x00A0;  // NBSP (blank in original spec)
    case 0x60: return 0x25C6;  // ◆ diamond
    case 0x61: return 0x2592;  // ▒ checkerboard
    case 0x62: return 0x2409;  // ␉ HT symbol
    case 0x63: return 0x240C;  // ␌ FF symbol
    case 0x64: return 0x240D;  // ␍ CR symbol
    case 0x65: return 0x240A;  // ␊ LF symbol
    case 0x66: return 0x00B0;  // ° degree
    case 0x67: return 0x00B1;  // ± plus-minus
    case 0x68: return 0x2424;  // ␤ NL symbol
    case 0x69: return 0x240B;  // ␋ VT symbol
    case 0x6A: return 0x2518;  // ┘ right-bottom corner
    case 0x6B: return 0x2510;  // ┐ right-top corner
    case 0x6C: return 0x250C;  // ┌ left-top corner
    case 0x6D: return 0x2514;  // └ left-bottom corner
    case 0x6E: return 0x253C;  // ┼ crossing
    case 0x6F: return 0x23BA;  // ⎺ scan line 1
    case 0x70: return 0x23BB;  // ⎻ scan line 3
    case 0x71: return 0x2500;  // ─ horizontal line
    case 0x72: return 0x23BC;  // ⎼ scan line 7
    case 0x73: return 0x23BD;  // ⎽ scan line 9
    case 0x74: return 0x251C;  // ├ left T
    case 0x75: return 0x2524;  // ┤ right T
    case 0x76: return 0x2534;  // ┴ bottom T
    case 0x77: return 0x252C;  // ┬ top T
    case 0x78: return 0x2502;  // │ vertical line
    case 0x79: return 0x2264;  // ≤
    case 0x7A: return 0x2265;  // ≥
    case 0x7B: return 0x03C0;  // π
    case 0x7C: return 0x2260;  // ≠
    case 0x7D: return 0x00A3;  // £
    case 0x7E: return 0x00B7;  // · centered dot
    default:   return 0;
    }
}

}  // namespace

void VtParser::reset() noexcept {
    state_ = State::Ground;
    params_.clear();
    current_param_ = -1;
    csi_private_ = false;
    utf8_remaining_ = 0;
    utf8_acc_ = 0;
    g0_ = CharSet::Ascii;
    osc_buf_.clear();
}

void VtParser::feed(std::string_view bytes) {
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        const unsigned char b = static_cast<unsigned char>(bytes[i]);

        // ESC always restarts the parser, even mid-OSC, mid-UTF-8, etc.
        // (DEC-ANSI semantics — keeps malformed input from wedging us.)
        if (b == kEsc && state_ != State::OscString) {
            // Inside OscString, ESC may be the start of an ST terminator
            // (ESC \) so we don't treat it as a reset there; handled below.
            state_ = State::Esc;
            params_.clear();
            current_param_ = -1;
            csi_private_ = false;
            utf8_remaining_ = 0;
            utf8_acc_ = 0;
            continue;
        }

        switch (state_) {
        case State::Ground:
            if (utf8_remaining_ > 0) {
                if ((b & 0xC0) != 0x80) {
                    // Bad continuation — drop accumulator and re-dispatch.
                    utf8_remaining_ = 0;
                    utf8_acc_ = 0;
                    --i;
                    continue;
                }
                utf8_acc_ = (utf8_acc_ << 6) | (b & 0x3F);
                if (--utf8_remaining_ == 0) {
                    sink_.put_char(utf8_acc_);
                    utf8_acc_ = 0;
                }
                continue;
            }
            switch (b) {
            case kBel: sink_.bell(); break;
            case kBs:  sink_.backspace(); break;
            case kHt:  sink_.tab(); break;
            case kLf:
            case kVt:
            case kFf:  sink_.newline(); break;
            case kCr:  sink_.carriage_return(); break;
            default:
                if (b >= 0x20 && b < 0x80) {
                    char32_t cp = static_cast<char32_t>(b);
                    // G0 = DEC Special Graphics 时,0x5F-0x7E 走映射表
                    // 转 box drawing Unicode;映射表外区间(0x20-0x5E)
                    // 仍按 ASCII 直通,跟 xterm 行为一致。
                    if (g0_ == CharSet::DecSpecialGraphics) {
                        if (const char32_t mapped = dec_special_graphics_map(cp)) {
                            cp = mapped;
                        }
                    }
                    sink_.put_char(cp);
                } else if (b >= 0x80) {
                    const int extra = utf8_seq_len(b);
                    if (extra <= 0) {
                        // Invalid lead — drop. Some servers send Latin-1
                        // accidentally; rendering the raw byte would garble
                        // worse than skipping.
                        break;
                    }
                    const int payload_bits = 6 - extra;
                    utf8_acc_ = b & ((1U << payload_bits) - 1U);
                    utf8_remaining_ = extra;
                }
                // Other C0 (NUL, SI/SO, etc.) — ignore.
                break;
            }
            break;

        case State::Esc:
            // Single-character escapes we explicitly handle, then back to
            // Ground. ESC[ → CSI; ESC] → OSC. Otherwise drop.
            if (b == '[') {
                state_ = State::CsiParam;
                params_.clear();
                current_param_ = -1;
                csi_private_ = false;
            } else if (b == ']') {
                state_ = State::OscString;
                osc_buf_.clear();
            } else if (b == '(') {
                // SCS G0 select。下个字节是 charset id。
                state_ = State::EscIntermediateLParen;
            } else if (b == ')') {
                // SCS G1 select。我们不区分 G0/G1(SI/SO 当 noop),只跟
                // G0 — 但要消费下一个字节免得它被当 Ground 处理。
                state_ = State::EscIntermediateLParen;
            } else if (b == '7') {
                // DECSC: save cursor + attributes. Same intent as CSI s, but
                // older form — vim uses both interchangeably depending on
                // terminfo. Dispatch through the same sink hook.
                sink_.save_cursor();
                state_ = State::Ground;
            } else if (b == '8') {
                // DECRC: restore cursor + attributes saved by DECSC.
                sink_.restore_cursor();
                state_ = State::Ground;
            } else {
                // Includes 7-bit single-char escapes like ESC = (set
                // application keypad), ESC > (numeric keypad), ESC c
                // (full reset). Phase 1: ignore them.
                state_ = State::Ground;
            }
            break;

        case State::EscIntermediateLParen:
            // ESC ( <id>:G0 charset 选择。
            //   B = US ASCII (默认)
            //   0 = DEC Special Graphics (box drawing)
            //   其它 (A=UK, K=German, ...) 当 ASCII 处理。
            if (b == '0') {
                g0_ = CharSet::DecSpecialGraphics;
            } else {
                g0_ = CharSet::Ascii;
            }
            state_ = State::Ground;
            break;

        case State::CsiParam:
            if (b >= '0' && b <= '9') {
                if (current_param_ < 0) current_param_ = 0;
                current_param_ = current_param_ * 10 + (b - '0');
            } else if (b == ';') {
                push_param_();
                current_param_ = -1;
            } else if (b == '?' || b == '>' || b == '=' || b == '!') {
                // Private-mode prefix. Capture so we can ignore the whole
                // sequence rather than misdispatching its final byte.
                csi_private_ = true;
            } else if (b >= 0x40 && b <= 0x7E) {
                push_param_();
                if (csi_private_) {
                    if (b == 'h' || b == 'l') {
                        const bool enabled = (b == 'h');
                        for (int p : params_) {
                            sink_.set_mode(p, enabled);
                        }
                    }
                    // Other private CSI finals (DECSC / DECRC variants,
                    // device status, etc.) intentionally ignored — too
                    // many to enumerate, sinks treat absence as "default
                    // behaviour".
                } else {
                    on_csi_dispatch_(static_cast<char>(b));
                }
                state_ = State::Ground;
                params_.clear();
                current_param_ = -1;
                csi_private_ = false;
            } else if (b >= 0x20 && b <= 0x2F) {
                // Intermediate bytes (e.g. for SCS) — keep state, ignore.
            } else {
                // Anything else is malformed, bail.
                state_ = State::Ground;
            }
            break;

        case State::OscString:
            // OSC payloads: "ESC ] <command> ; <data> BEL" or
            // "ESC ] <command> ; <data> ESC \" (ST). We accumulate into
            // osc_buf_ and dispatch on terminator. Known commands:
            //   0/2 — set window title (ignored)
            //   52  — set clipboard (base64 payload)
            if (b == kBel) {
                dispatch_osc_();
                state_ = State::Ground;
            } else if (b == kEsc) {
                if (i + 1 < bytes.size() && bytes[i + 1] == '\\') {
                    ++i;  // consume the `\`
                    dispatch_osc_();
                    state_ = State::Ground;
                } else {
                    state_ = State::Esc;
                }
            } else {
                osc_buf_.push_back(static_cast<char>(b));
            }
            break;
        }
    }
}

void VtParser::push_param_() {
    params_.push_back(current_param_ < 0 ? 0 : current_param_);
}

void VtParser::on_csi_dispatch_(char final_byte) {
    // Default-1 helper: many CSI commands treat 0 / missing as 1.
    auto p1 = [&](std::size_t idx) -> int {
        if (idx >= params_.size()) return 1;
        return params_[idx] <= 0 ? 1 : params_[idx];
    };

    // Default-0 helper: J / K / m use 0 when absent.
    auto p0 = [&](std::size_t idx) -> int {
        if (idx >= params_.size()) return 0;
        return params_[idx];
    };

    switch (final_byte) {
    case 'A': sink_.cursor_up(p1(0)); break;
    case 'B': sink_.cursor_down(p1(0)); break;
    case 'C': sink_.cursor_right(p1(0)); break;
    case 'D': sink_.cursor_left(p1(0)); break;
    case 'G': sink_.cursor_to_col(p1(0)); break;
    case 'H':
    case 'f': sink_.cursor_to(p1(0), p1(1)); break;
    case 'J': sink_.erase_in_display(p0(0)); break;
    case 'K': sink_.erase_in_line(p0(0)); break;
    case 'P': sink_.delete_chars(p1(0)); break;
    case 'm': sink_.set_sgr(params_); break;
    case 's': sink_.save_cursor(); break;
    case 'u': sink_.restore_cursor(); break;
    case 'r':
        // DECSTBM:CSI Ps ; Ps r。两个 param 都 default-1(p1 helper),
        // 缺省值或 0 → sink 的 set_scroll_region 自己 clamp 成「整个
        // 屏幕」。注意:p1 缺省返回 1,bot 没填时 sink 应该认作 rows_,
        // 我们用 -1 当哨兵让 sink 走默认值,而不是写死成 1。
        {
            const int top = params_.size() >= 1 ? params_[0] : -1;
            const int bot = params_.size() >= 2 ? params_[1] : -1;
            sink_.set_scroll_region(top, bot);
        }
        break;
    default:
        // Unhandled (n status report, h/l mode set / reset, OSC 52 etc.)
        // — silent.
        break;
    }
}

void VtParser::dispatch_osc_() {
    // OSC format: "<command-number>;<payload>"
    // We only care about command 52 (set clipboard).
    const auto semi = osc_buf_.find(';');
    if (semi == std::string::npos) return;

    const std::string cmd = osc_buf_.substr(0, semi);
    if (cmd != "52") return;

    // Payload: "<clipboard-target>;<base64-data>"
    // Target is a single char: 'c' = clipboard, 'p' = primary, etc.
    // We accept any target (tmux typically sends 'c').
    const std::string payload = osc_buf_.substr(semi + 1);
    const auto semi2 = payload.find(';');
    if (semi2 == std::string::npos) return;

    // Empty base64 data = clear clipboard (uncommon but valid).
    const std::string b64 = payload.substr(semi2 + 1);
    if (b64.empty()) {
        sink_.set_clipboard({});
        return;
    }

    // Base64 decode.
    static constexpr unsigned char kDecodeTable[256] = {
        64,64,64,64,64,64,64,64,64,64,64,64,64,64,64,64,
        64,64,64,64,64,64,64,64,64,64,64,64,64,64,64,64,
        64,64,64,64,64,64,64,64,64,64,64,62,64,64,64,63,
        52,53,54,55,56,57,58,59,60,61,64,64,64,64,64,64,
        64, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9,10,11,12,13,14,
        15,16,17,18,19,20,21,22,23,24,25,64,64,64,64,64,
        64,26,27,28,29,30,31,32,33,34,35,36,37,38,39,40,
        41,42,43,44,45,46,47,48,49,50,51,64,64,64,64,64,
        64,64,64,64,64,64,64,64,64,64,64,64,64,64,64,64,
        64,64,64,64,64,64,64,64,64,64,64,64,64,64,64,64,
        64,64,64,64,64,64,64,64,64,64,64,64,64,64,64,64,
        64,64,64,64,64,64,64,64,64,64,64,64,64,64,64,64,
        64,64,64,64,64,64,64,64,64,64,64,64,64,64,64,64,
        64,64,64,64,64,64,64,64,64,64,64,64,64,64,64,64,
        64,64,64,64,64,64,64,64,64,64,64,64,64,64,64,64,
        64,64,64,64,64,64,64,64,64,64,64,64,64,64,64,64,
    };
    std::string decoded;
    decoded.reserve(b64.size() * 3 / 4);
    int val = 0, bits = -8;
    for (unsigned char c : b64) {
        if (kDecodeTable[c] == 64) break;  // '=' padding or invalid
        val = (val << 6) + kDecodeTable[c];
        bits += 6;
        if (bits >= 0) {
            decoded.push_back(static_cast<char>((val >> bits) & 0xFF));
            bits -= 8;
        }
    }
    sink_.set_clipboard(std::move(decoded));
}

}  // namespace jtcli
