#pragma once

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "app/clipboard.hpp"
#include "app/confirm_dialog_state.hpp"
#include "app/context_menu_state.hpp"
#include "app/i18n.hpp"
#include "app/remote_monitor.hpp"
#include "app/session.hpp"
#include "app/ssh/session.hpp"
#include "app/toast_state.hpp"
#include "app/widgets/context_menu.hpp"
#include "jtui/jtui.hpp"

namespace jtcli {

// 侧栏进程表。四列:PID | 内存 | CPU | 命令。
//   header row    : 四列列头,点击切排序;激活列额外画 ▲/▼ 指示符
//   body rows     : top-N 进程(由 RemoteMonitor 的 ps 拉,最多 200)
//
// 交互:
//   - 列头左键 → 切排序列 / 翻 asc/desc(Memory/Cpu 默认 desc,
//     Pid/Command 默认 asc)
//   - body 左键 → 选中该行(按 pid 跟踪,排序变化后高亮还在原 pid 上)
//   - 滚轮 → body 垂直滚动,步长 3 行,scroll_offset_ 持仓
//   - body 右键 → 选中该行 + 弹 ContextMenuState 菜单(结束进程 /
//     强制结束 / 复制 PID / 复制命令行)
//   - kill 走 ConfirmDialogState dangerous 二次确认 → worker thread
//     发 `kill -SIG PID; echo @@RC=$?` → 解析返回码 → ToastState 反馈
//
// 排序状态持久化进 Session(Session::process_sort_column / _ascending),
// 主题/菜单触发的 rebuild 不会丢失。选中态 / 滚动 offset 是 widget 实例
// 字段,rebuild 会重置(每次 rebuild 等价于"重新打开侧栏"),后续如果
// 需要持久化再迁去 Session。
//
// 严格弱序兜底:任何主键值相等的两个进程,比较器统一 fallback 到
// pid asc — 既给视觉一个稳定顺序,也彻底锁死 [[feedback-sort-strict-weak]]
// 那次踩过的 Debug CRT abort。
class ProcessTable : public jtui::Widget {
public:
    explicit ProcessTable(std::shared_ptr<Session> session)
        : session_{std::move(session)} {}

    [[nodiscard]] std::string_view type_name() const noexcept override {
        return "ProcessTable";
    }

    bool tick(float /*delta*/) override {
        if (session_ == nullptr) return true;
        const auto g = session_->monitor().generation();
        if (g != last_gen_) {
            last_gen_ = g;
            mark_dirty(jtui::DirtyFlags::Paint);
        }
        return true;
    }

    // 右键路径 — connection_row.hpp / terminal_view.hpp 同套模板:
    // jtUI dispatcher 的 RBUTTON 在 Target 阶段送 MouseDown,这里截下来
    // 自己处理(on_click 走的是 left click),滚轮也在这条路径。
    bool on_event(jtui::Event& ev) override {
        jtui::EventBase& base = jtui::event_base(ev);
        if (base.phase != jtui::EventPhase::Target) {
            return jtui::Widget::on_event(ev);
        }
        if (auto* m = std::get_if<jtui::MouseEvent>(&ev)) {
            if (m->kind == jtui::EventKind::MouseDown
                && m->button == jtui::MouseButton::Right) {
                if (handle_right_down_(m->position)) {
                    base.handled = true;
                    return true;
                }
            }
            if (m->kind == jtui::EventKind::MouseWheel) {
                if (in_body_(m->position) && handle_wheel_(m->wheel_delta)) {
                    base.handled = true;
                    return true;
                }
            }
        }
        return jtui::Widget::on_event(ev);
    }

    // 左键:header 区切排序,body 区切选中。
    void on_click(jtui::PointF p) override {
        if (session_ == nullptr) return;
        const jtui::RectF f = frame();
        if (p.x < f.x || p.x > f.x + f.width) return;
        if (p.y < f.y || p.y > f.y + f.height) return;

        if (p.y <= f.y + kHeaderH_) {
            handle_header_click_(p);
        } else {
            handle_body_click_(p);
        }
    }

