#include "app/terminal_find_state.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

#include "app/opened_sessions.hpp"
#include "app/session.hpp"
#include "app/terminal/terminal_state.hpp"

namespace jtcli {

namespace {

bool g_open {false};
std::string g_query {};
bool g_case_sensitive {false};
std::vector<TerminalFindState::Match> g_matches {};
int g_current_idx {-1};
std::atomic<std::uint64_t> g_generation {0};
jtui::Signal<> g_open_signal {};

void bump_gen() noexcept {
    g_generation.fetch_add(1, std::memory_order_release);
}

// ASCII-fold for case-insensitive search. Codepoints ≥ 0x80 pass through
// unchanged — full Unicode case folding is out of scope for v1; CJK /
// accented chars search case-sensitively which matches user expectation
// for terminal output.
char32_t fold(char32_t cp, bool case_sensitive) noexcept {
    if (case_sensitive) return cp;
    if (cp >= U'A' && cp <= U'Z') return cp - U'A' + U'a';
    return cp;
}

// Decode UTF-8 bytes into UTF-32 codepoints. Malformed bytes are dropped
// so the search doesn't throw on partial / corrupt input.
std::vector<char32_t> decode_utf8(const std::string& s) {
    std::vector<char32_t> out;
    out.reserve(s.size());
    std::size_t i = 0;
    while (i < s.size()) {
        const auto b = static_cast<std::uint8_t>(s[i]);
        char32_t cp = 0;
        std::size_t adv = 1;
        if (b < 0x80) {
            cp = b;
        } else if ((b & 0xE0) == 0xC0 && i + 1 < s.size()) {
            cp = (static_cast<char32_t>(b & 0x1F) << 6) |
                 (static_cast<char32_t>(s[i + 1]) & 0x3F);
            adv = 2;
        } else if ((b & 0xF0) == 0xE0 && i + 2 < s.size()) {
            cp = (static_cast<char32_t>(b & 0x0F) << 12) |
                 ((static_cast<char32_t>(s[i + 1]) & 0x3F) << 6) |
                 (static_cast<char32_t>(s[i + 2]) & 0x3F);
            adv = 3;
        } else if ((b & 0xF8) == 0xF0 && i + 3 < s.size()) {
            cp = (static_cast<char32_t>(b & 0x07) << 18) |
                 ((static_cast<char32_t>(s[i + 1]) & 0x3F) << 12) |
                 ((static_cast<char32_t>(s[i + 2]) & 0x3F) << 6) |
                 (static_cast<char32_t>(s[i + 3]) & 0x3F);
            adv = 4;
        } else {
            // Malformed lead byte — skip one byte to make progress.
            ++i;
            continue;
        }
        out.push_back(cp);
        i += adv;
    }
    return out;
}

// Extract one logical row's codepoints + their cell columns. Wide-trail
// cells (ch == 0) are skipped; their lead carries the codepoint and we
// remember the lead's column. Empty cells (ch == ' ') ARE included so
// queries like "foo bar" match across spaces.
struct RowDecode {
    std::vector<char32_t> cps;       // size N
    std::vector<int>      lead_col;  // size N — col of each cp's lead cell
    std::vector<bool>     wide;      // size N — is this cp wide (2 cells)
};

RowDecode decode_row(const TermCell* row_cells, int cols) {
    RowDecode r;
    r.cps.reserve(static_cast<std::size_t>(cols));
    r.lead_col.reserve(static_cast<std::size_t>(cols));
    r.wide.reserve(static_cast<std::size_t>(cols));
    for (int c = 0; c < cols; ++c) {
        const TermCell& cell = row_cells[c];
        if (cell.ch == 0) continue;  // wide-trail
        const bool is_wide = is_wide_codepoint(cell.ch);
        r.cps.push_back(cell.ch);
        r.lead_col.push_back(c);
        r.wide.push_back(is_wide);
    }
    return r;
}

// Compute and store matches. Empty query leaves matches empty + idx -1.
void recompute_locked() {
    g_matches.clear();
    g_current_idx = -1;

    if (g_query.empty()) {
        bump_gen();
        return;
    }

    auto active = OpenedSessions::active_session();
    if (!active) {
        bump_gen();
        return;
    }

    const TerminalState& term = active->terminal();
    const int sb_lines = term.scrollback_lines();
    // Snapshot the entire history+live by walking offsets. Each snapshot
    // is rows×cols cells; we want every distinct logical row exactly once.
    // Strategy: snapshot at offset 0 to learn rows, then walk logical rows
    // from 0..(sb_lines + rows - 1) reading each via the right offset.
    //
    // Simpler and avoids cell duplication: use snapshot_at(sb_lines) which
    // gives us the OLDEST visible window if it fits in `rows`. But sb_lines
    // can exceed rows. So we just iterate offsets in `rows`-sized chunks
    // and dedupe by tracking which logical rows we've already seen.
    //
    // For cleanliness & correctness, we simply snapshot at offset 0 then
    // at sb_lines (= top of buffer). For each, we know which logical rows
    // its `rows` slots correspond to. But to cover EVERY logical row we
    // need to step through offsets [0, sb_lines] in steps of `rows`.
    const TerminalState::Frame head = term.snapshot_at(0);
    if (head.cols <= 0 || head.rows <= 0 || head.cells.empty()) {
        bump_gen();
        return;
    }

    const int rows = head.rows;
    const int total_logical = sb_lines + rows;

    // Decode the query once.
    std::vector<char32_t> q_cps = decode_utf8(g_query);
    if (q_cps.empty()) {
        bump_gen();
        return;
    }
    for (auto& cp : q_cps) cp = fold(cp, g_case_sensitive);
    const std::size_t q_len = q_cps.size();

    // Walk logical rows top→bottom. For each row, locate the right offset
    // such that snapshot_at(off).cells row 0 corresponds to this logical
    // row. From the snapshot_at math:
    //   src_row(dst, back) = sb_lines + dst - back
    // We want src_row = lr at dst = 0 → back = sb_lines - lr. Clamp to
    // [0, sb_lines]. For lr near the bottom (live area), dst > 0 may give
    // a smaller back; we just pick the row 0 case which is valid as long
    // as back ≥ 0 — which means lr ≤ sb_lines. For lr > sb_lines we use
    // dst > 0 within the back=0 snapshot.
    //
    // To minimise snapshot cost, batch: take one snapshot per `rows` logical
    // rows. Each call locks the terminal mutex briefly.

    const auto search_row = [&](int logical_row, const TermCell* row_cells, int cols) {
        RowDecode rd = decode_row(row_cells, cols);
        if (rd.cps.size() < q_len) return;
        for (auto& cp : rd.cps) cp = fold(cp, g_case_sensitive);
        for (std::size_t i = 0; i + q_len <= rd.cps.size(); ++i) {
            bool ok = true;
            for (std::size_t j = 0; j < q_len; ++j) {
                if (rd.cps[i + j] != q_cps[j]) { ok = false; break; }
            }
            if (!ok) continue;
            const int start_col = rd.lead_col[i];
            const std::size_t last_idx = i + q_len - 1;
            const int last_lead = rd.lead_col[last_idx];
            const int end_col =
                last_lead + (rd.wide[last_idx] ? 1 : 0);
            g_matches.push_back(
                TerminalFindState::Match{logical_row, start_col, end_col});
        }
    };

    // Iterate logical rows. We snapshot in batches of `rows` rows.
    int lr = 0;
    while (lr < total_logical) {
        // back such that snapshot row 0 = logical row lr.
        // src(0, back) = sb_lines - back = lr → back = sb_lines - lr,
        // clamped. For lr > sb_lines, use back=0 and start at dst = lr - sb_lines.
        int back, dst_start;
        if (lr <= sb_lines) {
            back = sb_lines - lr;
            dst_start = 0;
        } else {
            back = 0;
            dst_start = lr - sb_lines;
        }
        const TerminalState::Frame snap = term.snapshot_at(back);
        const int cols = snap.cols;
        if (cols <= 0 || snap.rows <= 0) break;
        for (int dst = dst_start; dst < snap.rows && lr < total_logical;
             ++dst, ++lr) {
            const TermCell* row_cells =
                snap.cells.data() + static_cast<std::ptrdiff_t>(dst) * cols;
            search_row(lr, row_cells, cols);
        }
    }

    if (!g_matches.empty()) g_current_idx = 0;
    bump_gen();
}

// Scroll the active session's TerminalView so the match at idx is centred
// in the viewport. Writes scroll_target_logical_row on the session; the
// terminal view consumes it next tick.
void scroll_to_current() {
    if (g_current_idx < 0 ||
        g_current_idx >= static_cast<int>(g_matches.size())) {
        return;
    }
    auto active = OpenedSessions::active_session();
    if (!active) return;
    active->set_scroll_target_logical_row(g_matches[g_current_idx].logical_row);
}

}  // namespace

bool TerminalFindState::is_open() noexcept {
    return g_open;
}

const std::string& TerminalFindState::query() noexcept {
    return g_query;
}

bool TerminalFindState::case_sensitive() noexcept {
    return g_case_sensitive;
}

const std::vector<TerminalFindState::Match>&
TerminalFindState::matches() noexcept {
    return g_matches;
}

int TerminalFindState::current_idx() noexcept {
    return g_current_idx;
}

std::uint64_t TerminalFindState::generation() noexcept {
    return g_generation.load(std::memory_order_acquire);
}

void TerminalFindState::open() {
    if (g_open) return;
    g_open = true;
    g_query.clear();
    g_matches.clear();
    g_current_idx = -1;
    bump_gen();
    g_open_signal.emit();
}

void TerminalFindState::close() {
    if (!g_open) return;
    g_open = false;
    g_query.clear();
    g_matches.clear();
    g_current_idx = -1;
    bump_gen();
    g_open_signal.emit();
}

void TerminalFindState::set_query(std::string q) {
    if (q == g_query) return;
    g_query = std::move(q);
    recompute_locked();
    scroll_to_current();
}

void TerminalFindState::set_case_sensitive(bool cs) {
    if (cs == g_case_sensitive) return;
    g_case_sensitive = cs;
    recompute_locked();
    scroll_to_current();
}

void TerminalFindState::next() {
    if (g_matches.empty()) return;
    g_current_idx = (g_current_idx + 1) %
                    static_cast<int>(g_matches.size());
    bump_gen();
    scroll_to_current();
}

void TerminalFindState::prev() {
    if (g_matches.empty()) return;
    const int n = static_cast<int>(g_matches.size());
    g_current_idx = (g_current_idx - 1 + n) % n;
    bump_gen();
    scroll_to_current();
}

void TerminalFindState::recompute() {
    recompute_locked();
    scroll_to_current();
}

jtui::Signal<>& TerminalFindState::on_open_changed() noexcept {
    return g_open_signal;
}

}  // namespace jtcli