    void paint(jtui::PaintContext& ctx) const override {
        const auto& c = jtui::theme::colors();
        const jtui::RectF f = frame();

        const jtui::RectF header_rect{f.x, f.y, f.width, kHeaderH_};
        const jtui::RectF body_rect{
            f.x, f.y + kHeaderH_, f.width, f.height - kHeaderH_};

        // body 凹槽 — 先画体,header 盖上沿。
        ctx.fill_rounded_rect(body_rect, c.bg_base, 4.0F);

        // header 底色。
        ctx.fill_rect(header_rect, c.bg_raised);

        const auto cols = compute_cols_(f);

        // 激活列 soft 高亮 — 用 Warning tone 兑出半透明面。
        const auto highlight =
            jtui::theme::color_for(jtui::theme::Tone::Warning);
        const jtui::Color sort_face{
            highlight.r, highlight.g, highlight.b, 0.18F};

        // 未连接(session 为空):跳过激活列高亮 / 方向箭头;header 占位继续
        // 画,body 走下方 snap_procs.empty() 分支显示 "process.empty"。和
        // InfoRow / GaugeDial 一样的降级模式,启动后没连接主机时也不会因
        // 解引用 session_ 进入 Session 的 mutex 而触发 SEH。
        using Col = Session::ProcessSortColumn;
        const bool have_session = (session_ != nullptr);
        const Col active = have_session
            ? session_->process_sort_column() : Col::Memory;
        const bool asc = have_session
            ? session_->process_sort_ascending() : false;

        auto cell_for = [&](Col col) {
            switch (col) {
            case Col::Pid:     return cell_rect_(cols, 0, header_rect.y);
            case Col::Memory:  return cell_rect_(cols, 1, header_rect.y);
            case Col::Cpu:     return cell_rect_(cols, 2, header_rect.y);
            case Col::Command:
            default:           return cell_rect_(cols, 3, header_rect.y);
            }
        };
        if (have_session) ctx.fill_rect(cell_for(active), sort_face);

        // 列垂直分隔线 + header 底边。
        for (int i = 1; i < 4; ++i) {
            ctx.fill_rect(
                jtui::RectF{cols.x_at(i) - 0.5F, header_rect.y,
                             1.0F, kHeaderH_},
                c.border);
        }
        ctx.fill_rect(
            jtui::RectF{header_rect.x, header_rect.y + kHeaderH_ - 1.0F,
                         header_rect.width, 1.0F},
            c.border);

        // header 文案 + 排序方向符号 ▲/▼。
        const std::string arrow = asc ? " \xe2\x96\xb2" : " \xe2\x96\xbc";
        auto draw_label = [&](Col col, int idx, const char* key,
                              jtui::TextAlignment align) {
            std::string s = tr(key);
            if (have_session && active == col) s += arrow;
            const jtui::RectF cell = cell_rect_(cols, idx, header_rect.y);
            const float pad = kLabelPad_;
            ctx.draw_text(
                jtui::RectF{cell.x + pad, cell.y,
                             cell.width - 2.0F * pad, kHeaderH_},
                s, c.text_primary, align, 13.0F, /*bold=*/true);
        };
        draw_label(Col::Pid,     0, "process.col_pid",
                    jtui::TextAlignment::Trailing);
        draw_label(Col::Memory,  1, "process.col_memory",
                    jtui::TextAlignment::Leading);
        draw_label(Col::Cpu,     2, "process.col_cpu",
                    jtui::TextAlignment::Leading);
        draw_label(Col::Command, 3, "process.col_command",
                    jtui::TextAlignment::Leading);

        // body — 数据为空兜底文案。
        const std::vector<ProcessInfo> snap_procs =
            (session_ != nullptr)
                ? session_->monitor().snapshot().top_processes
                : std::vector<ProcessInfo>{};

        if (snap_procs.empty()) {
            if (body_rect.height > 24.0F) {
                ctx.draw_text(
                    jtui::RectF{body_rect.x,
                                 body_rect.y + body_rect.height * 0.5F - 10.0F,
                                 body_rect.width, 20.0F},
                    tr("process.empty"), c.text_muted,
                    jtui::TextAlignment::Center, 13.0F);
            }
            return;
        }

        std::vector<ProcessInfo> sorted = sort_processes_(snap_procs);

        const float content_top = body_rect.y + 4.0F;
        const float content_bottom = body_rect.y + body_rect.height - 4.0F;
        const std::size_t visible_rows = (content_bottom > content_top)
            ? static_cast<std::size_t>((content_bottom - content_top) / kRowH_)
            : 0U;

        const std::size_t total = sorted.size();
        clamp_scroll_(total, visible_rows);
        const std::size_t first = static_cast<std::size_t>(scroll_offset_);
        const std::size_t last = std::min(total, first + visible_rows);

        for (std::size_t i = first; i < last; ++i) {
            const ProcessInfo& p = sorted[i];
            const float ry = content_top
                + static_cast<float>(i - first) * kRowH_;

            // 行选中态 — 用 accent_soft 圆角 highlight,不动文字色,
            // 保持高对比可读。
            if (selected_pid_ != 0 && p.pid == selected_pid_) {
                ctx.fill_rounded_rect(
                    jtui::RectF{body_rect.x + 2.0F, ry,
                                 body_rect.width - 4.0F, kRowH_ - 1.0F},
                    c.accent_soft, 3.0F);
            }

            const jtui::RectF cell_pid = cell_rect_(cols, 0, ry);
            const jtui::RectF cell_mem = cell_rect_(cols, 1, ry);
            const jtui::RectF cell_cpu = cell_rect_(cols, 2, ry);
            const jtui::RectF cell_cmd = cell_rect_(cols, 3, ry);

            char pid_buf[16];
            std::snprintf(pid_buf, sizeof(pid_buf), "%u",
                          static_cast<unsigned>(p.pid));
            char cpu_buf[16];
            std::snprintf(cpu_buf, sizeof(cpu_buf), "%.1f%%", p.cpu_percent);

            ctx.draw_text(
                jtui::RectF{cell_pid.x + kLabelPad_, ry,
                             cell_pid.width - 2.0F * kLabelPad_, kRowH_},
                pid_buf, c.text_primary,
                jtui::TextAlignment::Trailing, 12.5F);
            ctx.draw_text(
                jtui::RectF{cell_mem.x + kLabelPad_, ry,
                             cell_mem.width - kLabelPad_, kRowH_},
                format_mem(p.mem_kib), c.text_primary,
                jtui::TextAlignment::Leading, 12.5F);
            ctx.draw_text(
                jtui::RectF{cell_cpu.x + kLabelPad_, ry,
                             cell_cpu.width - kLabelPad_, kRowH_},
                cpu_buf, c.text_primary,
                jtui::TextAlignment::Leading, 12.5F);
            ctx.draw_text(
                jtui::RectF{cell_cmd.x + kLabelPad_, ry,
                             cell_cmd.width - kLabelPad_, kRowH_},
                p.command, c.text_secondary,
                jtui::TextAlignment::Leading, 12.5F);
        }

        // 右侧 1px 滚动条提示 — 仅当数据超出 viewport 才画。track 走
        // border 色,thumb 走 text_muted,够看不刺眼。
        if (total > visible_rows && visible_rows > 0) {
            constexpr float kScrollbarW = 3.0F;
            constexpr float kScrollbarMargin = 2.0F;
            const float track_x = body_rect.x + body_rect.width
                - kScrollbarW - kScrollbarMargin;
            const float track_y = content_top;
            const float track_h = static_cast<float>(visible_rows) * kRowH_;
            ctx.fill_rounded_rect(
                jtui::RectF{track_x, track_y, kScrollbarW, track_h},
                c.border, kScrollbarW * 0.5F);

            const float frac_visible =
                static_cast<float>(visible_rows) / static_cast<float>(total);
            const float frac_offset =
                static_cast<float>(scroll_offset_) / static_cast<float>(total);
            const float thumb_h = std::max(20.0F, track_h * frac_visible);
            const float thumb_y = track_y + track_h * frac_offset;
            ctx.fill_rounded_rect(
                jtui::RectF{track_x, thumb_y, kScrollbarW, thumb_h},
                c.text_muted, kScrollbarW * 0.5F);
        }
    }

private:
    // 列布局 — 四列固定比例,paint / on_click / 右键命中统一从这里走。
    // PID 12% / Memory 22% / Cpu 16% / Command 50%。
    struct ColLayout {
        float x0;       // f.x
        float widths[4];

        [[nodiscard]] float x_at(int i) const noexcept {
            float x = x0;
            for (int k = 0; k < i; ++k) x += widths[k];
            return x;
        }
    };
    static ColLayout compute_cols_(const jtui::RectF& f) noexcept {
        constexpr float kPid = 0.12F;
        constexpr float kMem = 0.22F;
        constexpr float kCpu = 0.16F;
        // Command 用剩余,避免浮点累计误差导致最后一列右边漏 1px。
        ColLayout l{};
        l.x0 = f.x;
        l.widths[0] = f.width * kPid;
        l.widths[1] = f.width * kMem;
        l.widths[2] = f.width * kCpu;
        l.widths[3] = f.width - l.widths[0] - l.widths[1] - l.widths[2];
        return l;
    }

    [[nodiscard]] static jtui::RectF cell_rect_(const ColLayout& l,
                                                 int idx, float y) noexcept {
        return jtui::RectF{l.x_at(idx), y, l.widths[idx], kHeaderH_};
    }

    [[nodiscard]] bool in_body_(jtui::PointF p) const noexcept {
        const jtui::RectF f = frame();
        return p.x >= f.x && p.x <= f.x + f.width
            && p.y >= f.y + kHeaderH_ && p.y <= f.y + f.height;
    }

    // 按 active 列 + asc 方向排序;主键相等都 fallback pid asc,
    // 满足 strict weak ordering 同时给视觉一个稳定顺序。
    std::vector<ProcessInfo> sort_processes_(
        const std::vector<ProcessInfo>& src) const {
        using Col = Session::ProcessSortColumn;
        const Col active = session_->process_sort_column();
        const bool asc = session_->process_sort_ascending();

        std::vector<ProcessInfo> out = src;
        auto less_col = [active](const ProcessInfo& x, const ProcessInfo& y) {
            switch (active) {
            case Col::Pid:     return x.pid < y.pid;
            case Col::Memory:  return x.mem_percent < y.mem_percent;
            case Col::Cpu:     return x.cpu_percent < y.cpu_percent;
            case Col::Command:
            default:           return x.command < y.command;
            }
        };
        std::sort(out.begin(), out.end(),
            [&less_col, asc](const ProcessInfo& a, const ProcessInfo& b) {
                const bool a_lt_b = less_col(a, b);
                const bool b_lt_a = less_col(b, a);
                if (a_lt_b || b_lt_a) {
                    return asc ? a_lt_b : b_lt_a;
                }
                // 主键相等 — fallback pid asc 兜底,稳定外观 + 严格弱序。
                return a.pid < b.pid;
            });
        return out;
    }

    void clamp_scroll_(std::size_t total,
                        std::size_t visible_rows) const noexcept {
        const int max_off = (total > visible_rows)
            ? static_cast<int>(total - visible_rows) : 0;
        if (scroll_offset_ < 0) scroll_offset_ = 0;
        if (scroll_offset_ > max_off) scroll_offset_ = max_off;
    }

    void handle_header_click_(jtui::PointF p) {
        const jtui::RectF f = frame();
        const auto cols = compute_cols_(f);
        using Col = Session::ProcessSortColumn;
        Col clicked;
        if      (p.x < cols.x_at(1)) clicked = Col::Pid;
        else if (p.x < cols.x_at(2)) clicked = Col::Memory;
        else if (p.x < cols.x_at(3)) clicked = Col::Cpu;
        else                          clicked = Col::Command;

        const Col cur = session_->process_sort_column();
        if (clicked == cur) {
            session_->set_process_sort_ascending(
                !session_->process_sort_ascending());
        } else {
            session_->set_process_sort_column(clicked);
            // Memory/Cpu 默认 desc(看 top consumers);Pid/Command 默认 asc。
            const bool default_asc =
                (clicked == Col::Pid) || (clicked == Col::Command);
            session_->set_process_sort_ascending(default_asc);
        }
        mark_dirty(jtui::DirtyFlags::Paint);
    }

    void handle_body_click_(jtui::PointF p) {
        const auto hit = hit_test_body_(p);
        if (!hit.has_value()) {
            // 点在 body 空白 → 取消选中。
            if (selected_pid_ != 0) {
                selected_pid_ = 0;
                mark_dirty(jtui::DirtyFlags::Paint);
            }
            return;
        }
        if (selected_pid_ != *hit) {
            selected_pid_ = *hit;
            mark_dirty(jtui::DirtyFlags::Paint);
        }
    }

    // 右键命中处理 — 命中 body 内某行就选中 + 弹菜单,header / 空白
    // 区都不响应。返回 true 表示事件被消费。
    bool handle_right_down_(jtui::PointF p) {
        if (!in_body_(p)) return false;
        const auto hit = hit_test_body_(p);
        if (!hit.has_value()) return false;
        if (selected_pid_ != *hit) {
            selected_pid_ = *hit;
            mark_dirty(jtui::DirtyFlags::Paint);
        }
        open_proc_menu_(p, *hit);
        return true;
    }

    // body 内点 (x, y) 命中第几行 → 返回那行的 pid。未命中返回空。
    [[nodiscard]] std::optional<std::uint32_t> hit_test_body_(
        jtui::PointF p) const {
        if (session_ == nullptr) return std::nullopt;
        const jtui::RectF f = frame();
        if (p.y < f.y + kHeaderH_ || p.y > f.y + f.height) return std::nullopt;

        const float content_top = f.y + kHeaderH_ + 4.0F;
        if (p.y < content_top) return std::nullopt;

        const std::size_t row_idx_in_view = static_cast<std::size_t>(
            (p.y - content_top) / kRowH_);
        const std::size_t actual_idx =
            row_idx_in_view + static_cast<std::size_t>(scroll_offset_);

        std::vector<ProcessInfo> sorted = sort_processes_(
            session_->monitor().snapshot().top_processes);
        if (actual_idx >= sorted.size()) return std::nullopt;
        return sorted[actual_idx].pid;
    }

    bool handle_wheel_(float wheel_delta) {
        // delta > 0 = 滚轮上推 = 看上面的行 = scroll_offset_ 减
        // 步长 3 行,跟 file_browser 一致。
        constexpr int kStep = 3;
        const int delta = (wheel_delta > 0.0F) ? -kStep : kStep;
        const int prev = scroll_offset_;
        scroll_offset_ += delta;
        if (scroll_offset_ < 0) scroll_offset_ = 0;
        // 上限留给 paint 的 clamp_scroll_ — paint 知道 visible_rows,
        // 这里如果上限改大没事,clamp_scroll_ 下一帧拉回来。
        if (scroll_offset_ != prev) {
            mark_dirty(jtui::DirtyFlags::Paint);
            return true;
        }
        return false;
    }

    // 弹右键菜单。pid 用作展示标签 + kill 回调参数。
    // command 从当前 snapshot 临时拿,作为 confirm 文案 + 复制内容。
    void open_proc_menu_(jtui::PointF pos, std::uint32_t pid) {
        std::string command;
        if (session_ != nullptr) {
            for (const auto& pi :
                 session_->monitor().snapshot().top_processes) {
                if (pi.pid == pid) { command = pi.command; break; }
            }
        }

        std::shared_ptr<Session> sess = session_;
        char pid_str[16];
        std::snprintf(pid_str, sizeof(pid_str), "%u",
                      static_cast<unsigned>(pid));

        std::vector<MenuItem> items;
        items.push_back(MenuItem{
            tr("process.menu.kill") + " (" + pid_str + ")", {},
            [sess, pid, command]() {
                start_kill_(sess, pid, /*sigkill=*/false, command);
            },
            true, false});
        items.push_back(MenuItem{
            tr("process.menu.kill_force") + " (" + pid_str + ")", {},
            [sess, pid, command]() {
                start_kill_(sess, pid, /*sigkill=*/true, command);
            },
            true, false});
        items.push_back(MenuItem{{}, {}, {}, true, true});  // separator
        items.push_back(MenuItem{
            tr("process.menu.copy_pid"), {},
            [pid_str_copy = std::string(pid_str)]() {
                write_clipboard_text(pid_str_copy);
            },
            true, false});
        items.push_back(MenuItem{
            tr("process.menu.copy_cmd"), {},
            [command]() {
                if (!command.empty()) write_clipboard_text(command);
            },
            !command.empty(), false});

        ContextMenuState::open(pos, std::move(items));
    }

    // ---------------- kill 流程 ----------------
    //
    // Confirm dangerous 二次确认 → 派 worker thread 同步跑 run_command,
    // 不阻塞 UI。worker 内不能 capture this(rebuild 后失效),全部 by
    // value 捕获 session shared_ptr + 标量。run_command 走的是 libssh2
    // 单 session,但 ssh::Session 内部已有 resource_mu 序列化(参见
    // [[libssh2_single_session]]),所以 kill 命令跟主 poll 线程的命令
    // 自动排队,不会重入。
    static void start_kill_(std::shared_ptr<Session> sess,
                              std::uint32_t pid, bool sigkill,
                              std::string command) {
        if (!sess) return;
        const int sig = sigkill ? 9 : 15;
        char pid_str[16];
        std::snprintf(pid_str, sizeof(pid_str), "%u",
                      static_cast<unsigned>(pid));

        std::string title = tr(sigkill ? "process.confirm.kill_force.title"
                                        : "process.confirm.kill.title");
        // "确定要 结束 进程 1234 (nginx: worker) 吗?"
        std::string msg = tr("process.confirm.kill.prefix")
            + std::string(pid_str);
        if (!command.empty()) {
            msg += " (" + command + ")";
        }
        msg += tr("process.confirm.kill.suffix");

        std::string confirm_label = tr(sigkill
            ? "process.menu.kill_force" : "process.menu.kill");

        ConfirmDialogState::open(
            std::move(title), std::move(msg),
            std::move(confirm_label), tr("dialog.cancel"),
            /*dangerous=*/true,
            [sess, pid, sig]() {
                exec_kill_async_(sess, pid, sig);
            });
    }

    static void exec_kill_async_(std::shared_ptr<Session> sess,
                                  std::uint32_t pid, int sig) {
        std::thread([sess, pid, sig]() {
            char cmd[128];
            std::snprintf(cmd, sizeof(cmd),
                          "kill -%d %u 2>&1; echo @@RC=$?",
                          sig, static_cast<unsigned>(pid));
            const std::string out = sess->ssh().run_command(cmd);

            int rc = -1;
            std::string err_msg;
            const auto rc_pos = out.rfind("@@RC=");
            if (rc_pos != std::string::npos) {
                rc = std::atoi(out.c_str() + rc_pos + 5);
                // RC 之前是 stderr (合并了 2>&1),抓出来给 toast。
                err_msg = out.substr(0, rc_pos);
                // 去掉尾部换行。
                while (!err_msg.empty()
                       && (err_msg.back() == '\n' || err_msg.back() == '\r')) {
                    err_msg.pop_back();
                }
            } else if (!out.empty()) {
                err_msg = out;
            }

            char pid_str[16];
            std::snprintf(pid_str, sizeof(pid_str), "%u",
                          static_cast<unsigned>(pid));
            if (rc == 0) {
                std::string m = tr("process.toast.killed.prefix")
                    + std::string(pid_str)
                    + tr("process.toast.killed.suffix");
                ToastState::success(std::move(m));
            } else {
                std::string m = tr("process.toast.kill_failed.prefix")
                    + std::string(pid_str);
                if (!err_msg.empty()) m += ": " + err_msg;
                ToastState::error(std::move(m));
            }
        }).detach();
    }

    // RSS in kibibytes → "245M" / "1.2G" / "32K". 0 → "-"。
    static std::string format_mem(std::uint64_t kib) {
        if (kib == 0) return "-";
        char buf[16];
        if (kib >= 1024ULL * 1024ULL) {
            std::snprintf(buf, sizeof(buf), "%.1fG",
                          static_cast<double>(kib) / (1024.0 * 1024.0));
        } else if (kib >= 1024ULL) {
            std::snprintf(buf, sizeof(buf), "%lluM",
                          static_cast<unsigned long long>(kib / 1024ULL));
        } else {
            std::snprintf(buf, sizeof(buf), "%lluK",
                          static_cast<unsigned long long>(kib));
        }
        return buf;
    }

    static constexpr float kHeaderH_ = 26.0F;
    static constexpr float kRowH_    = 18.0F;
    static constexpr float kLabelPad_ = 8.0F;

    std::shared_ptr<Session> session_;
    mutable std::uint64_t last_gen_ {0};

    // 滚动 / 选中是 widget 实例局部态。rebuild 重置不持仓,后续如要
    // 跨主题切换保留滚动位置再迁去 Session。
    mutable int scroll_offset_ {0};
    mutable std::uint32_t selected_pid_ {0};
};

}  // namespace jtcli
