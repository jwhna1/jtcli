#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <memory>
#include <string>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#if defined(_WIN32)
// utf8_to_path_ / path_to_utf8_ 需要 MultiByteToWideChar / WideCharToMultiByte。
// 必须 NOMINMAX 屏蔽 windows.h 里的 min/max 宏 — 否则同 TU 后续 widget 头
// (gauge_dial / process_table / sparkline_chart / terminal_view 等)里的
// std::max / std::min / std::clamp 会被宏污染成 C2589 一片。WIN32_LEAN_AND_MEAN
// 顺便压一下编译开销,跟 clipboard.cpp / crash_handler.cpp 同一规约。
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include "app/clipboard.hpp"
#include "app/confirm_dialog_state.hpp"
#include "app/context_menu_state.hpp"
#include "app/default_open_mode.hpp"
#include "app/editor_state.hpp"
#include "app/i18n.hpp"
#include "app/log.hpp"
#include "app/native/cursor.hpp"
#include "app/native/file_icons.hpp"
#include "app/native/file_picker.hpp"
#include "app/native/file_watcher.hpp"
#include "app/ole/remote_drag_session.hpp"
#include "app/permission_dialog_state.hpp"
#include "app/prompt_dialog_state.hpp"
#include "app/session.hpp"
#include "app/ssh/sftp_entry.hpp"
#include "app/ssh/session.hpp"
#include "app/toast_state.hpp"
#include "app/transfer_state.hpp"
#include "app/widgets/context_menu.hpp"
#include "app/widgets/splitter.hpp"
#include "app/workspace_layout.hpp"
#include "jtui/jtui.hpp"

namespace jtcli {

// SFTP file browser. Two-column layout:
//   * Left  — directory tree, lazy-loaded; click "▶/▼" toggles expand,
//             click name selects that path into the right pane.
//   * Right — file list of the currently selected directory; columns
//             文件名 / 大小 / 类型 / 修改时间 / 权限. Scrollable with mouse
//             wheel; thin scrollbar on the far right when needed.
//
// First-load resolves the user's home via libssh2_sftp_realpath(".").
// Clicking ".." in the right list goes up; the tree state is independent
// (not auto-expanded along the navigation path — Phase 2 polish).
//
// Caveats:
//   - sftp_list / sftp_realpath block the UI thread. Big directories will
//     hitch. Async is a follow-up.
//   - Read-only browse — no download / upload / rename / delete yet.
class FileBrowser : public jtui::Widget {
public:
    explicit FileBrowser(std::shared_ptr<Session> session)
        : session_{std::move(session)} {
        {
            std::string init_saved =
                (session_ != nullptr) ? session_->file_browser_path() : std::string{};
            LOG_INFO(std::string{"FB: ctor session="}
                     + (session_ ? "yes" : "null")
                     + " saved_path=[" + init_saved + "]");
        }
        // Path-bar TextInput as a child widget. Frame is provisional —
        // set_frame() repositions the input once our parent assigns our
        // final size. We seed it from Session so a theme/locale rebuild
        // doesn't snap the user back to a blank box.
        auto path_input = std::make_unique<jtui::TextInput>("/");
        path_input_ = path_input.get();
        if (session_ != nullptr) {
            const std::string saved = session_->file_browser_path();
            if (!saved.empty()) path_input_->set_text(saved);
            // 跨 rebuild 还原选区高亮 — 右键菜单触发的 rebuild 之后,
            // 新 FileBrowser 必须看到上次右击行的高亮还在,菜单旁边
            // 才有视觉锚点。滚动位置同样还原,避免菜单一弹列表跳回顶。
            selected_list_idx_ = session_->file_browser_selected_idx();
            rclick_tree_path_ = session_->file_browser_rclick_tree_path();
            scroll_offset_ = session_->file_browser_scroll_offset();
            tree_scroll_offset_ = session_->file_browser_tree_scroll_offset();
        }
        append_child(std::move(path_input));

        // 搜索框 — 工具栏右侧、按钮组左侧。空文本时不做任何过滤;非空
        // 文本会被 visible_indices_() 用作子串过滤。scope_btn 切到 Global
        // 后 Enter 触发远端 find。Esc 清文本 + 退焦在 on_event 里拦。
        auto search_input = std::make_unique<jtui::TextInput>(
            tr("files.search.placeholder"));
        search_input_ = search_input.get();
        append_child(std::move(search_input));

        // Tree ⟷ list 之间的垂直 splitter(Vertical = 竖线,水平拖动)。
        // **live 模式**(复用列宽拖动思路):on_drag(dx) 立即写 tree_width
        // 到 WorkspaceLayout + mark_dirty(Paint) 让 FileBrowser 重画。
        // tree/list 都在 FileBrowser 自己 paint 里,位置全部基于 tree_width_()
        // 动态算 — 不需要 rebuild widget tree,press capture 不丢,拖拽
        // 100% 实时跟手(跟列宽体验一致)。
        // splitter 自己 frame 由 tick 的 layout_splitter_ 根据 tree_width_()
        // 重排,跨一帧延迟可忽略。
        auto splitter = std::make_unique<Splitter>(
            Splitter::Orientation::Vertical);
        splitter_ = splitter.get();
        splitter->set_live_mode(true);
        splitter->set_on_drag([this](float dx) {
            const float w = tree_width_() + dx;
            WorkspaceLayout::set_tree_list_width(w);
            // 同步更新自己 frame 让本帧跟手(不靠下一帧 tick)。
            layout_splitter_();
            mark_dirty(jtui::DirtyFlags::Paint);
        });
        splitter->set_on_double_click([this]() {
            WorkspaceLayout::reset_tree_list_width();
            layout_splitter_();
            mark_dirty(jtui::DirtyFlags::Paint);
        });
        append_child(std::move(splitter));

        // If SSH is already Connected at construction time (i.e. we're a
        // post-rebuild fresh widget on a live session — the right-click
        // menu / theme toggle path), populate eagerly here so the very
        // first paint sees content. tick() runs AFTER paint on the
        // animation timer cycle, so without this we'd flash "Loading…"
        // for one frame before tick filled the grid. Cache hits keep this
        // O(1) per directory; cache misses fall through to sftp_list.
        if (session_ != nullptr
            && session_->ssh().state() == SshState::Connected) {
            load_now_();
        }
    }

    [[nodiscard]] std::string_view type_name() const noexcept override {
        return "FileBrowser";
    }

    // 接受键盘焦点 — 给 type-to-jump 用。jtUI dispatcher 在 hit-test 命中
    // 本 widget 且 accepts_focus 返 true 时会自动把焦点设到本 widget;
    // 用户点击 list / tree body(都是自绘区,不是 child widget)即拿到焦点,
    // 之后按字母键就能跳。子 widget(path_input_ TextInput)被点中会优先
    // 拿焦点 — 此时 path_input_->focused() 为 true,我们 type-to-jump 主动
    // 让位。
    [[nodiscard]] bool accepts_focus() const noexcept override {
        return session_ != nullptr;
    }

    bool tick(float /*delta*/) override {
        // Always reposition the path TextInput against the current frame —
        // Element::set_frame is non-virtual so we can't hook a layout pass
        // into it. Cheap because TextInput::set_frame is a no-op when the
        // rect already matches.
        layout_path_input_();
        // splitter 同理:tree_width_() 是 WorkspaceLayout 全局值,拖拽时
        // 频繁变,每帧重设保证 hit area 跟 visual 一致。set_frame 没变
        // 时 jtUI 内是 no-op,代价可忽略。
        layout_splitter_();

        if (session_ == nullptr) return true;
        const SshState st = session_->ssh().state();

        // 异步 sftp_list 完成检测:Session 的 dir-gen 是 worker 写完
        // cache 时 bump 的代际计数。FileBrowser 每帧轮询;变化即重新
        // 拉取(命中 cache 的 path 立刻填,仍 pending 的 path 留空)。
        // 用代际而非 Signal 是因为 worker 在非 UI 线程,jtui::Signal
        // 不是线程安全的(参考 §transfer_state worker emit 的撤销)。
        if (loaded_ && st == SshState::Connected) {
            const auto cur_gen = session_->file_browser_dir_gen();
            if (cur_gen != last_dir_gen_) {
                LOG_INFO(std::string{"FB: tick gen-bump last="}
                         + std::to_string(last_dir_gen_)
                         + " cur=" + std::to_string(cur_gen)
                         + " current_path=[" + current_path_ + "]"
                         + " tree_root=[" + tree_root_ + "]"
                         + " tree_expanded.size=" + std::to_string(tree_expanded_.size()));
                last_dir_gen_ = cur_gen;
                // 重新填 tree_children_ 和 entries_:
                //   - tree_children_ 整张丢掉再为 root + expanded 路径
                //     ensure(走 cache 命中即填,仍 pending 留空,下次
                //     gen 变再填)。walk_tree_ 是 const 不能边走边 ensure,
                //     所以这里 eager 处理。
                //   - 右栏只关心 current_path_,直接 refetch_right_。
                tree_children_.clear();
                if (!tree_root_.empty()) ensure_tree_dir_loaded_(tree_root_);
                for (const auto& p : tree_expanded_) {
                    if (p != tree_root_) ensure_tree_dir_loaded_(p);
                }
                refetch_right_();
                mark_dirty(jtui::DirtyFlags::Paint);
            }

            // 全局搜索代际轮询 — worker 写完 Session 后 bump gen,这里
            // 检测变化触发结果面板刷新。
            const auto gs_gen = session_->file_browser_global_search_gen();
            if (gs_gen != last_global_search_gen_) {
                last_global_search_gen_ = gs_gen;
                mark_dirty(jtui::DirtyFlags::Paint);
            }

            // 全局搜索结果点击后:等 entries_ 加载完 select + 滚到可见。
            try_apply_pending_select_leaf_();

            // Search input 文本变化 → 滚回顶,避免 filter 缩小后留白。
            if (search_input_ != nullptr) {
                std::string cur = search_input_->text();
                if (cur != last_search_text_) {
                    last_search_text_ = cur;
                    scroll_offset_ = 0;
                    if (session_ != nullptr) {
                        session_->set_file_browser_scroll_offset(0);
                    }
                    clamp_scroll_();
                    mark_dirty(jtui::DirtyFlags::Paint);
                }
            }
        }

        if (!loaded_ && st == SshState::Connected) {
            // First-load path. Constructor already calls this when SSH is
            // Connected at mount-time; this branch handles the
            // mount-then-connect case (initial app launch where SSH is
            // still handshaking when build_main_window first runs).
            LOG_INFO("FB: tick !loaded && Connected -> load_now_()");
            load_now_();
        } else if (st != SshState::Connected && loaded_) {
            // Disconnected mid-flight — drop everything and invalidate
            // the cached listings so a reconnect to a different host
            // doesn't recycle stale paths. Session-stored path stays
            // (quick reconnect should land back on the same directory).
            LOG_WARN(std::string{"FB: tick DISCONNECT branch state="}
                     + std::to_string(static_cast<int>(st))
                     + " was_current_path=[" + current_path_ + "]"
                     + " was_tree_root=[" + tree_root_ + "]"
                     + " was_tree_expanded.size=" + std::to_string(tree_expanded_.size())
                     + " — clearing current_path_ + loaded_=false");
            entries_.clear();
            tree_children_.clear();
            tree_expanded_.clear();
            current_path_.clear();
            tree_root_.clear();
            scroll_offset_ = 0;
            tree_scroll_offset_ = 0;
            loaded_ = false;
            if (session_ != nullptr) session_->file_browser_clear_all_dir_cache();
            if (path_input_ != nullptr) path_input_->set_text("");
            mark_dirty(jtui::DirtyFlags::Paint);
        }
        return true;
    }

    // 异步首次加载(2026-05-18 改造,见 TODO §3 + memory):
    //   1. saved_path 空 → spawn worker 跑 sftp_realpath + 顺手预热 root +
    //      home 的 dir cache。post 回 UI 一次性写 path + cache + release
    //      flag,bump dir_gen 让 tick 重进本函数。
    //   2. saved_path 已设 → 检查 tree_root + current_path 的 dir cache,
    //      任一 miss 走 list_cached_or_kick_ 异步 kick worker,本函数 return,
    //      paint 走 if(!loaded_) "files.loading" 占位(已实现)。
    //   3. 关键目录全 cache hit → 走快路径设 loaded_=true,首屏一帧定。
    //
    // 不再同步阻塞 — 远端慢链路 1+ 秒卡顿消失。CAS guard 防 multi-tab /
    // theme-rebuild 多个 FileBrowser 实例重复 spawn worker。
    void load_now_() {
        if (loaded_ || session_ == nullptr) return;
        if (session_->ssh().state() != SshState::Connected) return;

        std::string saved = session_->file_browser_path();

        if (saved.empty()) {
            // 真·首连接:home 还没解析。CAS acquire,失败说明已有 worker
            // 在飞(或之前 widget 实例触发的),直接 return 等 gen bump。
            if (!session_->file_browser_try_acquire_first_load()) return;

            LOG_INFO("FB: load_now_ spawning first-load worker");
            std::shared_ptr<Session> sess = session_;
            std::thread([sess]() {
                std::string home = sess->ssh().sftp_realpath(".");
                if (home.empty()) home = "/";

                // 顺手预热 / 跟 home dir。状态 check 避免 SSH 中途断开
                // 时拿到空 listing 当真数据写进 cache。
                std::vector<SftpEntry> root_entries;
                if (sess->ssh().state() == SshState::Connected) {
                    root_entries = sess->ssh().sftp_list("/");
                }
                const bool same = (home == "/");
                std::vector<SftpEntry> home_entries;
                if (!same && sess->ssh().state() == SshState::Connected) {
                    home_entries = sess->ssh().sftp_list(home);
                }
                const bool ok = (sess->ssh().state() == SshState::Connected);

                if (auto* app = jtui::Application::instance()) {
                    app->post([sess, home, ok,
                               re = std::move(root_entries),
                               he = std::move(home_entries),
                               same]() mutable {
                        if (ok) {
                            sess->file_browser_finish_first_load(home);
                            sess->file_browser_finish_dir_fetch(
                                "/", std::move(re));
                            if (!same) {
                                sess->file_browser_finish_dir_fetch(
                                    home, std::move(he));
                            }
                        }
                        sess->file_browser_release_first_load();
                    });
                } else {
                    sess->file_browser_release_first_load();
                }
            }).detach();
            return;  // paint 走 "files.loading" 占位
        }

        // saved 已设 — home 解析过了。检查关键目录 cache:任一 miss 走
        // list_cached_or_kick_ 启 worker,本帧仍 loading。
        current_path_ = saved;
        tree_root_ = "/";

        auto root_opt = list_cached_or_kick_(tree_root_);
        if (!root_opt.has_value()) return;
        if (current_path_ != tree_root_) {
            auto cur_opt = list_cached_or_kick_(current_path_);
            if (!cur_opt.has_value()) return;
        }

        LOG_INFO(std::string{"FB: load_now_ resolved=["} + saved + "]");

        // 关键目录已 cache hit — 装填本地 state,标 loaded_=true。
        // tree_expanded_ 内其余目录如果 miss 由 ensure_tree_dir_loaded_
        // 各自 kick worker 异步填,不阻塞首屏。
        tree_expanded_ = session_->file_browser_expanded();
        if (tree_expanded_.empty()) {
            tree_expanded_.insert(tree_root_);
        }

        ensure_tree_dir_loaded_(tree_root_);
        for (const auto& p : tree_expanded_) {
            if (p != tree_root_) ensure_tree_dir_loaded_(p);
        }

        if (path_input_ != nullptr) path_input_->set_text(current_path_);
        refetch_right_();
        sync_tree_to_path_(current_path_);
        last_dir_gen_ = session_->file_browser_dir_gen();
        loaded_ = true;
        mark_dirty(jtui::DirtyFlags::Paint);
    }

    // 远端文件用本地默认 / 选择 编辑器打开。
    // 流程:
    //   1. temp_dir/jtcli/<leaf> 当本地缓存路径
    //   2. 起 worker thread 同步 sftp_download 文件 (走 transfer 副 transport)
    //   3. 完成后 UI 线程 ShellExecute open
    //   4. FileWatcher 注册 (session, remote_path, local_path), 后台 1s 轮询
    //      本地 mtime/size,改动即静默 sftp_upload 回传
    //      AutoUploadManager::current() 是开关 — 用户在设置里关掉就只下载不监听
    // 失败 (网络 / 权限) 通过 ConfirmDialog 单按钮通知。
    static void open_remote_file_in_local_editor_(
            std::shared_ptr<Session> session,
            const std::string& remote_path) {
        if (!session) return;
        std::string base = temp_dir_for_jtcli();
        if (base.empty()) {
            ConfirmDialogState::open(
                tr("editor.open.title"), tr("editor.open.failed_temp"),
                tr("dialog.confirm"), tr("dialog.cancel"), false, []() {});
            return;
        }
        const std::string leaf = leaf_name_(remote_path);
        std::string local = base;
        if (local.empty() || local.back() != '\\') local += '\\';
        local += leaf;

        // worker 下载 → 完成后 post 回 UI 调 ShellExecute open。
        std::thread([session, remote_path, local]() {
            const bool ok = session->ssh().sftp_download(
                remote_path, local, nullptr);
            if (!ok) {
                if (auto* app = jtui::Application::instance()) {
                    app->post([]() {
                        ConfirmDialogState::open(
                            tr("editor.open.title"),
                            tr("editor.open.failed_download"),
                            tr("dialog.confirm"), tr("dialog.cancel"),
                            false, []() {});
                    });
                }
                return;
            }
            // ShellExecute 必须在 UI 线程跑 — 它内部可能弹模态对话框
            // (关联程序选择等),跟 ContextMenu 同款 §3.15 footgun
            // (worker 上 inline 调模态会嵌套泵消息)。post 推到 UI 安全。
            //
            // FileWatcher 注册放在 post 里,跟 ShellExecute 同帧 — local 文件
            // 此刻已落盘,baseline stat 能直接拿到 mtime/size,不会出 "baseline=0
            // 漏第一次保存" 的窗口。AutoUploadManager off 时也照样注册,用户中
            // 途切到 on 仍能监听到改动。
            if (auto* app = jtui::Application::instance()) {
                app->post([session, remote_path, local]() {
                    FileWatcher::register_file(session, remote_path, local);
                    shell_open_file(local);
                });
            }
        }).detach();
    }

    // Path / scope / search 三件套统一几何计算。基准 = refresh_btn 左边界
    // (按钮组的最左那个),search_input 右沿绝不能超过它,否则在窄窗口
    // 下 search 会被按钮覆盖(原 bug)。
    struct ToolbarLayout {
        jtui::RectF path_rect;
        jtui::RectF scope_rect;
        jtui::RectF search_rect;
    };
    [[nodiscard]] ToolbarLayout compute_toolbar_layout_() const {
        const jtui::RectF f = frame();
        const float input_h = kHeaderH - 8.0F;
        const float y = f.y + 4.0F;
        const float left_x = f.x + 12.0F;
        const auto refresh_r = refresh_btn_rect_();
        const float right_limit = refresh_r.x - kSearchBoxGap;
        const float usable = std::max(0.0F, right_limit - left_x);
        const float reserved = kScopeBtnW + 2.0F * kSearchBoxGap;
        const float for_inputs = std::max(0.0F, usable - reserved);
        float path_w = std::max(100.0F, for_inputs * 0.60F);
        float search_w = std::max(70.0F, for_inputs - path_w);
        if (path_w + search_w > for_inputs) {
            search_w = std::max(40.0F, for_inputs - path_w);
        }
        if (path_w + search_w > for_inputs) {
            path_w = std::max(60.0F, for_inputs - search_w);
        }
        const float scope_x = left_x + path_w + kSearchBoxGap;
        const float search_x = scope_x + kScopeBtnW + kSearchBoxGap;
        return ToolbarLayout{
            jtui::RectF{left_x, y, path_w, input_h},
            jtui::RectF{scope_x, y, kScopeBtnW, input_h},
            jtui::RectF{search_x, y, search_w, input_h},
        };
    }

    void layout_path_input_() {
        const ToolbarLayout tl = compute_toolbar_layout_();
        if (path_input_   != nullptr) path_input_->set_frame(tl.path_rect);
        if (search_input_ != nullptr) search_input_->set_frame(tl.search_rect);
    }

    // tree/list splitter 位置:tree_width_() 之后,占 kSplitterW 宽,
    // 高从 toolbar 底部到 frame 底部(避开 path 输入框区)。
    void layout_splitter_() {
        if (splitter_ == nullptr) return;
        const jtui::RectF f = frame();
        const float spl_h = std::max(0.0F, f.height - kHeaderH);
        splitter_->set_frame(jtui::RectF{
            f.x + tree_width_(), f.y + kHeaderH, kSplitterW, spl_h});
    }

public:
    // 立即重排 children frame(path_input / search_input / 内部 splitter)
    // —— **WM_MOUSEMOVE 路径里 jtUI 不调 tick_widget_tree**,frame 变化时
    // 等下次动画 timer (~16ms) 才更新。外部 splitter 拖动 set_frame on
    // FileBrowser 后必须显式调本方法,否则 path/search 输入框在拖动期不
    // 跟手,松手才"咔嚓"跳到新位置。
    void relayout_children_now() {
        layout_path_input_();
        layout_splitter_();
    }

private:

    // Scope 切换按钮 hit rect — paint + on_click 共享同一份位置。
    [[nodiscard]] jtui::RectF scope_btn_rect_() const noexcept {
        return compute_toolbar_layout_().scope_rect;
    }

    // Toolbar 三个按钮:刷新 / 上一级 / 上传。从右往左排,按钮 32×32,间隔
    // 6px,首个按钮距 frame 右边 12px padding。
    [[nodiscard]] jtui::RectF upload_btn_rect_() const noexcept {
        const jtui::RectF f = frame();
        return jtui::RectF{
            f.x + f.width - 12.0F - kBtnSize,
            f.y + (kHeaderH - kBtnSize) * 0.5F,
            kBtnSize, kBtnSize};
    }
    [[nodiscard]] jtui::RectF up_btn_rect_() const noexcept {
        const jtui::RectF up = upload_btn_rect_();
        return jtui::RectF{up.x - kBtnGap - kBtnSize, up.y, kBtnSize, kBtnSize};
    }
    [[nodiscard]] jtui::RectF refresh_btn_rect_() const noexcept {
        const jtui::RectF up = up_btn_rect_();
        return jtui::RectF{up.x - kBtnGap - kBtnSize, up.y, kBtnSize, kBtnSize};
    }

    void paint_toolbar_(jtui::PaintContext& ctx, const auto& c) const {
        const bool active = (session_ != nullptr && loaded_);
        const jtui::Color icon_color = active ? c.text_primary : c.text_muted;

        // Refresh — 圆形回旋箭头 (用 svg 风格自绘:三段弧的 fallback 用
        // 一段弧 + 一个三角箭头逼近)。简化版:画 ◯ + 缺口 + 小箭头三角。
        const auto refresh_r = refresh_btn_rect_();
        ctx.stroke_rounded_rect(refresh_r, c.border, 6.0F, 1.0F);
        // 简易 refresh icon:两段近圆弧 + 箭头。jtUI 没原生 arc,我们用
        // 一组 polyline 模拟:中心圆点 + 缺口圆周 + 三角形箭头。先画圆环
        // (用一组短矩形拼凑成圆形 outline 是过度设计,直接 fill_ellipse +
        // bg punch-out 法画环):
        const float cx = refresh_r.x + refresh_r.width * 0.5F;
        const float cy = refresh_r.y + refresh_r.height * 0.5F;
        const float r_outer = 8.5F;
        const float r_inner = 6.5F;
        ctx.fill_ellipse(
            jtui::RectF{cx - r_outer, cy - r_outer, r_outer * 2.0F, r_outer * 2.0F},
            icon_color);
        ctx.fill_ellipse(
            jtui::RectF{cx - r_inner, cy - r_inner, r_inner * 2.0F, r_inner * 2.0F},
            c.bg_surface);
        // 缺口 — 在右上角咬掉一块,让环看起来有 gap。
        ctx.fill_rect(
            jtui::RectF{cx + 1.0F, cy - r_outer - 1.0F, r_outer + 2.0F, r_outer},
            c.bg_surface);
        // 箭头三角形指向缺口 — 简化用一个小三角。
        const std::vector<jtui::PointF> arrow{
            jtui::PointF{cx + r_outer - 1.0F, cy - r_outer * 0.3F},
            jtui::PointF{cx + r_outer + 4.0F, cy - r_outer * 0.3F},
            jtui::PointF{cx + r_outer + 1.5F, cy + 2.0F},
        };
        ctx.fill_polygon(arrow, icon_color);

        // Up — ↑ 箭头 (向上三角 + 竖线)。
        const auto up_r = up_btn_rect_();
        ctx.stroke_rounded_rect(up_r, c.border, 6.0F, 1.0F);
        const float ux = up_r.x + up_r.width * 0.5F;
        const float uy = up_r.y + up_r.height * 0.5F;
        const std::vector<jtui::PointF> up_arrow{
            jtui::PointF{ux,        uy - 6.0F},
            jtui::PointF{ux - 6.0F, uy},
            jtui::PointF{ux + 6.0F, uy},
        };
        ctx.fill_polygon(up_arrow, icon_color);
        // 竖线尾巴。
        ctx.fill_rect(jtui::RectF{ux - 1.5F, uy, 3.0F, 7.0F}, icon_color);

        // Upload — ↑ 箭头 + 底部下划线 (区别于 up,加底线表示「from disk」)。
        const auto ul_r = upload_btn_rect_();
        ctx.stroke_rounded_rect(ul_r, c.border, 6.0F, 1.0F);
        const float lx = ul_r.x + ul_r.width * 0.5F;
        const float ly = ul_r.y + ul_r.height * 0.5F;
        const std::vector<jtui::PointF> ul_arrow{
            jtui::PointF{lx,        ly - 7.0F},
            jtui::PointF{lx - 5.0F, ly - 1.0F},
            jtui::PointF{lx + 5.0F, ly - 1.0F},
        };
        ctx.fill_polygon(ul_arrow, icon_color);
        ctx.fill_rect(jtui::RectF{lx - 1.5F, ly - 1.0F, 3.0F, 5.0F}, icon_color);
        ctx.fill_rect(jtui::RectF{lx - 7.0F, ly + 6.5F, 14.0F, 2.0F}, icon_color);

        // Scope toggle — 显示当前 search_scope_ 中文名(当前 / 全局)。
        // 点击切换;Global 模式背景填 Accent 强调,提示按 Enter 会跑远端 find。
        const auto sr = scope_btn_rect_();
        const bool global_active = (search_scope_ == SearchScope::Global);
        if (global_active) {
            ctx.fill_rounded_rect(sr,
                jtui::theme::color_for(jtui::theme::Tone::Accent), 6.0F);
        } else {
            ctx.stroke_rounded_rect(sr, c.border, 6.0F, 1.0F);
        }
        ctx.draw_text(sr,
            global_active ? tr("files.search.scope_global")
                          : tr("files.search.scope_current"),
            global_active ? jtui::Color{1.0F, 1.0F, 1.0F, 1.0F}
                          : c.text_primary,
            jtui::TextAlignment::Center, 12.5F, /*bold=*/true);
    }

    // 「上一级」导航 — current_path_ 取 parent (去掉最后一段),根目录
    // 「/」时 no-op。
    void navigate_up_() {
        if (current_path_.empty() || current_path_ == "/") return;
        std::string p = current_path_;
        if (p.size() > 1 && p.back() == '/') p.pop_back();
        const auto slash = p.find_last_of('/');
        if (slash == std::string::npos) return;
        std::string parent = (slash == 0) ? std::string{"/"} : p.substr(0, slash);
        LOG_INFO(std::string{"FB: navigate_up_ from=["} + current_path_ + "]"
                 + " to=[" + parent + "]");
        current_path_ = std::move(parent);
        if (session_ != nullptr) session_->set_file_browser_path(current_path_);
        if (path_input_ != nullptr) path_input_->set_text(current_path_);
        clear_selection_state_();  // 内部已置 scroll_offset_ = 0 + 同步 Session
        refetch_right_();
        mark_dirty(jtui::DirtyFlags::Paint);
    }

    static constexpr float kToolbarReserve = 140.0F;  // 3×32 + 2×6 + 双侧 padding
    static constexpr float kBtnSize = 32.0F;
    static constexpr float kBtnGap  = 6.0F;
    static constexpr float kScopeBtnW    = 56.0F;
    static constexpr float kSearchBoxGap = 6.0F;

    bool on_event(jtui::Event& ev) override {
        jtui::EventBase& base = jtui::event_base(ev);

        // Capture-phase intercepts that need to fire BEFORE descendants:
        //   * Enter while path TextInput is focused → navigate. TextInput's
        //     handle_key_down doesn't consume Enter (find_bar uses the same
        //     trick), so without our capture the keystroke would bubble up
        //     to the root and be no-op'd.
        if (auto* key = std::get_if<jtui::KeyEvent>(&ev)) {
            if (key->kind == jtui::EventKind::KeyDown
                && key->key_code == 0x0D  // VK_RETURN
                && (base.phase == jtui::EventPhase::Capture
                    || base.phase == jtui::EventPhase::Target
                    || base.phase == jtui::EventPhase::Bubble)) {
                if (path_input_ != nullptr && path_input_->focused()) {
                    navigate_to_absolute_(path_input_->text());
                    base.handled = true;
                    return true;
                }
                if (search_input_ != nullptr && search_input_->focused()) {
                    // Current 模式 Enter 没特殊语义(filter 实时生效);
                    // Global 模式 Enter 触发远端 find worker。
                    if (search_scope_ == SearchScope::Global) {
                        kick_global_search_();
                    }
                    base.handled = true;
                    return true;
                }
            }
            if (key->kind == jtui::EventKind::KeyDown
                && key->key_code == 0x1B  // VK_ESCAPE
                && (base.phase == jtui::EventPhase::Capture
                    || base.phase == jtui::EventPhase::Target
                    || base.phase == jtui::EventPhase::Bubble)) {
                if (search_input_ != nullptr && search_input_->focused()) {
                    search_input_->set_text("");
                    if (view_mode_ == ViewMode::GlobalResults) {
                        view_mode_ = ViewMode::Normal;
                        if (session_ != nullptr) {
                            session_->set_file_browser_global_search({});
                        }
                    }
                    mark_dirty(jtui::DirtyFlags::Paint);
                    base.handled = true;
                    return true;
                }
            }
            // Type-to-jump — VK_A..VK_Z / VK_0..VK_9。条件:
            //   - 不能跟 Ctrl/Alt 一起按(那是快捷键,不是文本输入)
            //   - path_input_ 不能在焦点上(那是真在打路径,不是跳转)
            //   - 必须有目录已经加载完(entries_ 非空)
            // 命中后吃掉事件,不让它继续冒泡(否则可能被父级的快捷键当成
            // 别的指令)。
            // Enter 在 tree 面板 + 有 tree_jump_path_ 时导航到该目录(没 anchor
            // 落进 path_input/search_input/global-results 等其他 enter 语义路径)。
            if (key->kind == jtui::EventKind::KeyDown
                && key->key_code == 0x0D  // VK_RETURN
                && !key->ctrl && !key->alt
                && (base.phase == jtui::EventPhase::Target
                    || base.phase == jtui::EventPhase::Bubble)
                && (path_input_ == nullptr || !path_input_->focused())
                && (search_input_ == nullptr || !search_input_->focused())
                && active_panel_ == ActivePanel::Tree
                && !tree_jump_path_.empty()) {
                navigate_to_absolute_(tree_jump_path_);
                tree_jump_path_.clear();
                jump_prefix_.clear();
                base.handled = true;
                return true;
            }
            // Type-to-jump 触发条件:无 ctrl/alt,焦点不在两个文本框上;
            // List 模式需要 entries_ 非空且 view_mode_ 是 Normal;Tree 模式
            // 看 build_tree_items_ 不空(loaded_ 通常隐含为真,但 tree 切根
            // 时 items 可能短暂为空)。
            const bool can_tree = (active_panel_ == ActivePanel::Tree);
            const bool list_ready = !entries_.empty()
                && view_mode_ == ViewMode::Normal
                && active_panel_ == ActivePanel::List;
            if (key->kind == jtui::EventKind::KeyDown
                && !key->ctrl && !key->alt
                && (base.phase == jtui::EventPhase::Target
                    || base.phase == jtui::EventPhase::Bubble)
                && (path_input_ == nullptr || !path_input_->focused())
                && (search_input_ == nullptr || !search_input_->focused())
                && (can_tree || list_ready)) {
                const int vk = key->key_code;
                const bool is_alpha = (vk >= 0x41 && vk <= 0x5A);  // A-Z
                const bool is_digit = (vk >= 0x30 && vk <= 0x39);  // 0-9
                if (is_alpha || is_digit) {
                    const char ch = is_alpha
                        ? static_cast<char>(vk - 0x41 + 'a')
                        : static_cast<char>(vk - 0x30 + '0');
                    if (handle_type_to_jump_(ch)) {
                        base.handled = true;
                        return true;
                    }
                }
            }
        }

        if (base.phase != jtui::EventPhase::Target) {
            return jtui::Widget::on_event(ev);
        }
        // 桌面拖放文件/文件夹落到右栏 body → 触发批量上传到 current_path_。
        // 拖到 toolbar / tree 栏忽略(语义上"上传到当前打开的远端目录",只
        // 落右栏 list 才算)。空白远端目录也能接(current_path_ 即目标)。
        if (auto* drop = std::get_if<jtui::DropFilesEvent>(&ev)) {
            if (in_list_area_(drop->position) && !drop->paths_utf8.empty()) {
                handle_drop_files_(drop->paths_utf8);
                base.handled = true;
                return true;
            }
            return jtui::Widget::on_event(ev);
        }
        if (auto* m = std::get_if<jtui::MouseEvent>(&ev)) {
            // 滚动条 thumb 拖拽 — 优先于列宽 / 行点击。落在 tree/list thumb
            // 矩形内即进入拖拽态(锚定 Y + offset),实际 drag 在 on_mouse_move
            // 处理(jtUI dispatcher 按住后的 MouseMove 不经过 on_event)。
            if (m->kind == jtui::EventKind::MouseDown
                && m->button == jtui::MouseButton::Left
                && tree_thumb_rect_.contains(m->position)) {
                tree_dragging_       = true;
                drag_start_y_        = m->position.y;
                drag_start_tree_off_ = tree_scroll_offset_;
                base.handled = true;
                return true;
            }
            if (m->kind == jtui::EventKind::MouseDown
                && m->button == jtui::MouseButton::Left
                && list_thumb_rect_.contains(m->position)) {
                list_dragging_       = true;
                drag_start_y_        = m->position.y;
                drag_start_list_off_ = scroll_offset_;
                base.handled = true;
                return true;
            }
            // Track 空白处点击 → 同方向 PageUp/PageDown(VSCode
            // 同款交互)。优先级在 thumb hit-test 之后,所以落在 thumb 上
            // 的点击仍走 drag。不进入 drag、不冒泡 on_click — 直接吃掉。
            if (m->kind == jtui::EventKind::MouseDown
                && m->button == jtui::MouseButton::Left
                && tree_track_rect_.contains(m->position)) {
                const int page = (tree_page_step_ > 0) ? tree_page_step_ : 1;
                int new_off = tree_scroll_offset_;
                if (m->position.y < tree_thumb_rect_.y) {
                    new_off -= page;  // thumb 上方 → 看更早 → offset 减小
                } else if (m->position.y
                           > tree_thumb_rect_.y + tree_thumb_rect_.height) {
                    new_off += page;
                }
                new_off = std::clamp(new_off, 0, tree_max_off_);
                if (new_off != tree_scroll_offset_) {
                    tree_scroll_offset_ = new_off;
                    if (session_ != nullptr) {
                        session_->set_file_browser_tree_scroll_offset(
                            tree_scroll_offset_);
                    }
                    mark_dirty(jtui::DirtyFlags::Paint);
                }
                drag_consumed_click_ = true;  // 吃掉补来的 on_click 避免误选
                base.handled = true;
                return true;
            }
            if (m->kind == jtui::EventKind::MouseDown
                && m->button == jtui::MouseButton::Left
                && list_track_rect_.contains(m->position)) {
                const int page = (list_page_step_ > 0) ? list_page_step_ : 1;
                int new_off = scroll_offset_;
                if (m->position.y < list_thumb_rect_.y) {
                    new_off -= page;
                } else if (m->position.y
                           > list_thumb_rect_.y + list_thumb_rect_.height) {
                    new_off += page;
                }
                new_off = std::clamp(new_off, 0, list_max_off_);
                if (new_off != scroll_offset_) {
                    scroll_offset_ = new_off;
                    if (session_ != nullptr) {
                        session_->set_file_browser_scroll_offset(scroll_offset_);
                    }
                    mark_dirty(jtui::DirtyFlags::Paint);
                }
                drag_consumed_click_ = true;
                base.handled = true;
                return true;
            }
            // thumb 拖拽结束:置 drag_consumed_click_ 让紧接着补来的 on_click
            // 被 on_click 头部吃掉(避免落点恰好命中某行触发误选/导航)。
            if (m->kind == jtui::EventKind::MouseUp
                && m->button == jtui::MouseButton::Left
                && (tree_dragging_ || list_dragging_)) {
                tree_dragging_        = false;
                list_dragging_        = false;
                drag_consumed_click_  = true;
                mark_dirty(jtui::DirtyFlags::Paint);
                base.handled = true;
                return true;
            }
            // 列宽拖拽:左键按在分隔线上 → 进入 drag(吃掉 click,避免误选行)
            if (m->kind == jtui::EventKind::MouseDown
                && m->button == jtui::MouseButton::Left
                && hover_divider_idx_ >= 0
                && session_ != nullptr) {
                drag_divider_idx_ = hover_divider_idx_;
                drag_anchor_x_ = m->position.x;
                // 把 -1 sentinel 替换成实际像素值,后续 drag 才有锚点。
                std::array<float, 4> w = session_->file_browser_col_widths();
                if (w[0] < 0.0F) {
                    const jtui::RectF f = frame();
                    const float list_x = f.x + tree_width_() + kSplitterW;
                    const float list_w_total = f.x + f.width - list_x - 8.0F;
                    const ColLayout cols =
                        compute_cols_(list_x + 8.0F, list_w_total - 8.0F);
                    w = {cols.name_w, cols.size_w, cols.type_w, cols.mtime_w};
                    session_->set_file_browser_col_widths(w);
                }
                drag_start_w_ = w[drag_divider_idx_];
                base.handled = true;
                return true;
            }
            // 列宽拖拽结束:左键放手时如果在 drag 中,清状态(列宽已经
            // 在 on_mouse_move 里实时持久化进 Session)。
            if (m->kind == jtui::EventKind::MouseUp
                && m->button == jtui::MouseButton::Left
                && drag_divider_idx_ >= 0) {
                drag_divider_idx_ = -1;
                mark_dirty(jtui::DirtyFlags::Paint);
                base.handled = true;
                return true;
            }
            if (m->kind == jtui::EventKind::MouseDown
                && m->button == jtui::MouseButton::Right) {
                open_context_menu_(m->position);
                base.handled = true;
                return true;
            }
            // 拖出下载 arming — 左键 MouseDown 命中右栏 list 内某行就锁
            // (path / is_dir / 起手坐标),on_mouse_move 检测 delta 超
            // SM_CXDRAG 才真触发 DoDragDrop。不消费事件,让后续 click /
            // 双击导航流程继续走。"." / ".." 不允许拖。session 没连接 /
            // entries 空也不 arm(到时 on_mouse_move 也不会触发)。
            if (m->kind == jtui::EventKind::MouseDown
                && m->button == jtui::MouseButton::Left
                && session_ != nullptr
                && view_mode_ == ViewMode::Normal) {
                const jtui::RectF f = frame();
                const float row_top = f.y + kHeaderH + kListColHdrH;
                if (m->position.x > f.x + tree_width_()
                    && m->position.y >= row_top
                    && m->position.y <= f.y + f.height) {
                    const std::vector<std::size_t> visible = visible_indices_();
                    const std::size_t row = static_cast<std::size_t>(
                        (m->position.y - row_top) / kRowH);
                    const std::size_t vis = row
                        + static_cast<std::size_t>(scroll_offset_);
                    if (vis < visible.size()) {
                        const std::size_t idx = visible[vis];
                        if (idx < entries_.size()) {
                            const SftpEntry& e = entries_[idx];
                            if (e.name != "..") {
                                drag_out_armed_ = true;
                                drag_out_start_pos_ = m->position;
                                drag_out_path_ = join_path_(current_path_, e.name);
                                drag_out_is_dir_ = e.is_directory;
                            }
                        }
                    }
                }
            }
            // MouseUp 左键统一 reset arming(避免松手后 cursor 偶尔抖动
            // 又触发 stale path 拖出);其它 drag 模式的 MouseUp 已在上
            // 面各自路径 return,这里只覆盖"未消费的 MouseUp left"路径。
            if (m->kind == jtui::EventKind::MouseUp
                && m->button == jtui::MouseButton::Left
                && drag_out_armed_) {
                drag_out_armed_ = false;
                drag_out_path_.clear();
            }
            if (m->kind == jtui::EventKind::MouseWheel) {
                // delta > 0 = wheel up = scroll content up = decrement
                // offset. Route to tree vs list by current cursor x — both
                // sides scroll independently.
                const jtui::RectF f = frame();
                const bool over_tree = (m->position.x < f.x + tree_width_());
                const int step = (m->wheel_delta > 0.0F) ? -3 : 3;
                if (over_tree) {
                    const int new_off = std::max(0, tree_scroll_offset_ + step);
                    if (new_off != tree_scroll_offset_) {
                        tree_scroll_offset_ = new_off;
                        clamp_tree_scroll_();
                        if (session_ != nullptr) {
                            session_->set_file_browser_tree_scroll_offset(
                                tree_scroll_offset_);
                        }
                        mark_dirty(jtui::DirtyFlags::Paint);
                    }
                } else {
                    const int new_off = std::max(0, scroll_offset_ + step);
                    if (new_off != scroll_offset_) {
                        scroll_offset_ = new_off;
                        clamp_scroll_();
                        if (session_ != nullptr) {
                            session_->set_file_browser_scroll_offset(scroll_offset_);
                        }
                        mark_dirty(jtui::DirtyFlags::Paint);
                    }
                }
                base.handled = true;
                return true;
            }
        }
        return jtui::Widget::on_event(ev);
    }

    // 列宽拖拽 — drag 中:实时按 dx 调列宽 + 持久化 Session + 持续设
    // 双向箭头 cursor;非 drag:检测 hover 在哪个分隔线,命中切 cursor 到
    // 双向箭头(IDC_SIZEWE),非命中切回普通箭头(IDC_ARROW)。视觉反馈
    // 走 cursor 形状,paint 不再画绿色高亮线 — 跟 Win Explorer 同款。
    void on_mouse_move(jtui::PointF p) override {
        // 拖出下载触发 — 落点已 arm + 当前未进任何其它 drag 模式 + 移动距
        // 离超 Win32 拖动起手阈值 SM_CXDRAG/SM_CYDRAG(用户调过的 mouse
        // sensitivity 也复用)。触发后把 start_drag_out post 到下一轮消息:
        // DoDragDrop 是 OLE modal,会在内部泵 WM_TIMER/WM_PAINT 并可能触发
        // widget tree rebuild。如果直接在 MouseMove dispatch 栈里进入 modal,
        // modal 返回后 dispatcher 还会继续使用本轮的旧 EventState 指针。
        // 延后到当前 dispatch 栈完全退出后再进 modal,避免旧 hovered/pressed
        // 局部状态在 UI 重建后继续被触碰。
        if (drag_out_armed_
            && !tree_dragging_ && !list_dragging_
            && drag_divider_idx_ < 0) {
            const float dx = p.x - drag_out_start_pos_.x;
            const float dy = p.y - drag_out_start_pos_.y;
#if defined(_WIN32)
            const float thresh_x = static_cast<float>(GetSystemMetrics(SM_CXDRAG));
            const float thresh_y = static_cast<float>(GetSystemMetrics(SM_CYDRAG));
#else
            const float thresh_x = 4.0F;
            const float thresh_y = 4.0F;
#endif
            if (std::abs(dx) > thresh_x || std::abs(dy) > thresh_y) {
                std::string path = std::move(drag_out_path_);
                const bool is_dir = drag_out_is_dir_;
                std::shared_ptr<Session> session = session_;
                drag_out_armed_ = false;
                drag_out_path_.clear();
                if (auto* app = jtui::Application::instance()) {
                    app->post([session = std::move(session),
                               path = std::move(path),
                               is_dir]() mutable {
                        start_drag_out(std::move(session), path, is_dir);
                    });
                } else {
                    start_drag_out(std::move(session), path, is_dir);
                }
                return;
            }
        }
        // 滚动条 thumb 拖拽 — jtUI dispatcher 在 MouseDown 之后的 MouseMove
        // 直接走虚函数路径(不经 on_event),所以拖拽逻辑必须挂这里。优先于
        // 列宽 drag,因为同时只可能进入一种态。
        if (tree_dragging_) {
            const float dy = p.y - drag_start_y_;
            if (tree_track_h_ > 0.0F && tree_max_off_ > 0) {
                const float frac = dy / tree_track_h_;
                int new_off = drag_start_tree_off_
                    + static_cast<int>(frac * tree_max_off_);
                new_off = std::clamp(new_off, 0, tree_max_off_);
                if (new_off != tree_scroll_offset_) {
                    tree_scroll_offset_ = new_off;
                    if (session_ != nullptr) {
                        session_->set_file_browser_tree_scroll_offset(
                            tree_scroll_offset_);
                    }
                    mark_dirty(jtui::DirtyFlags::Paint);
                }
            }
            return;
        }
        if (list_dragging_) {
            const float dy = p.y - drag_start_y_;
            if (list_track_h_ > 0.0F && list_max_off_ > 0) {
                const float frac = dy / list_track_h_;
                int new_off = drag_start_list_off_
                    + static_cast<int>(frac * list_max_off_);
                new_off = std::clamp(new_off, 0, list_max_off_);
                if (new_off != scroll_offset_) {
                    scroll_offset_ = new_off;
                    if (session_ != nullptr) {
                        session_->set_file_browser_scroll_offset(scroll_offset_);
                    }
                    mark_dirty(jtui::DirtyFlags::Paint);
                }
            }
            return;
        }
        if (drag_divider_idx_ >= 0 && session_ != nullptr) {
            // drag 中:每次 mousemove 都重设 cursor(防 WM_SETCURSOR 间歇
            // 复位)。
            set_horizontal_resize_cursor(true);
            const jtui::RectF f = frame();
            const float list_x = f.x + tree_width_() + kSplitterW;
            const float list_w_total = f.x + f.width - list_x - 8.0F;
            const float content_w = list_w_total - 8.0F;
            std::array<float, 4> w = session_->file_browser_col_widths();
            // 安全兜底:若 -1 sentinel 残留(理论上 MouseDown 路径已写),
            // 不动避免读到 -1 当 px 值。
            if (w[0] < 0.0F) return;

            const float dx = p.x - drag_anchor_x_;
            float new_w = std::max(50.0F, drag_start_w_ + dx);
            // 上界:其它三列总宽 + perm min(80) ≤ content_w
            float other_total = 0.0F;
            for (int i = 0; i < 4; ++i) {
                if (i != drag_divider_idx_) other_total += w[i];
            }
            const float max_w = content_w - other_total - 80.0F;
            if (new_w > max_w) new_w = std::max(50.0F, max_w);

            if (new_w != w[drag_divider_idx_]) {
                w[drag_divider_idx_] = new_w;
                session_->set_file_browser_col_widths(w);
                mark_dirty(jtui::DirtyFlags::Paint);
            }
            return;
        }
        // 非 drag:命中分隔线 → 双向箭头;否则恢复默认箭头。每次 mousemove
        // 都判一次 — Win32 的 WM_SETCURSOR 在跨 hot area 时会复位,我们
        // 持续设保证 cursor 在 widget 内一直跟随热区状态。
        const int new_id = hit_test_divider_(p);
        set_horizontal_resize_cursor(new_id >= 0);
        if (new_id != hover_divider_idx_) {
            hover_divider_idx_ = new_id;
            // 不 mark_dirty — paint 不再依赖 hover_idx 高亮(留 idx 字段
            // 给 MouseDown 决策用)。
        }
    }

    void on_mouse_leave() override {
        // 离开 widget:cursor 恢复默认箭头。drag 中也需要 — drag 期间鼠标
        // 短暂出 widget 区域(跨 widget 边界拖列宽),应该让框架自然恢复
        // (WM_SETCURSOR 已经处理),这里显式 reset 兜底。
        set_horizontal_resize_cursor(false);
        if (drag_divider_idx_ < 0 && hover_divider_idx_ != -1) {
            hover_divider_idx_ = -1;
        }
    }

    void on_click(jtui::PointF p) override {
        if (session_ == nullptr) return;
        // 防御:thumb 拖拽结束后,dispatcher 可能补一次 on_click,落点正好
        // 命中某行 → 误选/误导航。MouseUp 已经置 drag_consumed_click_,
        // 这里吃掉这一次 click 后清空 sentinel。
        if (drag_consumed_click_) {
            drag_consumed_click_ = false;
            return;
        }
        // 防御:click 落点在列分隔线 ±4px 时跳过 — drag 结束的 MouseUp
        // 在某些 dispatcher 实现下仍会冒出 on_click,这里直接吃掉避免误
        // 选中行 / 误导航。
        if (hit_test_divider_(p) >= 0) return;
        const jtui::RectF f = frame();
        const float body_top = f.y + kHeaderH;

        // Toolbar 按钮 hit-test 优先于 body。
        if (p.y < body_top) {
            if (refresh_btn_rect_().contains(p)) {
                LOG_INFO(std::string{"FB: refresh_btn click loaded="}
                         + (loaded_ ? "yes" : "no")
                         + " current_path=[" + current_path_ + "]");
                if (loaded_) {
                    session_->file_browser_clear_dir_cache(current_path_);
                    refetch_right_();
                    mark_dirty(jtui::DirtyFlags::Paint);
                }
                return;
            }
            if (up_btn_rect_().contains(p)) {
                if (loaded_) navigate_up_();
                return;
            }
            if (scope_btn_rect_().contains(p)) {
                if (search_scope_ == SearchScope::Current) {
                    search_scope_ = SearchScope::Global;
                } else {
                    search_scope_ = SearchScope::Current;
                    view_mode_ = ViewMode::Normal;
                    if (session_ != nullptr) {
                        session_->set_file_browser_global_search({});
                    }
                }
                mark_dirty(jtui::DirtyFlags::Paint);
                return;
            }
            if (upload_btn_rect_().contains(p)) {
                if (loaded_) {
                    auto session_copy = session_;
                    const std::string dest_dir = current_path_;
                    if (auto* app = jtui::Application::instance()) {
                        // 跟 ContextMenu item callback 同样的 §3.15 模式 —
                        // pick_file_open 是 Win32 模态会嵌套泵消息,如果 inline
                        // 调跟当前 dispatch 栈混在一起。post 推迟到栈展开后。
                        app->post([session_copy, dest_dir]() {
                            std::string local = pick_file_open();
                            if (local.empty()) return;
                            std::string remote = dest_dir;
                            if (remote.empty() || remote.back() != '/') remote += '/';
                            remote += leaf_name_(local);
                            TransferState::start_upload(
                                session_copy, std::move(local), std::move(remote));
                        });
                    }
                }
                return;
            }
            return;  // path bar / 留白 — no action
        }

        if (!loaded_) return;
        const float tree_right = f.x + tree_width_();
        const ActivePanel new_panel = (p.x < tree_right)
            ? ActivePanel::Tree : ActivePanel::List;
        if (new_panel != active_panel_) {
            // 切面板 → 重置 type-to-jump 状态,避免 prefix / anchor 跨面板串味。
            jump_prefix_.clear();
            jump_anchor_idx_ = -1;
            if (!tree_jump_path_.empty()) {
                tree_jump_path_.clear();
                mark_dirty(jtui::DirtyFlags::Paint);
            }
        }
        active_panel_ = new_panel;
        if (new_panel == ActivePanel::Tree) {
            handle_tree_click_(p);
        } else {
            handle_list_click_(p);
        }
    }

    void paint(jtui::PaintContext& ctx) const override {
        const auto& c = jtui::theme::colors();
        const jtui::RectF f = frame();

        // 卡片底色 + 1px 实色边。drop-shadow 由主窗口外缘统一绘制,
        // 这里只保留 pane 内部分隔需要的简单边框。
        ctx.fill_rounded_rect(f, c.bg_surface, 8.0F);

        // 默认清空滚动条 thumb hit-test 缓存 — 不画 scrollbar 的路径(没数据
        // /未加载)就用 0 矩形,on_event hit-test 永远 false,避免上次 paint
        // 残留的旧 rect 接收点击。
        tree_thumb_rect_ = jtui::RectF{};
        list_thumb_rect_ = jtui::RectF{};
        tree_track_rect_ = jtui::RectF{};
        list_track_rect_ = jtui::RectF{};
        tree_track_h_    = 0.0F;
        list_track_h_    = 0.0F;
        tree_max_off_    = 0;
        list_max_off_    = 0;
        tree_page_step_  = 0;
        list_page_step_  = 0;

        // Path-bar separator. The TextInput child paints itself in the
        // header band — we just draw the divider line under it.
        ctx.fill_rect(jtui::RectF{f.x, f.y + kHeaderH - 1.0F, f.width, 1.0F},
                      c.border);

        // 工具栏(刷新 / 上一级 / 上传)。在 path_input 右侧的 toolbar
        // reserve 区域。session 没 connect 也画(灰),让用户感知到位置。
        paint_toolbar_(ctx, c);

        if (session_ == nullptr) {
            ctx.draw_text(
                jtui::RectF{f.x, f.y + f.height * 0.5F - 10.0F, f.width, 20.0F},
                tr("files.placeholder"), c.text_muted,
                jtui::TextAlignment::Center, 13.0F);
            return;
        }
        if (!loaded_) {
            ctx.draw_text(
                jtui::RectF{f.x, f.y + f.height * 0.5F - 10.0F, f.width, 20.0F},
                tr("files.loading"), c.text_muted,
                jtui::TextAlignment::Center, 13.0F);
            return;
        }

        // (Vertical divider 由 Splitter widget 自己 paint —— 不再手画。)
        paint_tree_(ctx, c);
        paint_list_(ctx, c);
    }

private:
    // ---- Tree side --------------------------------------------------------

    struct TreeItem {
        std::string path;
        std::string display_name;
        int depth;
        bool has_children_known;  // true once we've loaded this dir
        bool has_children;
        bool expanded;
    };

    [[nodiscard]] std::vector<TreeItem> build_tree_items_() const {
        std::vector<TreeItem> out;
        if (tree_root_.empty()) return out;
        walk_tree_(tree_root_, 0, out);
        return out;
    }

    void walk_tree_(const std::string& path, int depth,
                    std::vector<TreeItem>& out) const {
        TreeItem item;
        item.path = path;
        item.depth = depth;
        item.expanded = tree_expanded_.count(path) > 0;
        item.display_name = (depth == 0) ? leaf_name_or_root_(path)
                                          : leaf_name_(path);

        const auto it = tree_children_.find(path);
        item.has_children_known = (it != tree_children_.end());
        item.has_children = item.has_children_known && !it->second.empty();
        out.push_back(item);

        if (item.expanded && item.has_children_known) {
            for (const auto& child : it->second) {
                walk_tree_(join_path_(path, child.name), depth + 1, out);
            }
        }
    }

    void ensure_tree_dir_loaded_(const std::string& path) {
        if (tree_children_.count(path) > 0) return;

        // Try Session cache first;miss 会 kick worker 同时返回 nullopt,
        // 此时 tree_children_[path] 不写入(节点 expanded 但子项空,worker
        // 完成后 tick 轮询代际变化会再调本函数填入)。这避免把「未知」
        // 当成「真空」缓存到 tree_children_ 里。
        auto opt = list_cached_or_kick_(path);
        if (!opt) return;

        // Tree only renders subdirectories — filter and sort by name.
        std::vector<SftpEntry> dirs;
        dirs.reserve(opt->size());
        for (auto& e : *opt) {
            if (!e.is_directory) continue;
            if (e.name == "." || e.name == "..") continue;
            dirs.push_back(std::move(e));
        }
        std::sort(dirs.begin(), dirs.end(),
                  [](const SftpEntry& a, const SftpEntry& b) {
                      return a.name < b.name;
                  });
        tree_children_[path] = std::move(dirs);
    }

    // 异步目录列表查询。Session cache 命中即同步返回(O(1));miss 时
    // 派发 worker thread 调 sftp_list,UI 立刻拿到 nullopt → 渲染「加载
    // 中…」;worker 完成后写 cache + bump 代际,FileBrowser tick 轮询代际
    // 变化重新读 cache + mark_dirty。
    //
    // 设计要点:
    //   - 调用频次保护:try_mark_dir_pending 一次性原子标记 pending,
    //     后续重复调 list_cached_or_kick_(同 path) 直接 return nullopt
    //     不再开新 worker。tick 轮询期间也只在 cache 仍 miss 时才会再
    //     落到这个分支(见 tick poll 逻辑)。
    //   - worker 持 shared_ptr<Session>,Session 生命周期由 worker 持
    //     有的 ref 兜底,即便 FileBrowser 销毁(theme rebuild / tab 关闭)
    //     worker 也能完成写回。后续新 FileBrowser 直接 cache hit。
    //   - SSH 断开期间 sftp_list 返回空 + 内部 fail,worker 调
    //     abort_dir_fetch 不写 cache,refresh / 重连后重试。区别于真空
    //     目录(成功的空 listing)。
    std::optional<std::vector<SftpEntry>>
    list_cached_or_kick_(const std::string& path) {
        if (session_ == nullptr) return std::vector<SftpEntry>{};
        if (auto cached = session_->file_browser_dir_cache(path)) {
            return std::move(*cached);
        }
        // Cache miss — kick worker if not already in flight。
        if (session_->file_browser_try_mark_dir_pending(path)) {
            LOG_INFO(std::string{"FB: list_kick_worker path=["} + path + "]");
            auto sess = session_;  // 保留 Session 生命周期到 worker 结束
            const std::string p = path;
            std::thread([sess, p]() {
                const int st0 = static_cast<int>(sess->ssh().state());
                if (sess->ssh().state() != SshState::Connected) {
                    LOG_WARN(std::string{"FB: worker abort@pre state="}
                             + std::to_string(st0)
                             + " path=[" + p + "]");
                    sess->file_browser_abort_dir_fetch(p);
                    return;
                }
                std::vector<SftpEntry> fresh = sess->ssh().sftp_list(p);
                const int st1 = static_cast<int>(sess->ssh().state());
                if (sess->ssh().state() != SshState::Connected) {
                    // 中途断开 — 别拿一份空 listing 污染 cache。
                    LOG_WARN(std::string{"FB: worker abort@post state="}
                             + std::to_string(st1)
                             + " path=[" + p + "]"
                             + " fetched=" + std::to_string(fresh.size()));
                    sess->file_browser_abort_dir_fetch(p);
                    return;
                }
                LOG_INFO(std::string{"FB: worker finish path=["} + p + "]"
                         + " entries=" + std::to_string(fresh.size()));
                sess->file_browser_finish_dir_fetch(p, std::move(fresh));
            }).detach();
        }
        return std::nullopt;
    }

    void handle_tree_click_(jtui::PointF p) {
        const jtui::RectF f = frame();
        const float row_top = f.y + kHeaderH + kListPadTop;
        const auto items = build_tree_items_();

        const std::size_t visible_idx = static_cast<std::size_t>(
            (p.y - row_top) / kRowH);
        const std::size_t idx =
            visible_idx + static_cast<std::size_t>(tree_scroll_offset_);
        if (idx >= items.size()) return;

        const TreeItem& it = items[idx];
        const float x_in_tree = p.x - f.x;
        const float arrow_x_min = 8.0F + static_cast<float>(it.depth) * kIndent;
        const float arrow_x_max = arrow_x_min + 16.0F;

        // Click on the disclosure triangle → toggle.
        if (x_in_tree >= arrow_x_min && x_in_tree <= arrow_x_max) {
            const bool was_expanded = it.expanded;
            if (was_expanded) {
                tree_expanded_.erase(it.path);
            } else {
                ensure_tree_dir_loaded_(it.path);
                tree_expanded_.insert(it.path);
            }
            if (session_ != nullptr) {
                session_->set_file_browser_expanded(tree_expanded_);
            }
            // Item count changed — pull scroll back into bounds so a stray
            // collapse doesn't leave the tree showing an empty band below.
            clamp_tree_scroll_();
            mark_dirty(jtui::DirtyFlags::Paint);
            return;
        }

        // Click on the label → select that path into the right list.
        if (it.path != current_path_) {
            LOG_INFO(std::string{"FB: tree_click select from=["} + current_path_ + "]"
                     + " to=[" + it.path + "]");
            current_path_ = it.path;
            if (session_ != nullptr) session_->set_file_browser_path(current_path_);
            if (path_input_ != nullptr) path_input_->set_text(current_path_);
            scroll_offset_ = 0;
            refetch_right_();
            mark_dirty(jtui::DirtyFlags::Paint);
        }
    }

    void paint_tree_(jtui::PaintContext& ctx, const auto& c) const {
        const jtui::RectF f = frame();
        const auto items = build_tree_items_();
        const float row_top = f.y + kHeaderH + kListPadTop;
        const float row_bottom = f.y + f.height - 8.0F;
        const std::size_t max_rows = (row_bottom > row_top)
            ? static_cast<std::size_t>((row_bottom - row_top) / kRowH)
            : 0U;

        const std::size_t start = static_cast<std::size_t>(tree_scroll_offset_);
        const std::size_t end = std::min(items.size(), start + max_rows);

        for (std::size_t i = start; i < end; ++i) {
            const TreeItem& it = items[i];
            const float ry = row_top + static_cast<float>(i - start) * kRowH;
            const float arrow_x = f.x + 8.0F
                                  + static_cast<float>(it.depth) * kIndent;

            // 高亮分层:
            //   1. current_path_ (你在这) — accent_soft 软填充,主高亮
            //   2. tree_jump_path_ (键盘 type-to-jump 选中) — accent 描边,
            //      跟 current 区分:用户按字母键选了某个目录但还没按 Enter,
            //      用描边表示"待确认";按 Enter 后会 navigate 把 current_path_
            //      也搬过来,两个高亮合一。
            //   3. rclick_tree_path_ (右键操作目标) — 已废弃渲染(见原注释)。
            const bool is_current = it.path == current_path_;
            const bool is_tree_jump = !tree_jump_path_.empty()
                && it.path == tree_jump_path_;
            if (is_current) {
                ctx.fill_rounded_rect(
                    jtui::RectF{f.x + 2.0F, ry, tree_width_() - 4.0F, kRowH - 1.0F},
                    c.accent_soft, 4.0F);
            }
            if (is_tree_jump && !is_current) {
                ctx.stroke_rounded_rect(
                    jtui::RectF{f.x + 2.0F, ry, tree_width_() - 4.0F, kRowH - 1.0F},
                    jtui::theme::color_for(jtui::theme::Tone::Accent),
                    4.0F, 1.5F);
            }

            // Disclosure triangle. Show only when we know there are children
            // OR we don't know yet (so user can click to load).
            const bool show_arrow = !it.has_children_known || it.has_children;
            if (show_arrow) {
                const char* arrow = it.expanded ? "\xe2\x96\xbc"   // ▼
                                                 : "\xe2\x96\xb6"; // ▶
                ctx.draw_text(
                    jtui::RectF{arrow_x, ry, 16.0F, kRowH},
                    arrow, c.text_muted,
                    jtui::TextAlignment::Leading, 11.0F);
            }

            // Tree 行只有目录(树是按目录展开的,叶子也是目录),走系统
            // 文件夹图标。fallback 自绘黄文件夹。
            const float name_x = arrow_x + 18.0F;
            paint_folder_or_file_icon_(ctx, name_x, ry, kRowH,
                                         /*is_directory=*/true, {});
            const float label_x = name_x + 22.0F;
            ctx.draw_text(
                jtui::RectF{label_x, ry,
                             f.x + tree_width_() - label_x - 4.0F, kRowH},
                it.display_name,
                (it.path == current_path_) ? c.text_primary : c.text_secondary,
                jtui::TextAlignment::Leading, 14.5F,
                /*bold=*/(it.path == current_path_));
        }

        // Tree scrollbar — only when the visible window can't show all items.
        // 10px 宽 + 圆角 thumb,跟终端滚动条一致;paint 同时把 thumb 屏幕
        // rect、track 高度、max offset 缓存到 mutable 成员,supplying
        // on_event hit-test 与 on_mouse_move 拖拽换算所需参数。
        if (items.size() > max_rows && max_rows > 0) {
            constexpr float kBarThick  = 10.0F;
            constexpr float kBarGap    = 2.0F;
            constexpr float kBarRadius = 5.0F;
            const float sb_x = f.x + tree_width_() - kBarThick - kBarGap;
            const float sb_y = row_top;
            const float sb_h = row_bottom - row_top;
            const jtui::RectF track{sb_x, sb_y, kBarThick, sb_h};
            ctx.fill_rounded_rect(track, c.track, kBarRadius);
            const float thumb_h = std::max(20.0F,
                sb_h * (static_cast<float>(max_rows) /
                        static_cast<float>(items.size())));
            const int max_off_i = static_cast<int>(items.size() - max_rows);
            const float max_off = static_cast<float>(max_off_i);
            const float thumb_y = sb_y +
                (sb_h - thumb_h) *
                (static_cast<float>(tree_scroll_offset_) / max_off);
            const jtui::RectF thumb{sb_x, thumb_y, kBarThick, thumb_h};
            ctx.fill_rounded_rect(thumb, c.text_muted, kBarRadius);
            tree_thumb_rect_ = thumb;
            tree_track_rect_ = track;
            tree_track_h_    = sb_h - thumb_h;
            tree_max_off_    = max_off_i;
            tree_page_step_  = static_cast<int>(max_rows);
        }
    }

    // ---- Right list -------------------------------------------------------

    void refetch_right_() {
        // 注意:本函数只刷新 entries_,**不动 selection,也不动 scroll**。
        // 原本这里会清两者,但 tick 的 gen-poll 分支会调本函数 — 任何
        // 后台 worker bump 代际都会清掉用户刚选中的行 / 刚滚到的位置,
        // 表现为「点右键文件就跳回顶」「选区高亮一闪而失」。「切目录」
        // 的清零责任挪到 navigate_to_ / navigate_up_ / navigate_to_absolute_,
        // 它们才是真正改 current_path_ 的地方;本函数只确保 scroll 不
        // 越界(条目变少时 clamp)。
        auto opt = list_cached_or_kick_(current_path_);
        if (!opt) {
            // pending — 清空 entries_ 让 paint_list_ 走「加载中…」分支。
            // 不保留旧 entries_(stale data 比 loading 文案更误导用户)。
            entries_.clear();
            return;
        }
        entries_ = std::move(*opt);
        apply_sort_();
        clamp_scroll_();  // 条目数变少时把 scroll_offset_ 拉回合法范围
        // 同步 clamp 后的 scroll 到 Session(clamp_scroll_ 不会自己同步)。
        if (session_ != nullptr) {
            session_->set_file_browser_scroll_offset(scroll_offset_);
        }
        // 如果选区 idx 越界(例如刷新后条目数变少),clamp 到合法范围。
        if (selected_list_idx_ >= 0
            && static_cast<std::size_t>(selected_list_idx_) >= entries_.size()) {
            selected_list_idx_ = -1;
            if (session_ != nullptr) session_->set_file_browser_selected_idx(-1);
        }
    }

    // 切目录前调:清选区 + tree 右击高亮 + 滚到顶。统一入口避免每个
    // navigate_* 重复粘贴。session 持久化层同步,跨 rebuild 保证一致。
    void clear_selection_state_() {
        selected_list_idx_ = -1;
        rclick_tree_path_.clear();
        scroll_offset_ = 0;  // 新目录从头看起
        if (session_ != nullptr) {
            session_->set_file_browser_selected_idx(-1);
            session_->set_file_browser_rclick_tree_path({});
            session_->set_file_browser_scroll_offset(0);
        }
    }

    void handle_list_click_(jtui::PointF p) {
        const jtui::RectF f = frame();
        const float list_x = f.x + tree_width_() + kSplitterW;
        const float row_top = f.y + kHeaderH + kListColHdrH;
        if (p.y < row_top) {
            // 列头点击 → 切排序。GlobalResults 模式下无列头,跳过。
            if (view_mode_ == ViewMode::Normal) {
                handle_list_header_click_(p);
            }
            return;
        }

        // Global search 结果模式 — 点击某行跳到该路径的父目录并选中文件。
        if (view_mode_ == ViewMode::GlobalResults) {
            const Session::FileBrowserGlobalSearch s = (session_ != nullptr)
                ? session_->file_browser_global_search()
                : Session::FileBrowserGlobalSearch{};
            const std::size_t row = static_cast<std::size_t>(
                (p.y - row_top) / kRowH);
            const std::size_t idx = row
                + static_cast<std::size_t>(scroll_offset_);
            if (idx < s.results.size()) {
                handle_global_result_click_(s.results[idx]);
            }
            return;
        }

        // Current 模式 — visible 行号翻译到 entries_ idx。
        const std::vector<std::size_t> visible = visible_indices_();
        const std::size_t row = static_cast<std::size_t>(
            (p.y - row_top) / kRowH);
        const std::size_t vis = row + static_cast<std::size_t>(scroll_offset_);
        if (vis >= visible.size()) return;
        const std::size_t idx = visible[vis];
        if (idx >= entries_.size()) return;

        // Windows 资源管理器风格:单击仅选中 + 高亮,双击才进入子目录
        // (或将来打开 Editor)。靠 last_click 时间窗 + idx 比对识别双
        // 击,因为 jtUI 没有 MouseDoubleClick event。
        //   - 同 idx + 间隔 ≤ kDoubleClickMs → 视为双击
        //   - 其它情况(首击 / 不同 idx / 超时)→ 单击
        // jtUI 的 system_clock::now() 在主线程 on_click 内取,无并发问题。
        const auto now = std::chrono::steady_clock::now();
        const bool is_double_click =
            (last_click_idx_ == static_cast<int>(idx))
            && (std::chrono::duration_cast<std::chrono::milliseconds>(
                    now - last_click_time_).count() <= kDoubleClickMs);
        last_click_idx_ = static_cast<int>(idx);
        last_click_time_ = now;

        // 单击 / 双击都更新选区高亮(双击也要选中,符合 Windows 习惯
        // —— 双击点击的目标对应当前选中项)。tree rclick 高亮一并清掉。
        selected_list_idx_ = static_cast<int>(idx);
        rclick_tree_path_.clear();
        if (session_ != nullptr) {
            session_->set_file_browser_selected_idx(selected_list_idx_);
            session_->set_file_browser_rclick_tree_path({});
        }

        const SftpEntry& e = entries_[idx];
        if (is_double_click && e.is_directory) {
            // 双击目录 → 导航(navigate_to_ 内部会 clear_selection_state_)。
            navigate_to_(e.name);
        } else if (is_double_click && !e.is_directory && e.name != "..") {
            // 双击文件 → 按 DefaultOpenModeManager 偏好分派:
            //   System  → 下载 temp + ShellExecute open (Windows 关联程序)
            //   Editor  → in-app EditorView (sftp 直接读写,不下载本地)
            // 用户在右键菜单「打开方式 ▸」二级子菜单切换。
            const std::string remote = join_path_(current_path_, e.name);
            if (DefaultOpenModeManager::current() == DefaultOpenMode::Editor) {
                EditorState::open(session_, remote);
            } else {
                open_remote_file_in_local_editor_(session_, remote);
            }
        }
        mark_dirty(jtui::DirtyFlags::Paint);
        (void)list_x;
    }

    // 列头点击 — hit-test 落在哪一列,同列翻转升降序,不同列切到该列默认升序。
    // 排序状态写回 Session 跨 rebuild 保留;entries_ 立即原地重排,scroll 滚回顶
    // 让用户看到的是新顺序的开头(跟 Explorer 行为一致)。
    void handle_list_header_click_(jtui::PointF p) {
        if (session_ == nullptr) return;
        const jtui::RectF f = frame();
        const float list_x = f.x + tree_width_() + kSplitterW;
        const float list_w_total = f.x + f.width - list_x - 8.0F;
        const ColLayout cols = compute_cols_(list_x + 8.0F, list_w_total - 8.0F);
        // 用列起点 x 切片判断:落在 [name_x, size_x) 算 Name 头,等等。
        // perm 列不参与排序 — 落在 perm 区直接 return。
        using SortCol = Session::FileBrowserSortColumn;
        SortCol clicked;
        if      (p.x < cols.size_x)  clicked = SortCol::Name;
        else if (p.x < cols.type_x)  clicked = SortCol::Size;
        else if (p.x < cols.mtime_x) clicked = SortCol::Type;
        else if (p.x < cols.perm_x)  clicked = SortCol::Mtime;
        else                         return;  // perm 列无排序

        const SortCol cur = session_->file_browser_sort_column();
        if (clicked == cur) {
            // 同列再点:升降序翻转
            session_->set_file_browser_sort_ascending(
                !session_->file_browser_sort_ascending());
        } else {
            // 切到新列:默认升序(name/size/type 升序更直观,mtime 多数人想看
            // 最新所以例外 — Explorer 切到 mtime 也是默认降序)
            session_->set_file_browser_sort_column(clicked);
            session_->set_file_browser_sort_ascending(clicked != SortCol::Mtime);
        }
        apply_sort_();
        // 排序变了,旧 scroll 位置在新顺序里失去意义,滚到顶让用户看新顺序开头。
        scroll_offset_ = 0;
        session_->set_file_browser_scroll_offset(0);
        mark_dirty(jtui::DirtyFlags::Paint);
    }

    // 按 Session 当前排序状态对 entries_ 做原地排序。"directories first" 不变
    // (Explorer 通行规则),组内按选中列 + 方向比;同值 fallback
    // 按 name 升序保持稳定外观。
    void apply_sort_() {
        using SortCol = Session::FileBrowserSortColumn;
        const SortCol col = (session_ != nullptr)
            ? session_->file_browser_sort_column()
            : SortCol::Name;
        const bool asc = (session_ == nullptr)
            || session_->file_browser_sort_ascending();

        auto extension_of = [](const std::string& name) -> std::string {
            const auto dot = name.find_last_of('.');
            // 隐藏文件 ".bashrc" 没扩展名 — find_last_of 会找到首字符的 '.',
            // 这种当作 "无扩展" 处理。
            if (dot == std::string::npos || dot == 0) return {};
            return name.substr(dot + 1);
        };

        std::sort(entries_.begin(), entries_.end(),
            [col, asc, &extension_of](const SftpEntry& a, const SftpEntry& b) {
                if (a.is_directory != b.is_directory) return a.is_directory;
                int cmp = 0;
                switch (col) {
                case SortCol::Name:
                    cmp = a.name.compare(b.name);
                    break;
                case SortCol::Size:
                    if (a.size != b.size) cmp = (a.size < b.size) ? -1 : 1;
                    break;
                case SortCol::Type: {
                    const std::string ea = extension_of(a.name);
                    const std::string eb = extension_of(b.name);
                    cmp = ea.compare(eb);
                    break;
                }
                case SortCol::Mtime:
                    if (a.mtime != b.mtime) cmp = (a.mtime < b.mtime) ? -1 : 1;
                    break;
                }
                // 同主键值 fallback name 升序,稳定外观。
                if (cmp == 0) cmp = a.name.compare(b.name);
                return asc ? (cmp < 0) : (cmp > 0);
            });
    }

    void navigate_to_(const std::string& name) {
        std::string next;
        if (name == "..") {
            if (current_path_ == "/" || current_path_.empty()) return;
            const auto slash = current_path_.find_last_of('/');
            next = (slash == 0) ? "/" : current_path_.substr(0, slash);
        } else {
            next = join_path_(current_path_, name);
        }
        LOG_INFO(std::string{"FB: navigate_to_ name=["} + name + "]"
                 + " from=[" + current_path_ + "]"
                 + " to=[" + next + "]");
        current_path_ = std::move(next);
        if (session_ != nullptr) session_->set_file_browser_path(current_path_);
        if (path_input_ != nullptr) path_input_->set_text(current_path_);
        clear_selection_state_();  // 内部已置 scroll_offset_ = 0 + 同步 Session
        sync_tree_to_path_(current_path_);
        refetch_right_();
        mark_dirty(jtui::DirtyFlags::Paint);
    }

    // Absolute-path navigation (driven by the path-bar TextInput). Resolves
    // ".", "..", trailing slashes; relative paths are interpreted as
    // joined under current_path_. Empty input snaps back to "/".
    void navigate_to_absolute_(std::string raw) {
        if (session_ == nullptr) return;
        LOG_INFO(std::string{"FB: navigate_to_absolute_ raw=["} + raw + "]"
                 + " current_path_before=[" + current_path_ + "]");
        // Trim whitespace.
        while (!raw.empty() && (raw.back() == ' ' || raw.back() == '\t')) raw.pop_back();
        std::size_t lead = 0;
        while (lead < raw.size() && (raw[lead] == ' ' || raw[lead] == '\t')) ++lead;
        raw.erase(0, lead);
        if (raw.empty()) raw = "/";

        // Relative paths get composed under current_path_; absolute paths
        // pass through. We don't run sftp_realpath — it requires the target
        // to exist, but the UI shouldn't block a user typing a path that
        // happens to be wrong (the refetch call below will return empty
        // and the right pane will show "(empty directory)" instead of
        // silently no-op'ing).
        std::string target = (raw[0] == '/')
            ? raw
            : join_path_(current_path_, raw);

        // Collapse trailing slashes (except for "/").
        while (target.size() > 1 && target.back() == '/') target.pop_back();
        if (target.empty()) target = "/";

        current_path_ = std::move(target);
        LOG_INFO(std::string{"FB: navigate_to_absolute_ resolved current_path=["}
                 + current_path_ + "]");
        session_->set_file_browser_path(current_path_);
        if (path_input_ != nullptr) path_input_->set_text(current_path_);
        clear_selection_state_();  // 内部已置 scroll_offset_ = 0 + 同步 Session
        sync_tree_to_path_(current_path_);
        refetch_right_();
        mark_dirty(jtui::DirtyFlags::Paint);
    }

    // Sync tree to show current_path_ — expand all ancestor directories
    // so the user can see where they are in the tree hierarchy. Called
    // after every navigation (list click, ".." click, path bar Enter).
    void sync_tree_to_path_(const std::string& path) {
        if (path.empty() || path == "/") return;
        // Walk ancestor chain using '/' as delimiter:
        //   "/home/jz/docs" -> expand "/home", "/home/jz", "/home/jz/docs"
        // Root "/" is always expanded at init; each ancestor must be
        // loaded before it can be expanded.
        std::size_t pos = 0;
        while ((pos = path.find('/', pos + 1)) != std::string::npos) {
            const std::string ancestor = path.substr(0, pos);
            if (tree_expanded_.find(ancestor) == tree_expanded_.end()) {
                ensure_tree_dir_loaded_(ancestor);
                tree_expanded_.insert(ancestor);
            }
        }
        // Expand the target path itself so its children are visible.
        if (tree_expanded_.find(path) == tree_expanded_.end()) {
            ensure_tree_dir_loaded_(path);
            tree_expanded_.insert(path);
        }
        if (session_ != nullptr) {
            session_->set_file_browser_expanded(tree_expanded_);
        }
    }

    // Build menu items for a right-click and hand to ContextMenuState.
    // Hit-tests pane (tree vs list) and row to figure out the target path
    // — if user right-clicked empty space the target falls back to
    // current_path_. Most items are intentionally disabled until SFTP
    // file ops (rename / delete / mkdir / chmod / upload / download) land.
    void open_context_menu_(jtui::PointF p) {
        const jtui::RectF f = frame();
        const float body_top = f.y + kHeaderH;

        // Right-click in the path bar area — no menu (the TextInput's
        // own context menu, if jtUI ever ships one, would handle it).
        if (p.y < body_top) return;

        const float tree_right = f.x + tree_width_();
        const bool in_tree = (p.x < tree_right);

        std::string target_path = current_path_;
        bool target_is_dir = true;
        bool has_target = false;  // false = empty-space click, target falls
                                   // back to current_path_

        if (in_tree) {
            const auto items = build_tree_items_();
            const float row_top = f.y + kHeaderH + kListPadTop;
            if (p.y >= row_top) {
                const std::size_t visible_idx = static_cast<std::size_t>(
                    (p.y - row_top) / kRowH);
                const std::size_t idx =
                    visible_idx + static_cast<std::size_t>(tree_scroll_offset_);
                if (idx < items.size()) {
                    has_target = true;
                    target_path = items[idx].path;
                    target_is_dir = true;  // tree only contains dirs
                    // 高亮 — tree 默认按 current_path_ 高亮,但右击别的
                    // 行时菜单实际操作的是这行,必须显式标出来。
                    rclick_tree_path_ = target_path;
                    selected_list_idx_ = -1;  // 互斥:tree 选中时清右栏选中
                    if (session_ != nullptr) {
                        session_->set_file_browser_rclick_tree_path(rclick_tree_path_);
                        session_->set_file_browser_selected_idx(-1);
                    }
                }
            }
        } else {
            const float row_top = f.y + kHeaderH + kListColHdrH;
            if (p.y >= row_top && view_mode_ == ViewMode::Normal) {
                const std::vector<std::size_t> visible = visible_indices_();
                const std::size_t row = static_cast<std::size_t>(
                    (p.y - row_top) / kRowH);
                const std::size_t vis =
                    row + static_cast<std::size_t>(scroll_offset_);
                if (vis < visible.size()) {
                    const std::size_t idx = visible[vis];
                    if (idx < entries_.size()) {
                        has_target = true;
                        target_path = join_path_(current_path_, entries_[idx].name);
                        target_is_dir = entries_[idx].is_directory;
                        // 同步右栏选中,让菜单的操作目标对用户可见。
                        selected_list_idx_ = static_cast<int>(idx);
                        rclick_tree_path_.clear();
                        if (session_ != nullptr) {
                            session_->set_file_browser_selected_idx(selected_list_idx_);
                            session_->set_file_browser_rclick_tree_path({});
                        }
                    }
                }
            }
            // GlobalResults 模式下不开 entries 上下文菜单(has_target 留 false)
        }
        // 不管命中与否,本次右击都可能改了高亮 — 让 paint 跟上。menu
        // 自身打开会触发 rebuild(走 ContextMenuState→on_changed→post),
        // 新构建的 FileBrowser 通过 Session 持久化会丢这个 transient
        // 状态;但当前帧 / menu 出现前的那一帧渲染时高亮可见,够给用户
        // 反馈了。后续如要跨 rebuild 保留,把 selection 外置到 Session。
        mark_dirty(jtui::DirtyFlags::Paint);

        // Snapshot everything the lambdas need by value — the FileBrowser
        // widget gets destroyed by the menu-open rebuild (§3.11), so any
        // [this] capture would dangle on click. Same pattern as the
        // terminal's open_context_menu.
        const std::string clicked_path = target_path;
        const std::string refresh_path = current_path_;
        auto session = session_;

        std::vector<MenuItem> menu_items;
        // Refresh — drops only the *current directory*'s cached listing so
        // the post-rebuild FileBrowser sees one cache miss and goes to the
        // wire for that single dir。原实现是 clear_all_dir_cache,把所有
        // 已展开 ancestor 的 cache 也清掉,触发 tick gen-bump 一次性 kick
        // 多个 worker 并发跑 sftp_list —— libssh2 单 session 不可重入
        // ([[libssh2_single_session]]),并发拉取会污染部分 path 的 cache
        // (拿到 entries=0 写回),表现为「刷新后左侧树消失 + 右栏跳回根」。
        // 跟工具栏 refresh 按钮一致:只清 current_path_ 一条。
        menu_items.push_back(MenuItem{
            tr("filemenu.refresh"), {},
            [session, refresh_path]() {
                if (session) session->file_browser_clear_dir_cache(refresh_path);
            },
            true, false});
        menu_items.push_back(MenuItem{{}, {}, {}, true, true});  // separator

        // Open — 按 DefaultOpenModeManager 当前偏好打开,跟双击行为一致。
        // 打开方式 ▸ 二级子菜单 — 「系统默认 / jtcli 编辑器」二选一,勾在
        // 当前默认项前。点击 sub-item: 1) 切换默认偏好(持久化), 2) 立即
        // 用该方式打开当前文件。仅文件可用,目录禁用。
        const std::string open_remote = target_path;
        const bool can_open = has_target && !target_is_dir;
        const DefaultOpenMode cur_mode = DefaultOpenModeManager::current();

        menu_items.push_back(MenuItem{
            tr("filemenu.open"), {},
            [session, open_remote]() {
                if (DefaultOpenModeManager::current() == DefaultOpenMode::Editor) {
                    EditorState::open(session, open_remote);
                } else {
                    open_remote_file_in_local_editor_(session, open_remote);
                }
            },
            can_open, false});

        MenuItem open_with_item{};
        open_with_item.label = tr("filemenu.open_with");
        open_with_item.enabled = can_open;
        // sub_items 非空 → ContextMenu 自动渲染 ▸ + hover 展开二级 panel。
        // 二级 leaf 的 on_click 切换偏好 + 立即用该方式打开。
        MenuItem sub_system{};
        sub_system.label = tr("filemenu.open_with.system");
        sub_system.checked = (cur_mode == DefaultOpenMode::System);
        sub_system.on_click = [session, open_remote]() {
            DefaultOpenModeManager::set(DefaultOpenMode::System);
            open_remote_file_in_local_editor_(session, open_remote);
        };
        MenuItem sub_editor{};
        sub_editor.label = tr("filemenu.open_with.editor");
        sub_editor.checked = (cur_mode == DefaultOpenMode::Editor);
        sub_editor.on_click = [session, open_remote]() {
            DefaultOpenModeManager::set(DefaultOpenMode::Editor);
            EditorState::open(session, open_remote);
        };
        open_with_item.sub_items = {std::move(sub_system), std::move(sub_editor)};
        menu_items.push_back(std::move(open_with_item));

        menu_items.push_back(MenuItem{{}, {}, {}, true, true});

        // Copy path — works now. Captures the snapshot path; lambda only
        // touches that and write_clipboard_text (no widget refs).
        menu_items.push_back(MenuItem{
            tr("filemenu.copy_path"), {},
            [clicked_path]() {
                if (!clicked_path.empty()) write_clipboard_text(clicked_path);
            },
            true, false});

        // Download — file source = clicked entry, dest = native Save As
        // dialog. Worker thread does the SFTP read loop; TransferOverlay
        // shows progress. Only enabled when a specific FILE was right-
        // clicked (downloading a directory needs recursion — separate
        // task).
        const std::string download_remote = target_path;
        const bool can_download = has_target && !target_is_dir;
        menu_items.push_back(MenuItem{
            tr("filemenu.download"), {},
            [session, download_remote]() {
                const std::string default_name = leaf_name_(download_remote);
                std::string local = pick_file_save(default_name);
                if (local.empty()) return;  // user cancelled
                TransferState::start_download(session,
                                                download_remote,
                                                std::move(local));
            },
            can_download, false});

        // Upload — picks a local file and writes it into the target
        // directory (or current_path_ on empty-space clicks). Always
        // enabled because there's always a destination directory.
        const std::string upload_dest_dir =
            (has_target && target_is_dir) ? target_path : current_path_;
        menu_items.push_back(MenuItem{
            tr("filemenu.upload"), {},
            [session, upload_dest_dir]() {
                std::string local = pick_file_open();
                if (local.empty()) return;
                std::string remote = upload_dest_dir;
                if (remote.empty() || remote.back() != '/') remote += '/';
                remote += leaf_name_(local);
                TransferState::start_upload(session,
                                              std::move(local),
                                              std::move(remote));
            },
            true, false});

        // Pack-and-transfer — 远端 tar czf - <path> 流式下载到本地 .tar.gz。
        // 文件 / 目录都行 (tar 自动处理),走副 SSH transport 不饿主连接。
        // 默认文件名 = leaf 名 + .tar.gz,用户在 Save As 对话框可改。
        const std::string pack_remote = target_path;
        const bool can_pack = has_target;
        menu_items.push_back(MenuItem{
            tr("filemenu.pack_transfer"), {},
            [session, pack_remote]() {
                const std::string default_name = leaf_name_(pack_remote) + ".tar.gz";
                std::string local = pick_file_save(default_name);
                if (local.empty()) return;
                TransferState::start_pack_download(
                    session, pack_remote, std::move(local));
            },
            can_pack, false});
        menu_items.push_back(MenuItem{{}, {}, {}, true, true});

        // New folder — opens a PromptDialog asking for the name; on
        // confirm runs SFTP mkdir(parent/name, 0755) and clears the
        // parent's cache so the rebuild shows the new entry. Parent =
        // the right-clicked dir if it was a directory, else the
        // currently-displayed dir (current_path_).
        const std::string parent_for_new =
            target_is_dir ? clicked_path : current_path_;
        menu_items.push_back(MenuItem{
            tr("filemenu.new_folder"), {},
            [session, parent_for_new]() {
                PromptDialogState::open(
                    tr("prompt.new_folder.title"),
                    tr("prompt.new_folder.label"),
                    tr("prompt.new_folder.default"),
                    [session, parent_for_new](const std::string& name) {
                        if (name.empty()) {
                            PromptDialogState::set_error(
                                tr("prompt.error.empty_name"));
                            return;
                        }
                        if (name.find('/') != std::string::npos) {
                            PromptDialogState::set_error(
                                tr("prompt.error.bad_name"));
                            return;
                        }
                        if (!session) {
                            PromptDialogState::close();
                            return;
                        }
                        std::string full = parent_for_new;
                        if (full.empty() || full.back() != '/') full += '/';
                        full += name;
                        const bool ok = session->ssh().sftp_mkdir(full, 0755);
                        if (!ok) {
                            PromptDialogState::set_error(
                                tr("prompt.error.mkdir_failed"));
                            return;
                        }
                        // Drop the parent's cached listing so the rebuild
                        // refetches and the new directory shows up.
                        session->file_browser_clear_dir_cache(parent_for_new);
                        PromptDialogState::close();
                    });
            },
            true, false});

        // Rename — opens PromptDialog pre-filled with the current leaf
        // name; on confirm runs sftp_rename(from, parent + "/" + new_name)
        // and clears the parent's cache. Only enabled when a specific
        // entry was right-clicked (rename "current dir from inside it"
        // is fine but confusing UX — leave it for the path bar).
        const std::string rename_from = target_path;
        const bool can_rename = has_target;
        menu_items.push_back(MenuItem{
            tr("filemenu.rename"), {},
            [session, rename_from]() {
                const std::string old_leaf = leaf_name_(rename_from);
                PromptDialogState::open(
                    tr("prompt.rename.title"),
                    tr("prompt.rename.label"),
                    old_leaf,
                    [session, rename_from](const std::string& new_name) {
                        if (new_name.empty()) {
                            PromptDialogState::set_error(
                                tr("prompt.error.empty_name"));
                            return;
                        }
                        if (new_name.find('/') != std::string::npos) {
                            PromptDialogState::set_error(
                                tr("prompt.error.bad_name"));
                            return;
                        }
                        if (!session) {
                            PromptDialogState::close();
                            return;
                        }
                        // Compute parent + the new path. parent is the
                        // substring up to the last slash.
                        std::string parent = "/";
                        const auto slash = rename_from.find_last_of('/');
                        if (slash != std::string::npos && slash > 0) {
                            parent = rename_from.substr(0, slash);
                        }
                        std::string to = parent;
                        if (to.empty() || to.back() != '/') to += '/';
                        to += new_name;
                        const bool ok = session->ssh().sftp_rename(
                            rename_from, to);
                        if (!ok) {
                            PromptDialogState::set_error(
                                tr("prompt.error.rename_failed"));
                            return;
                        }
                        session->file_browser_clear_dir_cache(parent);
                        PromptDialogState::close();
                    });
            },
            can_rename, false});

        // Delete — 单文件 sftp_unlink / 空目录 sftp_rmdir。先弹
        // ConfirmDialog (dangerous=true,确定按钮 Danger 红色),用户点确定
        // 后才真正删。所有 callback capture by value 走 §3.11 / §3.15。
        const std::string del_path = target_path;
        const bool del_is_dir = target_is_dir;
        menu_items.push_back(MenuItem{
            tr("filemenu.delete"), {},
            [session, del_path, del_is_dir]() {
                const std::string leaf = leaf_name_(del_path);
                ConfirmDialogState::open(
                    tr("dialog.delete.title"),
                    tr("dialog.delete.message_prefix") + leaf
                        + tr("dialog.delete.message_suffix"),
                    tr("filemenu.delete"),
                    tr("dialog.cancel"),
                    /*dangerous=*/true,
                    [session, del_path, del_is_dir]() {
                        if (!session) return;
                        const bool ok = del_is_dir
                            ? session->ssh().sftp_rmdir(del_path)
                            : session->ssh().sftp_unlink(del_path);
                        if (!ok) {
                            // 失败提示走单按钮 ConfirmDialog (cancel
                            // label 留空 → 渲染时会走 i18n 默认值,但
                            // 用户其实只能点「确定」消化)。
                            ConfirmDialogState::open(
                                tr("dialog.delete.title"),
                                tr("dialog.delete.failed"),
                                tr("dialog.confirm"),
                                tr("dialog.cancel"),
                                /*dangerous=*/false,
                                []() {});
                            return;
                        }
                        // 清父目录缓存让下次 rebuild refetch。
                        std::string parent = "/";
                        const auto slash = del_path.find_last_of('/');
                        if (slash != std::string::npos && slash > 0) {
                            parent = del_path.substr(0, slash);
                        }
                        session->file_browser_clear_dir_cache(parent);
                    });
            },
            has_target, false});

        // Quick-delete — 递归 rm -rf 通过 run_command。SFTP 没递归 unlink,
        // 走 shell 是最直接的;但**必须** confirm 因为 rm -rf 是炸药级。
        // 路径 single-quote escape 兜底空格 / 特殊字符。
        menu_items.push_back(MenuItem{
            tr("filemenu.quick_delete"), {},
            [session, del_path]() {
                ConfirmDialogState::open(
                    tr("dialog.quick_delete.title"),
                    tr("dialog.quick_delete.message_prefix") + del_path
                        + tr("dialog.quick_delete.message_suffix"),
                    tr("filemenu.quick_delete"),
                    tr("dialog.cancel"),
                    /*dangerous=*/true,
                    [session, del_path]() {
                        if (!session) return;
                        std::string escaped = "'";
                        for (char ch : del_path) {
                            if (ch == '\'') escaped += "'\\''";
                            else escaped += ch;
                        }
                        escaped += "'";
                        // 不关心输出 (rm -rf 静默跑)。
                        (void)session->ssh().run_command("rm -rf " + escaped);
                        std::string parent = "/";
                        const auto slash = del_path.find_last_of('/');
                        if (slash != std::string::npos && slash > 0) {
                            parent = del_path.substr(0, slash);
                        }
                        session->file_browser_clear_dir_cache(parent);
                    });
            },
            has_target, false});
        menu_items.push_back(MenuItem{{}, {}, {}, true, true});

        // Permissions — chmod 对话框 (rwx 9 复选框 + 数字 mode 互绑)。
        // 取目标当前 mode 用 sftp_stat,失败 fallback 0644。
        const std::string perm_path = target_path;
        const bool can_chmod = has_target;
        menu_items.push_back(MenuItem{
            tr("filemenu.permissions"), {},
            [session, perm_path]() {
                if (!session) return;
                unsigned int initial_mode = 0644u;
                if (auto m = session->ssh().sftp_get_mode(perm_path)) {
                    initial_mode = *m;
                }
                PermissionDialogState::open(
                    tr("perm.title"),
                    perm_path,
                    initial_mode,
                    [session, perm_path](unsigned int mode) {
                        if (!session) return;
                        const bool ok = session->ssh().sftp_chmod(perm_path, mode);
                        if (!ok) {
                            PermissionDialogState::set_error(
                                tr("perm.error.failed"));
                            return;
                        }
                        // 清父目录缓存让下次 rebuild 反映新权限。
                        std::string parent = "/";
                        const auto slash = perm_path.find_last_of('/');
                        if (slash != std::string::npos && slash > 0) {
                            parent = perm_path.substr(0, slash);
                        }
                        session->file_browser_clear_dir_cache(parent);
                        PermissionDialogState::close();
                    });
            },
            can_chmod, false});

        // Suppress unused-warning for the variable — once we wire delete /
        // download we'll thread session into those lambdas.
        (void)session;
        (void)target_is_dir;

        ContextMenuState::open(p, std::move(menu_items));
    }

    void paint_list_(jtui::PaintContext& ctx, const auto& c) const {
        const jtui::RectF f = frame();
        const float list_x = f.x + tree_width_() + kSplitterW;
        const float list_w_total = f.x + f.width - list_x - 8.0F;
        const float list_y = f.y + kHeaderH;

        // Column header strip.
        const jtui::RectF hdr{list_x, list_y, list_w_total + 8.0F, kListColHdrH};
        ctx.fill_rect(hdr, c.bg_raised);
        ctx.fill_rect(jtui::RectF{hdr.x, hdr.y + hdr.height - 1.0F,
                                   hdr.width, 1.0F}, c.border);

        const ColLayout cols = compute_cols_(list_x + 8.0F, list_w_total - 8.0F);
        constexpr float kFontSize = 14.5F;
        // 列头排序指示符 — 激活列追加 ▲(升序 U+25B2)/ ▼(降序 U+25BC)
        // 到 label 文本里。draw_text 是 center 对齐,加完整体右移半个箭头宽,
        // 视觉可接受;如果未来要更精确再拆 fill_rect 三角。Permissions 列
        // 不参与排序,永远 plain label。
        using SortCol = Session::FileBrowserSortColumn;
        const SortCol active = (session_ != nullptr)
            ? session_->file_browser_sort_column()
            : SortCol::Name;
        const bool asc = (session_ == nullptr)
            || session_->file_browser_sort_ascending();
        const std::string arrow = asc ? " \xe2\x96\xb2" : " \xe2\x96\xbc";
        auto label = [&](SortCol c, const char* key) {
            std::string s = tr(key);
            if (active == c) s += arrow;
            return s;
        };
        // jtUI 的 draw_text 内部用 DWRITE_PARAGRAPH_ALIGNMENT_CENTER —
        // 文字会在 rect 内**垂直居中**。所以 rect 必须跟 header 对齐
        // (y=hdr.y, height=kListColHdrH),DirectWrite 自己 center,文
        // 字才会真正在 header 中线;之前手动加 padding 把 rect 推下去
        // 反而让文字贴底。这是被 jtUI 的居中默认行为反咬一口。
        ctx.draw_text(
            jtui::RectF{cols.name_x, hdr.y, cols.name_w, kListColHdrH},
            label(SortCol::Name, "files.col_name"), c.text_primary,
            jtui::TextAlignment::Center, kFontSize, /*bold=*/true);
        ctx.draw_text(
            jtui::RectF{cols.size_x, hdr.y, cols.size_w, kListColHdrH},
            label(SortCol::Size, "files.col_size"), c.text_primary,
            jtui::TextAlignment::Center, kFontSize, /*bold=*/true);
        ctx.draw_text(
            jtui::RectF{cols.type_x, hdr.y, cols.type_w, kListColHdrH},
            label(SortCol::Type, "files.col_type"), c.text_primary,
            jtui::TextAlignment::Center, kFontSize, /*bold=*/true);
        ctx.draw_text(
            jtui::RectF{cols.mtime_x, hdr.y, cols.mtime_w, kListColHdrH},
            label(SortCol::Mtime, "files.col_mtime"), c.text_primary,
            jtui::TextAlignment::Center, kFontSize, /*bold=*/true);
        ctx.draw_text(
            jtui::RectF{cols.perm_x, hdr.y, cols.perm_w, kListColHdrH},
            tr("files.col_perm"), c.text_primary,
            jtui::TextAlignment::Center, kFontSize, /*bold=*/true);

        // Body rows.
        const float row_top = list_y + kListColHdrH;
        const float row_bottom = f.y + f.height - 8.0F;
        const std::size_t max_rows = (row_bottom > row_top)
            ? static_cast<std::size_t>((row_bottom - row_top) / kRowH)
            : 0U;

        // Global search 结果模式 — 占据右栏 body,渲染完整路径列表。
        if (view_mode_ == ViewMode::GlobalResults) {
            paint_global_results_(ctx, c, list_x, row_top, list_w_total,
                                     max_rows);
            return;
        }

        if (entries_.empty()) {
            // 异步加载尚未完成 → 显示「加载中…」;cache 已经填且确实
            // 是空目录 → 显示「(空目录)」。Pending bit 是 Session 级
            // 共享状态,worker 跑期间为 true。
            const bool pending = (session_ != nullptr)
                && session_->file_browser_dir_is_pending(current_path_);
            ctx.draw_text(
                jtui::RectF{list_x, list_y + (f.height - kHeaderH) * 0.5F - 10.0F,
                             list_w_total + 8.0F, 20.0F},
                pending ? tr("files.loading") : tr("files.empty"),
                c.text_muted,
                jtui::TextAlignment::Center, 13.0F);
            return;
        }

        const std::vector<std::size_t> visible = visible_indices_();
        if (visible.empty()) {
            ctx.draw_text(
                jtui::RectF{list_x, list_y + (f.height - kHeaderH) * 0.5F - 10.0F,
                             list_w_total + 8.0F, 20.0F},
                tr("files.search.no_match"), c.text_muted,
                jtui::TextAlignment::Center, 13.0F);
            return;
        }
        const std::size_t start = static_cast<std::size_t>(scroll_offset_);
        const std::size_t end = std::min(visible.size(), start + max_rows);
        for (std::size_t vis = start; vis < end; ++vis) {
            const std::size_t i = visible[vis];
            const SftpEntry& e = entries_[i];
            const float ry = row_top + static_cast<float>(vis - start) * kRowH;

            // 选中行高亮 — accent_soft 软填充 + accent 描边,深浅主题
            // 下都明显。row 横跨 list_x → list_x+list_w_total,矩形稍向
            // 左右收一像素避免压住列分隔线。
            if (selected_list_idx_ >= 0
                && static_cast<std::size_t>(selected_list_idx_) == i) {
                const jtui::RectF row_rect{
                    list_x + 1.0F, ry, list_w_total - 2.0F, kRowH - 1.0F};
                ctx.fill_rounded_rect(row_rect, c.accent_soft, 4.0F);
                ctx.stroke_rounded_rect(
                    row_rect,
                    jtui::theme::color_for(jtui::theme::Tone::Accent),
                    4.0F, 1.0F);
            }

            // 优先 Win32 系统图标(跟资源管理器一致),拿不到
            // fallback 自绘 SVG(跨平台兜底)。
            paint_folder_or_file_icon_(ctx, cols.name_x, ry, kRowH,
                                         e.is_directory, e.name);
            ctx.draw_text(
                jtui::RectF{cols.name_x + 22.0F, ry,
                             cols.name_w - 22.0F, kRowH},
                e.name,
                e.is_directory ? c.text_primary : c.text_secondary,
                jtui::TextAlignment::Leading, kFontSize);
            ctx.draw_text(
                jtui::RectF{cols.size_x, ry, cols.size_w, kRowH},
                e.is_directory ? std::string{"-"} : format_size_(e.size),
                c.text_secondary, jtui::TextAlignment::Leading, kFontSize);
            ctx.draw_text(
                jtui::RectF{cols.type_x, ry, cols.type_w, kRowH},
                format_type_(e), c.text_secondary,
                jtui::TextAlignment::Leading, kFontSize);
            ctx.draw_text(
                jtui::RectF{cols.mtime_x, ry, cols.mtime_w, kRowH},
                format_mtime_(e.mtime), c.text_secondary,
                jtui::TextAlignment::Leading, kFontSize);
            ctx.draw_text(
                jtui::RectF{cols.perm_x, ry, cols.perm_w, kRowH},
                format_perm_(e.permissions), c.text_secondary,
                jtui::TextAlignment::Leading, kFontSize);
        }

        // Scrollbar — 10px 宽 + 圆角,跟终端 / tree 滚动条一致;按当前
        // 模式选总行数:GlobalResults → Session 上结果数;Current+filter →
        // visible_indices 数;Normal → entries_.size。
        std::size_t total_rows;
        if (view_mode_ == ViewMode::GlobalResults) {
            total_rows = (session_ != nullptr)
                ? session_->file_browser_global_search().results.size() : 0;
        } else {
            total_rows = visible_indices_().size();
        }
        if (total_rows > max_rows && max_rows > 0) {
            constexpr float kBarThick  = 10.0F;
            constexpr float kBarGap    = 2.0F;
            constexpr float kBarRadius = 5.0F;
            const float sb_track_x = f.x + f.width - kBarThick - kBarGap;
            const float sb_track_y = row_top;
            const float sb_track_h = row_bottom - row_top;
            const jtui::RectF track{sb_track_x, sb_track_y, kBarThick, sb_track_h};
            ctx.fill_rounded_rect(track, c.track, kBarRadius);
            const float thumb_h = std::max(20.0F,
                sb_track_h * (static_cast<float>(max_rows) /
                              static_cast<float>(total_rows)));
            const int max_off_i = static_cast<int>(total_rows - max_rows);
            const float max_off = static_cast<float>(max_off_i);
            const float thumb_y = sb_track_y +
                (sb_track_h - thumb_h) *
                (static_cast<float>(scroll_offset_) / max_off);
            const jtui::RectF thumb{sb_track_x, thumb_y, kBarThick, thumb_h};
            ctx.fill_rounded_rect(thumb, c.text_muted, kBarRadius);
            list_thumb_rect_ = thumb;
            list_track_rect_ = track;
            list_track_h_    = sb_track_h - thumb_h;
            list_max_off_    = max_off_i;
            list_page_step_  = static_cast<int>(max_rows);
        }

        // 列分隔竖线 — 仅画在 header strip 区(到 hdr 底边),不延到 body
        // 行内(避免行内文字被分隔线打断,且跟 Win Explorer 现代版 / VSCode
        // file list 风格一致)。统一灰色 1px,不跟 hover/drag 联动 — 视觉
        // 反馈交给 cursor 双向箭头,paint 静默。
        const float div_top    = list_y;
        const float div_bottom = list_y + kListColHdrH;
        const float div_xs[4] = {cols.size_x, cols.type_x,
                                  cols.mtime_x, cols.perm_x};
        for (int i = 0; i < 4; ++i) {
            ctx.fill_rect(
                jtui::RectF{div_xs[i] - 0.5F, div_top,
                             1.0F, div_bottom - div_top},
                c.divider);
        }
    }

    // ---- Helpers ----------------------------------------------------------

    struct ColLayout {
        float name_x, name_w;
        float size_x, size_w;
        float type_x, type_w;
        float mtime_x, mtime_w;
        float perm_x, perm_w;
    };
    // 成员函数(改自原 static):读 Session 持久化的列宽,首次按比例算一次。
    // 前 4 列 px 由用户拖拽决定;perm(第 5 列)动态吃剩余,Win Explorer 风格。
    ColLayout compute_cols_(float left, float total_w) const {
        ColLayout cl{};
        std::array<float, 4> w {-1.0F, -1.0F, -1.0F, -1.0F};
        if (session_ != nullptr) {
            w = session_->file_browser_col_widths();
        }
        // -1 sentinel:用户未拖拽过 → 按比例初始化(每帧重算 OK,session
        // 写值前没成本)。drag 一开始会把首次默认值写进 session,之后 -1
        // 路径就不再走。
        if (w[0] < 0.0F) {
            w[0] = total_w * 0.36F;
            w[1] = total_w * 0.12F;
            w[2] = total_w * 0.13F;
            w[3] = total_w * 0.24F;
        }
        cl.name_w  = w[0];
        cl.size_w  = w[1];
        cl.type_w  = w[2];
        cl.mtime_w = w[3];
        cl.perm_w  = std::max(80.0F, total_w - w[0] - w[1] - w[2] - w[3]);
        cl.name_x  = left;
        cl.size_x  = cl.name_x + cl.name_w;
        cl.type_x  = cl.size_x + cl.size_w;
        cl.mtime_x = cl.type_x + cl.type_w;
        cl.perm_x  = cl.mtime_x + cl.mtime_w;
        return cl;
    }

    // 列分隔线(0=name|size, 1=size|type, 2=type|mtime, 3=mtime|perm)的 hit-
    // test。命中:cursor 在 list 区 y 范围内 + x 在分隔线 ±4px。tree 区
    // (左 220px)x 不会落到分隔线,自动豁免。
    [[nodiscard]] int hit_test_divider_(jtui::PointF p) const {
        const jtui::RectF f = frame();
        const float list_x = f.x + tree_width_() + kSplitterW;
        const float list_w_total = f.x + f.width - list_x - 8.0F;
        const float list_y = f.y + kHeaderH;
        const float list_bottom = f.y + f.height - 8.0F;
        if (p.y < list_y || p.y > list_bottom) return -1;

        const ColLayout cols = compute_cols_(list_x + 8.0F, list_w_total - 8.0F);
        const float xs[4] = {cols.size_x, cols.type_x,
                              cols.mtime_x, cols.perm_x};
        constexpr float kTolerance = 4.0F;
        for (int i = 0; i < 4; ++i) {
            if (p.x >= xs[i] - kTolerance && p.x <= xs[i] + kTolerance) {
                return i;
            }
        }
        return -1;
    }

    // 搜索框当前文本(小写)。空串 = 无过滤。
    [[nodiscard]] std::string current_query_lower_() const {
        if (search_input_ == nullptr) return {};
        std::string q = search_input_->text();
        for (auto& ch : q) {
            if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
        }
        return q;
    }

    // 当前 entries_ 在当前 query 下的可见下标列表。Global 模式或空 query
    // → 全量。".." 永远保留(用户随时能回上一级,不该被过滤掉)。
    [[nodiscard]] std::vector<std::size_t> visible_indices_() const {
        std::vector<std::size_t> out;
        out.reserve(entries_.size());
        const std::string q = current_query_lower_();
        if (q.empty() || search_scope_ == SearchScope::Global) {
            for (std::size_t i = 0; i < entries_.size(); ++i) out.push_back(i);
            return out;
        }
        for (std::size_t i = 0; i < entries_.size(); ++i) {
            const std::string& name = entries_[i].name;
            if (name == "..") { out.push_back(i); continue; }
            bool match = false;
            for (std::size_t s = 0; s + q.size() <= name.size(); ++s) {
                bool eq = true;
                for (std::size_t k = 0; k < q.size(); ++k) {
                    char c = name[s + k];
                    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
                    if (c != q[k]) { eq = false; break; }
                }
                if (eq) { match = true; break; }
            }
            if (match) out.push_back(i);
        }
        return out;
    }

    // 单引号 shell-escape — find 拼路径 / 模式时防空格 / 引号注入。
    static std::string sh_quote_(std::string_view s) {
        std::string out;
        out.reserve(s.size() + 2);
        out.push_back('\'');
        for (char c : s) {
            if (c == '\'') out.append("'\\''");
            else           out.push_back(c);
        }
        out.push_back('\'');
        return out;
    }

    // 远端 find — current_path_ 起点,search_input_ 文本当子串。worker
    // 在独立 std::thread 跑 SshSession::exec_command_streaming(不能用
    // run_command:它有 500ms 空闲超时,find 从 / 走深子树时容易刚开始
    // 几秒没匹配就被误判完成,导致根目录搜索"空结果"。这里用
    // exec_command_streaming 真等到 channel EOF / wall-clock 超时,
    // stdout 全程 append 到本地 buffer,完成后按行切结果)。
    void kick_global_search_() {
        LOG_INFO(std::string{"FB.global_search: kick entered"}
                 + " session=" + (session_ ? "Y" : "N")
                 + " search_input=" + (search_input_ ? "Y" : "N")
                 + " current_path=[" + current_path_ + "]"
                 + " query=[" + (search_input_ ? search_input_->text() : "")
                 + "]");
        if (session_ == nullptr || search_input_ == nullptr) return;
        const std::string q = search_input_->text();
        if (q.empty()) return;
        const std::string start = current_path_.empty() ? "/" : current_path_;

        Session::FileBrowserGlobalSearch ph;
        ph.query = q;
        ph.start_path = start;
        ph.pending = true;
        session_->set_file_browser_global_search(ph);
        view_mode_ = ViewMode::GlobalResults;
        scroll_offset_ = 0;
        mark_dirty(jtui::DirtyFlags::Paint);

        auto session_copy = session_;
        constexpr std::size_t kMaxResults = 200;
        constexpr int kTimeoutSec = 60;  // 大文件系统 find / 可能需要几十秒
        std::thread([session_copy, q, start, kMaxResults]() {
            // -print 显式指定 — 某些 shell / find 配置下默认动作不一定打印,
            // 显式 -print 让输出行为确定。
            std::string cmd = "find ";
            cmd += sh_quote_(start);
            cmd += " -iname ";
            cmd += sh_quote_(std::string{"*"} + q + "*");
            cmd += " -print 2>/dev/null | head -";
            cmd += std::to_string(kMaxResults);

            LOG_INFO(std::string{"FB.global_search: kick cmd=["} + cmd + "]");

            std::string raw;
            SshSession::ExecResult er;
            try {
                er = session_copy->ssh().exec_command_streaming(
                    cmd, /*stdin_data=*/{},
                    [&raw](std::string_view chunk) {
                        raw.append(chunk);
                    },
                    /*on_stderr=*/{},
                    kTimeoutSec,
                    /*should_cancel=*/{});
            } catch (...) {
                raw.clear();
            }

            LOG_INFO(std::string{"FB.global_search: exec returned"}
                     + " started=" + (er.started ? "Y" : "N")
                     + " exit=" + std::to_string(er.exit_code)
                     + " timed_out=" + (er.timed_out ? "Y" : "N")
                     + " err=[" + er.error + "]"
                     + " raw_bytes=" + std::to_string(raw.size()));
            if (!raw.empty() && raw.size() < 512) {
                LOG_INFO(std::string{"FB.global_search: raw=["} + raw + "]");
            }

            Session::FileBrowserGlobalSearch done;
            done.query = q;
            done.start_path = start;
            done.pending = false;
            done.results.reserve(kMaxResults);
            std::size_t pos = 0;
            while (pos < raw.size() && done.results.size() < kMaxResults) {
                std::size_t nl = raw.find('\n', pos);
                if (nl == std::string::npos) nl = raw.size();
                std::string line = raw.substr(pos, nl - pos);
                while (!line.empty() && (line.back() == '\r'
                       || line.back() == ' ')) line.pop_back();
                if (!line.empty()) done.results.push_back(std::move(line));
                pos = nl + 1;
            }
            done.truncated = (done.results.size() >= kMaxResults);
            LOG_INFO(std::string{"FB.global_search: parsed results="}
                     + std::to_string(done.results.size()));
            session_copy->set_file_browser_global_search(std::move(done));
        }).detach();
    }

    // 渲染全局搜索结果列表(单列完整路径)。
    void paint_global_results_(jtui::PaintContext& ctx, const auto& c,
                                  float list_x, float row_top,
                                  float list_w_total,
                                  std::size_t max_rows) const {
        const Session::FileBrowserGlobalSearch s = (session_ != nullptr)
            ? session_->file_browser_global_search()
            : Session::FileBrowserGlobalSearch{};

        const float info_y = row_top;
        const float info_h = 22.0F;
        std::string info;
        if (s.pending) {
            info = tr("files.search.global_running");
        } else if (s.results.empty()) {
            info = tr("files.search.global_empty");
        } else {
            info = tr("files.search.global_hits");
            for (std::size_t p = 0; (p = info.find("{n}", p)) != std::string::npos; ) {
                info.replace(p, 3, std::to_string(s.results.size()));
            }
            for (std::size_t p = 0; (p = info.find("{q}", p)) != std::string::npos; ) {
                info.replace(p, 3, s.query);
            }
            if (s.truncated) info += " " + tr("files.search.global_truncated");
        }
        ctx.draw_text(
            jtui::RectF{list_x + 8.0F, info_y, list_w_total - 16.0F, info_h},
            info, c.text_secondary, jtui::TextAlignment::Leading, 12.5F);

        const float body_top = info_y + info_h + 2.0F;
        const std::size_t start = static_cast<std::size_t>(scroll_offset_);
        const std::size_t end = std::min(s.results.size(), start + max_rows);
        for (std::size_t i = start; i < end; ++i) {
            const std::string& path = s.results[i];
            const float ry = body_top + static_cast<float>(i - start) * kRowH;
            ctx.draw_text(
                jtui::RectF{list_x + 12.0F, ry,
                             list_w_total - 16.0F, kRowH},
                path, c.text_primary,
                jtui::TextAlignment::Leading, 13.0F);
        }
    }

    // 点击全局搜索结果某行 → 拆父目录 + 文件名,navigate 到父目录,
    // 记 pending_select_leaf_ 等 entries_ 加载完后定位 + 切回 Normal。
    void handle_global_result_click_(const std::string& full_path) {
        if (full_path.empty()) return;
        const auto slash = full_path.find_last_of('/');
        std::string parent;
        std::string leaf;
        if (slash == std::string::npos) {
            parent = "/";
            leaf = full_path;
        } else if (slash == 0) {
            parent = "/";
            leaf = full_path.substr(1);
        } else {
            parent = full_path.substr(0, slash);
            leaf = full_path.substr(slash + 1);
        }
        view_mode_ = ViewMode::Normal;
        if (session_ != nullptr) {
            session_->set_file_browser_global_search({});
        }
        if (search_input_ != nullptr) search_input_->set_text("");
        navigate_to_absolute_(parent);
        pending_select_leaf_ = std::move(leaf);
    }

    // tick 检查:有 pending leaf 且 entries_ 已加载 → 找到 leaf 行 select +
    // 滚到可见;不论命中与否,处理过就 clear 防止下次重复触发。
    void try_apply_pending_select_leaf_() {
        if (pending_select_leaf_.empty()) return;
        if (entries_.empty()) return;
        for (std::size_t i = 0; i < entries_.size(); ++i) {
            if (entries_[i].name == pending_select_leaf_) {
                selected_list_idx_ = static_cast<int>(i);
                if (session_ != nullptr) {
                    session_->set_file_browser_selected_idx(selected_list_idx_);
                }
                make_list_idx_visible_(selected_list_idx_);
                mark_dirty(jtui::DirtyFlags::Paint);
                break;
            }
        }
        pending_select_leaf_.clear();
    }

    // 按"首字母跳转"路由 — 按 active_panel_ 决定打 list 还是 tree。
    bool handle_type_to_jump_(char ch_lower) {
        if (active_panel_ == ActivePanel::Tree) {
            return handle_type_to_jump_tree_(ch_lower);
        }
        return handle_type_to_jump_list_(ch_lower);
    }

    // Tree 面板版本 — 在 build_tree_items_() 出的可见节点里找首匹配。
    // 重复按同字母 = 从上次命中之后继续找下一条同首字母节点。命中后写
    // tree_jump_path_,paint 用次级高亮色画;按 Enter 才真 navigate_to_。
    bool handle_type_to_jump_tree_(char ch_lower) {
        const auto items = build_tree_items_();
        if (items.empty()) return false;

        const auto now = std::chrono::steady_clock::now();
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            now - jump_last_time_).count();
        const bool fresh = (elapsed > kJumpTimeoutMs) || jump_prefix_.empty();
        const bool same_single_letter_repeat =
            (!fresh && jump_prefix_.size() == 1 && jump_prefix_[0] == ch_lower);
        if (fresh) {
            jump_prefix_.assign(1, ch_lower);
        } else if (!same_single_letter_repeat) {
            jump_prefix_.push_back(ch_lower);
        }
        jump_last_time_ = now;

        const auto starts_with_ci = [&](const std::string& name) {
            if (name.size() < jump_prefix_.size()) return false;
            for (std::size_t i = 0; i < jump_prefix_.size(); ++i) {
                char c = name[i];
                if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
                if (c != jump_prefix_[i]) return false;
            }
            return true;
        };

        // 找 anchor — 上次命中条目在当前 items 列表里的位置。
        int anchor = -1;
        if (same_single_letter_repeat && !tree_jump_path_.empty()) {
            for (std::size_t k = 0; k < items.size(); ++k) {
                if (items[k].path == tree_jump_path_) {
                    anchor = static_cast<int>(k);
                    break;
                }
            }
        }
        const int n = static_cast<int>(items.size());
        const int start = (anchor >= 0) ? ((anchor + 1) % n) : 0;
        int hit = -1;
        for (int step = 0; step < n; ++step) {
            const int i = (start + step) % n;
            // 根节点 display_name 可能是 "/" — 也按字母规则匹配("/" 不会
            // match 字母),自然跳过;无需特殊跳过。
            if (starts_with_ci(items[i].display_name)) { hit = i; break; }
        }
        if (hit < 0) return false;

        tree_jump_path_ = items[hit].path;
        make_tree_idx_visible_(hit);
        mark_dirty(jtui::DirtyFlags::Paint);
        return true;
    }

    // 把第 idx 个 tree item 滚到 viewport 内 — 跟 list 同款上下钳位。
    void make_tree_idx_visible_(int idx) {
        if (idx < 0) return;
        const jtui::RectF f = frame();
        const float row_top = f.y + kHeaderH + kListPadTop;
        const float row_bottom = f.y + f.height - 8.0F;
        const int rows = (row_bottom > row_top)
            ? static_cast<int>((row_bottom - row_top) / kRowH) : 0;
        if (rows <= 0) return;
        if (idx < tree_scroll_offset_) {
            tree_scroll_offset_ = idx;
        } else if (idx >= tree_scroll_offset_ + rows) {
            tree_scroll_offset_ = idx - rows + 1;
        }
        clamp_tree_scroll_();
        if (session_ != nullptr) {
            session_->set_file_browser_tree_scroll_offset(tree_scroll_offset_);
        }
    }

    // 按"首字母跳转"行为 — 同 P1,但在 visible_indices_ 内查找。
    bool handle_type_to_jump_list_(char ch_lower) {
        const auto now = std::chrono::steady_clock::now();
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            now - jump_last_time_).count();
        const bool fresh = (elapsed > kJumpTimeoutMs) || jump_prefix_.empty();
        const bool same_single_letter_repeat =
            (!fresh && jump_prefix_.size() == 1 && jump_prefix_[0] == ch_lower);

        if (fresh) {
            jump_prefix_.assign(1, ch_lower);
            jump_anchor_idx_ = -1;
        } else if (same_single_letter_repeat) {
            // 保持 prefix,从 anchor +1 继续
        } else {
            jump_prefix_.push_back(ch_lower);
            jump_anchor_idx_ = -1;
        }
        jump_last_time_ = now;

        const auto starts_with_ci = [&](const std::string& name) {
            if (name.size() < jump_prefix_.size()) return false;
            for (std::size_t i = 0; i < jump_prefix_.size(); ++i) {
                char c = name[i];
                if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
                if (c != jump_prefix_[i]) return false;
            }
            return true;
        };

        const std::vector<std::size_t> visible = visible_indices_();
        const int n = static_cast<int>(visible.size());
        if (n == 0) return false;
        int anchor_vis = -1;
        for (int k = 0; k < n; ++k) {
            if (static_cast<int>(visible[k]) == jump_anchor_idx_) {
                anchor_vis = k;
                break;
            }
        }
        const int start = (same_single_letter_repeat && anchor_vis >= 0)
            ? ((anchor_vis + 1) % n)
            : 0;
        int hit = -1;
        for (int step = 0; step < n; ++step) {
            const int k = (start + step) % n;
            const int i = static_cast<int>(visible[k]);
            if (entries_[i].name == "..") continue;
            if (starts_with_ci(entries_[i].name)) { hit = i; break; }
        }
        if (hit < 0) return false;

        selected_list_idx_ = hit;
        jump_anchor_idx_ = hit;
        if (session_ != nullptr) {
            session_->set_file_browser_selected_idx(selected_list_idx_);
        }
        make_list_idx_visible_(hit);
        mark_dirty(jtui::DirtyFlags::Paint);
        return true;
    }

    // 把 entries_ 中 idx 行滚到 viewport 内 — 经 visible_indices_ 翻译为
    // 当前 vis_idx;filter 过滤掉 idx 时不动 scroll。
    void make_list_idx_visible_(int idx) {
        if (idx < 0) return;
        const std::vector<std::size_t> visible = visible_indices_();
        int vis_idx = -1;
        for (std::size_t k = 0; k < visible.size(); ++k) {
            if (static_cast<int>(visible[k]) == idx) {
                vis_idx = static_cast<int>(k);
                break;
            }
        }
        if (vis_idx < 0) return;
        const jtui::RectF f = frame();
        const float row_top = f.y + kHeaderH + kListColHdrH;
        const float row_bottom = f.y + f.height - 8.0F;
        const int rows = (row_bottom > row_top)
            ? static_cast<int>((row_bottom - row_top) / kRowH) : 0;
        if (rows <= 0) return;
        if (vis_idx < scroll_offset_) {
            scroll_offset_ = vis_idx;
        } else if (vis_idx >= scroll_offset_ + rows) {
            scroll_offset_ = vis_idx - rows + 1;
        }
        clamp_scroll_();
        if (session_ != nullptr) {
            session_->set_file_browser_scroll_offset(scroll_offset_);
        }
    }

    void clamp_scroll_() {
        std::size_t total = 0;
        if (view_mode_ == ViewMode::GlobalResults) {
            total = (session_ != nullptr)
                ? session_->file_browser_global_search().results.size() : 0;
        } else {
            total = visible_indices_().size();
        }
        if (total == 0) {
            scroll_offset_ = 0;
            return;
        }
        const jtui::RectF f = frame();
        const float row_top = f.y + kHeaderH + kListColHdrH;
        const float row_bottom = f.y + f.height - 8.0F;
        const std::size_t max_rows = (row_bottom > row_top)
            ? static_cast<std::size_t>((row_bottom - row_top) / kRowH)
            : 0U;
        const int max_off = (total > max_rows)
            ? static_cast<int>(total - max_rows) : 0;
        if (scroll_offset_ > max_off) scroll_offset_ = max_off;
        if (scroll_offset_ < 0) scroll_offset_ = 0;
    }

    void clamp_tree_scroll_() {
        const auto items = build_tree_items_();
        if (items.empty()) {
            tree_scroll_offset_ = 0;
            return;
        }
        const jtui::RectF f = frame();
        const float row_top = f.y + kHeaderH + kListPadTop;
        const float row_bottom = f.y + f.height - 8.0F;
        const std::size_t max_rows = (row_bottom > row_top)
            ? static_cast<std::size_t>((row_bottom - row_top) / kRowH)
            : 0U;
        const int max_off = (items.size() > max_rows)
            ? static_cast<int>(items.size() - max_rows) : 0;
        if (tree_scroll_offset_ > max_off) tree_scroll_offset_ = max_off;
        if (tree_scroll_offset_ < 0) tree_scroll_offset_ = 0;
    }

    // SVG 风格 icon — 用 jtUI 的 fill_rounded_rect / fill_polygon 几何
    // 拼出来。row_y 是 row 顶部 y,icon 在行内垂直居中。
    // 文件类型分组 — 决定文件图标的颜色 + 中心装饰。按扩展名小写比对,
    // 跟 VSCode 文件浏览器同款做法:外形统一(矩形 + 折角),
    // 用色 + 小标记区分类型,既清晰又不需要画 8 套不同 SVG path。
    enum class FileKind {
        Archive,    // 紫 + 拉链   zip/rar/7z/tar/gz/bz2/xz/zst
        Image,      // 橙 + 小山   jpg/png/gif/bmp/webp/svg/ico/tiff/heic
        Video,      // 红 + 三角   mp4/avi/mkv/mov/webm/flv/wmv/m4v
        Audio,      // 青 + 音符   mp3/wav/flac/aac/ogg/m4a/wma/opus
        Code,       // 蓝绿+ <>    py/js/ts/cpp/c/h/hpp/go/rs/java/cs/rb/php/sh/bash
        Document,   // 蓝 + 横线   pdf/docx/doc/xlsx/xls/pptx/ppt/odt
        Config,     // 暖黄+ {}    json/yaml/yml/toml/ini/conf/cfg/xml/env
        Text,       // 灰 + 横线   txt/md/log/readme/license
        Default,    // 灰 + 横线   未知扩展名
    };

    // 文件名 → 小写扩展名(不含点)。空字符串 = 无扩展名。format_type_ 和
    // file_kind_from_name 共用 — 之前两份重复,统一在此。
    [[nodiscard]] static std::string ext_lc_from_name(const std::string& name) {
        const auto dot = name.find_last_of('.');
        if (dot == std::string::npos || dot == 0 || dot + 1 == name.size()) {
            return {};
        }
        std::string ext = name.substr(dot + 1);
        for (auto& ch : ext) {
            if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch + 32);
        }
        return ext;
    }

    [[nodiscard]] static FileKind file_kind_from_name(const std::string& name) {
        const std::string ext = ext_lc_from_name(name);
        if (ext.empty()) return FileKind::Default;
        // hot-path 用 if-else 链 — 单一函数 + 拼写 ext 字面量,编译器内联效果
        // 跟 unordered_map 接近,且无堆分配 / 无 first-call 初始化代价。
        if (ext == "zip" || ext == "rar" || ext == "7z" || ext == "tar"
            || ext == "gz" || ext == "tgz" || ext == "bz2" || ext == "xz"
            || ext == "zst") return FileKind::Archive;
        if (ext == "jpg" || ext == "jpeg" || ext == "png" || ext == "gif"
            || ext == "bmp" || ext == "webp" || ext == "svg" || ext == "ico"
            || ext == "tiff" || ext == "tif" || ext == "heic"
            || ext == "avif") return FileKind::Image;
        if (ext == "mp4" || ext == "avi" || ext == "mkv" || ext == "mov"
            || ext == "webm" || ext == "flv" || ext == "wmv"
            || ext == "m4v") return FileKind::Video;
        if (ext == "mp3" || ext == "wav" || ext == "flac" || ext == "aac"
            || ext == "ogg" || ext == "m4a" || ext == "wma"
            || ext == "opus") return FileKind::Audio;
        if (ext == "py" || ext == "js" || ext == "ts" || ext == "tsx"
            || ext == "jsx" || ext == "cpp" || ext == "cc" || ext == "cxx"
            || ext == "c" || ext == "h" || ext == "hpp" || ext == "hxx"
            || ext == "go" || ext == "rs" || ext == "java" || ext == "kt"
            || ext == "cs" || ext == "rb" || ext == "php" || ext == "swift"
            || ext == "scala" || ext == "lua" || ext == "pl" || ext == "sh"
            || ext == "bash" || ext == "zsh" || ext == "fish" || ext == "ps1"
            || ext == "bat" || ext == "cmd" || ext == "sql" || ext == "html"
            || ext == "css" || ext == "scss" || ext == "less"
            || ext == "vue") return FileKind::Code;
        if (ext == "pdf" || ext == "docx" || ext == "doc" || ext == "xlsx"
            || ext == "xls" || ext == "pptx" || ext == "ppt" || ext == "odt"
            || ext == "ods" || ext == "odp" || ext == "rtf"
            || ext == "epub") return FileKind::Document;
        if (ext == "json" || ext == "yaml" || ext == "yml" || ext == "toml"
            || ext == "ini" || ext == "conf" || ext == "cfg" || ext == "xml"
            || ext == "env" || ext == "properties"
            || ext == "lock") return FileKind::Config;
        if (ext == "txt" || ext == "md" || ext == "log" || ext == "readme"
            || ext == "license" || ext == "csv" || ext == "tsv") {
            return FileKind::Text;
        }
        return FileKind::Default;
    }

    // 优先用 Win32 系统图标(SHGetFileInfoW + USEFILEATTRIBUTES,跟 Windows
    // 资源管理器同款体验:用户系统装的关联程序什么图标这里
    // 就显示什么)。拿不到 / 非 Win32 平台 fallback 到自绘 SVG。系统图标
    // 16×16,在 row_h 内 y 居中。
    static void paint_folder_or_file_icon_(
            jtui::PaintContext& ctx, float x, float ry, float row_h,
            bool is_directory, const std::string& name) {
        if (is_directory) {
            if (const auto* pb = native_folder_icon()) {
                const float iy = ry + (row_h - 16.0F) * 0.5F;
                ctx.draw_texture(
                    jtui::RectF{x, iy, 16.0F, 16.0F}, *pb);
                return;
            }
            paint_folder_icon_(ctx, x, ry, row_h);
            return;
        }
        if (native_file_icons_available()) {
            if (const auto* pb =
                    native_file_icon_for_ext(ext_lc_from_name(name))) {
                const float iy = ry + (row_h - 16.0F) * 0.5F;
                ctx.draw_texture(
                    jtui::RectF{x, iy, 16.0F, 16.0F}, *pb);
                return;
            }
            // SHGetFileInfo 失败极端路径:仍 fallback 自绘,UI 不留空白。
        }
        paint_file_icon_(ctx, x, ry, row_h, file_kind_from_name(name));
    }

    // 经典系统文件夹色:暖黄 (#F4C842) — 跟 Windows / macOS / GNOME 默认
    // 文件夹观感对齐,不再用主题 accent 绿。selected 行的视觉高亮已经在
    // row_rect 层面有 accent_soft 填充,文件夹图标颜色保持类型语义即可。
    static void paint_folder_icon_(jtui::PaintContext& ctx,
                                     float x, float row_y, float row_h) {
        constexpr jtui::Color kFolder{0.957F, 0.784F, 0.259F, 1.0F};  // #F4C842
        const float cy = row_y + (row_h - 14.0F) * 0.5F;
        // tab (左 1/3 凸起)
        ctx.fill_rounded_rect(
            jtui::RectF{x + 1.0F, cy + 1.0F, 7.0F, 4.0F}, kFolder, 1.5F);
        // body (主体)
        ctx.fill_rounded_rect(
            jtui::RectF{x + 0.0F, cy + 3.0F, 16.0F, 11.0F}, kFolder, 2.0F);
        // 顶部一道更深的横线模拟翻盖效果
        jtui::Color shadow = kFolder;
        shadow.r *= 0.78F; shadow.g *= 0.78F; shadow.b *= 0.78F;
        ctx.fill_rect(
            jtui::RectF{x + 0.0F, cy + 5.0F, 16.0F, 1.0F}, shadow);
    }

    // 文件图标:统一矩形 + 折角形状,颜色 + 中心装饰按 FileKind 切换。
    // 默认/Text/Document 走原有"3 道横线"模拟文字;其它类型有 kind-specific
    // 装饰(拉链/小山/三角/音符/&lt;&gt;/{}),配色直观告诉用户类型。
    static void paint_file_icon_(jtui::PaintContext& ctx,
                                   float x, float row_y, float row_h,
                                   FileKind kind) {
        // 颜色查表 — RGBA float。fold = body × 0.7 偏深当折角阴影。
        struct Palette { jtui::Color body; jtui::Color accent; };
        Palette p;
        switch (kind) {
        case FileKind::Archive:
            p = { {0.773F, 0.498F, 0.878F, 1.0F},  // #C57FE0 紫
                  {0.541F, 0.349F, 0.616F, 1.0F} }; break;
        case FileKind::Image:
            p = { {0.878F, 0.498F, 0.314F, 1.0F},  // #E07F50 橙
                  {0.616F, 0.349F, 0.220F, 1.0F} }; break;
        case FileKind::Video:
            p = { {0.878F, 0.314F, 0.314F, 1.0F},  // #E05050 红
                  {0.616F, 0.220F, 0.220F, 1.0F} }; break;
        case FileKind::Audio:
            p = { {0.314F, 0.753F, 0.878F, 1.0F},  // #50C0E0 青
                  {0.220F, 0.527F, 0.616F, 1.0F} }; break;
        case FileKind::Code:
            p = { {0.314F, 0.753F, 0.502F, 1.0F},  // #50C080 蓝绿
                  {0.220F, 0.527F, 0.351F, 1.0F} }; break;
        case FileKind::Document:
            p = { {0.314F, 0.439F, 0.878F, 1.0F},  // #5070E0 蓝
                  {0.220F, 0.307F, 0.616F, 1.0F} }; break;
        case FileKind::Config:
            p = { {0.878F, 0.690F, 0.314F, 1.0F},  // #E0B050 暖黄
                  {0.616F, 0.482F, 0.220F, 1.0F} }; break;
        case FileKind::Text:
        case FileKind::Default:
        default:
            p = { {0.565F, 0.565F, 0.565F, 1.0F},  // #909090 中灰
                  {0.396F, 0.396F, 0.396F, 1.0F} }; break;
        }

        const float cy = row_y + (row_h - 14.0F) * 0.5F;
        // 主体矩形 (留出右上角 4×4 给折角)
        ctx.fill_rounded_rect(
            jtui::RectF{x + 1.0F, cy + 0.0F, 11.0F, 14.0F}, p.body, 1.5F);
        // 右上折角:三角形 (x+8, cy) → (x+12, cy+4) → (x+8, cy+4) 用更深色
        std::vector<jtui::PointF> fold_tri{
            jtui::PointF{x + 8.0F, cy + 0.0F},
            jtui::PointF{x + 12.0F, cy + 4.0F},
            jtui::PointF{x + 8.0F, cy + 4.0F},
        };
        ctx.fill_polygon(fold_tri, p.accent);

        // 中心装饰 — kind-specific。坐标都在主体矩形 (x+1..x+12, cy..cy+14)
        // 内部,用白色 alpha 0.85 让它在彩色底上读得清。
        const jtui::Color mark{1.0F, 1.0F, 1.0F, 0.85F};
        switch (kind) {
        case FileKind::Archive: {
            // 拉链:中线 + 两侧短齿
            ctx.fill_rect(jtui::RectF{x + 6.0F, cy + 5.5F, 1.0F, 7.0F}, mark);
            for (int i = 0; i < 3; ++i) {
                const float yy = cy + 6.5F + static_cast<float>(i) * 2.0F;
                ctx.fill_rect(jtui::RectF{x + 4.5F, yy, 1.5F, 0.8F}, mark);
                ctx.fill_rect(jtui::RectF{x + 7.0F, yy, 1.5F, 0.8F}, mark);
            }
            break;
        }
        case FileKind::Image: {
            // 小山(三角)+ 太阳(圆点)
            std::vector<jtui::PointF> mountain{
                jtui::PointF{x + 3.0F,  cy + 12.0F},
                jtui::PointF{x + 6.5F,  cy + 8.0F},
                jtui::PointF{x + 10.0F, cy + 12.0F},
            };
            ctx.fill_polygon(mountain, mark);
            ctx.fill_ellipse(jtui::RectF{x + 8.5F, cy + 6.0F, 2.0F, 2.0F}, mark);
            break;
        }
        case FileKind::Video: {
            // 三角播放图标
            std::vector<jtui::PointF> play{
                jtui::PointF{x + 4.5F,  cy + 6.5F},
                jtui::PointF{x + 4.5F,  cy + 12.0F},
                jtui::PointF{x + 9.5F,  cy + 9.25F},
            };
            ctx.fill_polygon(play, mark);
            break;
        }
        case FileKind::Audio: {
            // 音符:杆 + 圆点
            ctx.fill_rect(jtui::RectF{x + 8.0F, cy + 6.0F, 1.0F, 5.5F}, mark);
            ctx.fill_ellipse(
                jtui::RectF{x + 5.5F, cy + 10.0F, 3.5F, 2.5F}, mark);
            break;
        }
        case FileKind::Code: {
            // < > 符号 — 两条 V 形细线
            ctx.line(jtui::PointF{x + 5.5F, cy + 7.5F},
                      jtui::PointF{x + 4.0F, cy + 9.5F}, mark, 1.0F);
            ctx.line(jtui::PointF{x + 4.0F, cy + 9.5F},
                      jtui::PointF{x + 5.5F, cy + 11.5F}, mark, 1.0F);
            ctx.line(jtui::PointF{x + 8.0F, cy + 7.5F},
                      jtui::PointF{x + 9.5F, cy + 9.5F}, mark, 1.0F);
            ctx.line(jtui::PointF{x + 9.5F, cy + 9.5F},
                      jtui::PointF{x + 8.0F, cy + 11.5F}, mark, 1.0F);
            break;
        }
        case FileKind::Config: {
            // { } 大括号 — 四道短线模拟
            ctx.fill_rect(jtui::RectF{x + 4.0F, cy + 7.0F, 1.5F, 1.0F}, mark);
            ctx.fill_rect(jtui::RectF{x + 3.5F, cy + 8.0F, 1.0F, 3.0F}, mark);
            ctx.fill_rect(jtui::RectF{x + 4.0F, cy + 11.0F, 1.5F, 1.0F}, mark);
            ctx.fill_rect(jtui::RectF{x + 8.5F, cy + 7.0F, 1.5F, 1.0F}, mark);
            ctx.fill_rect(jtui::RectF{x + 9.5F, cy + 8.0F, 1.0F, 3.0F}, mark);
            ctx.fill_rect(jtui::RectF{x + 8.5F, cy + 11.0F, 1.5F, 1.0F}, mark);
            break;
        }
        case FileKind::Document:
        case FileKind::Text:
        case FileKind::Default:
        default: {
            // 3 道短横线模拟文字行(原 paint_file_icon_ 默认装饰)
            jtui::Color line_c = mark;
            line_c.a = 0.65F;
            ctx.fill_rect(jtui::RectF{x + 3.0F, cy + 7.0F, 6.5F, 1.0F}, line_c);
            ctx.fill_rect(jtui::RectF{x + 3.0F, cy + 9.5F, 6.5F, 1.0F}, line_c);
            ctx.fill_rect(jtui::RectF{x + 3.0F, cy + 12.0F, 4.5F, 1.0F}, line_c);
            break;
        }
        }
    }

    static std::string join_path_(const std::string& base, const std::string& leaf) {
        if (base.empty()) return "/" + leaf;
        if (base.back() == '/') return base + leaf;
        return base + "/" + leaf;
    }

    static std::string leaf_name_(const std::string& path) {
        // Split on both POSIX `/` AND Windows `\` so a Win32 file picker
        // returning "F:\\jtznh\\foo.zip" gives leaf "foo.zip" — not the
        // entire path mistaken for the leaf and uploaded under a literal
        // backslashed name.
        const auto slash = path.find_last_of("/\\");
        if (slash == std::string::npos) return path;
        return path.substr(slash + 1);
    }

    static std::string leaf_name_or_root_(const std::string& path) {
        const std::string leaf = leaf_name_(path);
        return leaf.empty() ? std::string{"/"} : leaf;
    }

    static std::string format_size_(std::uint64_t bytes) {
        char buf[32];
        if (bytes >= 1024ULL * 1024ULL * 1024ULL) {
            std::snprintf(buf, sizeof(buf), "%.1f GB",
                          static_cast<double>(bytes) / (1024.0 * 1024.0 * 1024.0));
        } else if (bytes >= 1024ULL * 1024ULL) {
            std::snprintf(buf, sizeof(buf), "%.1f MB",
                          static_cast<double>(bytes) / (1024.0 * 1024.0));
        } else if (bytes >= 1024ULL) {
            std::snprintf(buf, sizeof(buf), "%.0f KB",
                          static_cast<double>(bytes) / 1024.0);
        } else {
            std::snprintf(buf, sizeof(buf), "%llu B",
                          static_cast<unsigned long long>(bytes));
        }
        return buf;
    }

    static std::string format_mtime_(std::uint64_t secs) {
        if (secs == 0) return "-";
        const std::time_t t = static_cast<std::time_t>(secs);
        std::tm tm{};
#if defined(_WIN32)
        localtime_s(&tm, &t);
#else
        if (auto* p = std::localtime(&t)) tm = *p;
#endif
        char buf[24];
        std::strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M", &tm);
        return buf;
    }

    // POSIX mode bits → "rwxr-xr-x" style. Only the lower 9 bits matter; we
    // ignore setuid/setgid/sticky for now.
    static std::string format_perm_(std::uint32_t mode) {
        if (mode == 0) return "-";
        char buf[10] = {0};
        const char* s = "rwxrwxrwx";
        for (int i = 0; i < 9; ++i) {
            const std::uint32_t bit = 1u << (8 - i);
            buf[i] = (mode & bit) ? s[i] : '-';
        }
        buf[9] = 0;
        return buf;
    }

    static std::string format_type_(const SftpEntry& e) {
        if (e.is_directory) return tr("files.type_dir");
        const std::string ext = ext_lc_from_name(e.name);
        return ext.empty() ? std::string{tr("files.type_file")} : ext;
    }

    // 落点是否在右栏 list body 内(toolbar / 列头 / tree 都不算)。kHeaderH
    // 是 toolbar 高度,kListColHdrH 是 list 列头高度;两者之和才到 list body
    // 顶部。
    [[nodiscard]] bool in_list_area_(jtui::PointF p) const noexcept {
        const jtui::RectF f = frame();
        return p.x >= f.x + tree_width_()
            && p.x <= f.x + f.width
            && p.y >= f.y + kHeaderH + kListColHdrH
            && p.y <= f.y + f.height;
    }

    // UTF-8 → std::filesystem::path。Win 下默认 fs::path(const char*) 按
    // system locale (中文 Win 默认 GBK) 解析 char,UTF-8 字节会乱码 — 必须
    // 先转 wstring 再构造。POSIX 默认 byte = UTF-8 一致,直接构造即可。
    static std::filesystem::path utf8_to_path_(const std::string& s) {
#if defined(_WIN32)
        if (s.empty()) return {};
        const int needed = MultiByteToWideChar(CP_UTF8, 0, s.c_str(),
                                                static_cast<int>(s.size()),
                                                nullptr, 0);
        if (needed <= 0) return {};
        std::wstring w(static_cast<std::size_t>(needed), L'\0');
        MultiByteToWideChar(CP_UTF8, 0, s.c_str(),
                             static_cast<int>(s.size()),
                             w.data(), needed);
        return std::filesystem::path{std::move(w)};
#else
        return std::filesystem::path{s};
#endif
    }

    // fs::path → UTF-8 string。Win 下 fs::path::string() 同样按 system locale
    // 编 wstring → char,中文乱;走 wstring native + WideCharToMultiByte 才稳。
    static std::string path_to_utf8_(const std::filesystem::path& p) {
#if defined(_WIN32)
        const std::wstring& w = p.native();
        if (w.empty()) return {};
        const int needed = WideCharToMultiByte(CP_UTF8, 0, w.c_str(),
                                                static_cast<int>(w.size()),
                                                nullptr, 0, nullptr, nullptr);
        if (needed <= 0) return {};
        std::string s(static_cast<std::size_t>(needed), '\0');
        WideCharToMultiByte(CP_UTF8, 0, w.c_str(),
                             static_cast<int>(w.size()),
                             s.data(), needed, nullptr, nullptr);
        return s;
#else
        return p.string();
#endif
    }

    // 远端路径 join (UTF-8)。current_path_ 末尾可能带 '/',leaf 不带 — 简单
    // 处理两种边界(空 / 根 /),不引入完整 url-style join。
    static std::string remote_join_(const std::string& base,
                                      const std::string& leaf) {
        if (leaf.empty()) return base;
        if (base.empty() || base == "/") return std::string{"/"} + leaf;
        if (base.back() == '/') return base + leaf;
        return base + "/" + leaf;
    }

    // 落入文件 / 文件夹路径列表 → 展开 std::filesystem 递归 → 构造 UploadItem
    // 序列(保证目录在前、内部文件在后)→ 交给 TransferState::start_batch_upload。
    // 不展示 progress 视觉(那是 TransferOverlay 自己的事),只 toast 提示
    // 任务派发状态。
    void handle_drop_files_(const std::vector<std::string>& paths_utf8) {
        if (session_ == nullptr) {
            ToastState::error(tr("toast.drop.no_session"));
            return;
        }
        if (current_path_.empty()) {
            ToastState::error(tr("toast.drop.no_path"));
            return;
        }
        // 单 slot:已有传输在跑就拒绝(SshSession transfer 副 transport 是
        // 单条 channel,串行)。toast 提示用户稍候。
        if (auto cur = TransferState::current(); cur
                && cur->status.load() == TransferHandle::Status::Running) {
            ToastState::info(tr("toast.drop.busy"));
            return;
        }

        std::vector<UploadItem> items;
        items.reserve(paths_utf8.size() * 4);
        std::size_t bad_paths = 0;

        for (const std::string& local_utf8 : paths_utf8) {
            std::error_code ec;
            const std::filesystem::path local = utf8_to_path_(local_utf8);
            if (local.empty() || !std::filesystem::exists(local, ec)) {
                ++bad_paths;
                continue;
            }

            // 顶层 leaf = 本地路径的 filename。Windows "D:\\proj\\" 这种结尾
            // 带分隔符的 filename() 是空,这里取 parent_path 的 filename 兜底。
            std::filesystem::path leaf_path = local.filename();
            if (leaf_path.empty()) {
                leaf_path = local.parent_path().filename();
            }
            const std::string leaf = path_to_utf8_(leaf_path);
            if (leaf.empty()) {
                ++bad_paths;
                continue;
            }
            const std::string remote_root = remote_join_(current_path_, leaf);

            if (std::filesystem::is_directory(local, ec)) {
                // 顶层目录先 push,再 recurse 展开子项。空目录也建(P1 设计
                // 决定 — 保结构完整,避免远端缺一层空架子)。
                items.push_back(UploadItem{
                    path_to_utf8_(local), remote_root, /*is_dir=*/true});

                std::filesystem::recursive_directory_iterator it{
                    local,
                    std::filesystem::directory_options::skip_permission_denied,
                    ec};
                std::filesystem::recursive_directory_iterator end;
                if (ec) { ec.clear(); continue; }

                for (; it != end; it.increment(ec)) {
                    if (ec) { ec.clear(); continue; }
                    const std::filesystem::path& sub = it->path();
                    std::error_code ec2;
                    const bool is_dir = it->is_directory(ec2);
                    const std::filesystem::path rel =
                        std::filesystem::relative(sub, local, ec2);
                    if (ec2 || rel.empty()) continue;
                    // rel.generic_u8string / generic_string 处理斜杠;Win 路径
                    // 反斜杠转正斜杠后拼远端。先转 utf8 再手动替换分隔符,避免
                    // generic_string 在 Win 下按 locale 编码丢中文。
                    std::string rel_utf8 = path_to_utf8_(rel);
                    for (char& ch : rel_utf8) {
                        if (ch == '\\') ch = '/';
                    }
                    items.push_back(UploadItem{
                        path_to_utf8_(sub),
                        remote_root + "/" + rel_utf8,
                        is_dir});
                }
            } else if (std::filesystem::is_regular_file(local, ec)) {
                items.push_back(UploadItem{
                    path_to_utf8_(local), remote_root, /*is_dir=*/false});
            } else {
                // 软链 / 块设备 / 套接字 等 — 跳过,不传。
                ++bad_paths;
            }
        }

        if (items.empty()) {
            ToastState::error(tr("toast.drop.empty"));
            return;
        }

        if (!TransferState::start_batch_upload(session_, std::move(items))) {
            // 单 slot 抢占失败(刚好别处启动);toast 提示。
            ToastState::info(tr("toast.drop.busy"));
            return;
        }
        if (bad_paths > 0) {
            ToastState::info(tr("toast.drop.partial_skipped"));
        }
    }

    static constexpr float kHeaderH      = 36.0F;
    static constexpr float kListColHdrH  = 36.0F;
    static constexpr float kRowH         = 28.0F;
    static constexpr float kListPadTop   = 4.0F;
    static constexpr float kIndent       = 16.0F;
    // 分割条厚度 — Splitter widget 占用宽度,跟 main_window kSplitterH 同义。
    static constexpr float kSplitterW    = 6.0F;

    // tree 栏宽度 — 用户拖拽时改 WorkspaceLayout 全局静态。每次 paint /
    // hit-test 都动态读,跨 rebuild 自动保持。clamp 已在 setter 里做。
    [[nodiscard]] float tree_width_() const noexcept {
        return WorkspaceLayout::tree_list_width();
    }

    std::shared_ptr<Session> session_;

    // Path-bar TextInput child. Lifetime owned by the Widget child list.
    // Raw pointer for set_text / focused() lookups; never delete through it.
    jtui::TextInput* path_input_ {nullptr};

    // 搜索框 — toolbar 中右部。当前模式实时过滤 entries_;全局模式按
    // Enter 触发远端 find。
    jtui::TextInput* search_input_ {nullptr};

    // tree/list 之间的拖拽分割条 child。frame 在 tick layout_splitter_
    // 里按 tree_width_() 重设。raw ptr 仅用于 set_frame,不 delete。
    Splitter* splitter_ {nullptr};

    enum class SearchScope { Current, Global };
    SearchScope search_scope_ {SearchScope::Current};

    // Normal = 渲染 entries_(可被 Current 模式过滤);GlobalResults =
    // 渲染 Session 上的全局搜索结果;点击结果即跳父目录后切回 Normal。
    enum class ViewMode { Normal, GlobalResults };
    ViewMode view_mode_ {ViewMode::Normal};

    // 全局搜索代际跟踪 — 结果本身存 Session,本字段记录上次观察到的 gen,
    // tick 检测变化触发重画。
    std::uint64_t last_global_search_gen_ {0};

    // 全局搜索结果点击后:navigate 到父目录,entries_ 异步加载,这里记
    // 待选 leaf,tick 看到 entries_ 填好后立刻 select + 滚到可见(一次性)。
    std::string pending_select_leaf_;

    // 上一帧搜索框文本快照 — tick 检测变化时把 scroll_offset_ 重置到 0,
    // 避免 filter 缩小可见集后 scroll 留白。
    std::string last_search_text_;

    // Right-pane state.
    std::string current_path_;
    std::vector<SftpEntry> entries_;
    int scroll_offset_ {0};
    bool loaded_ {false};
    // 右栏选中行(-1 = 无选中)。左键单击 / 右击行都会更新它,paint_list_
    // 用 accent_soft 把整行染上,让右键菜单的操作目标对用户可见。切目录
    // (current_path_ 改变)时归零,避免 idx 越界 + 旧选区跨目录残留。
    int selected_list_idx_ {-1};

    // 双击识别 — Windows 资源管理器风格:单击选中,双击导航/打开。jtUI
    // 没有 MouseDoubleClick event,自己用「同 idx + 时间窗」识别。
    int last_click_idx_ {-1};
    std::chrono::steady_clock::time_point last_click_time_ {};
    static constexpr int kDoubleClickMs = 500;

    // 哪个面板"激活"决定 type-to-jump 路由到 list 还是 tree。MouseDown
    // 落在 tree 或 list body 时各自更新。初始 List(打开 FileBrowser 大
    // 概率先看右栏)。
    enum class ActivePanel { Tree, List };
    ActivePanel active_panel_ {ActivePanel::List};

    // tree 面板键盘选中目录的绝对路径 — 跟 current_path_(你在这)和
    // rclick_tree_path_(右键操作目标)分开。空串 = 无 keyboard 选中。
    // type-to-jump 找到匹配后写它,paint_tree_ 用次级高亮色画,Enter 按下
    // navigate_to_absolute_(tree_jump_path_)。
    std::string tree_jump_path_;

    // Type-to-jump — Win Explorer / VSCode 风格。用户按字母 / 数字键时,
    // 在 entries_ 里跳到首字符匹配的首个条目;700ms 内连续按多个字母会
    // 累积成 prefix,实现"d → o → c → 跳到 docs/"(超时单字母重置)。
    // 同字母短按再按 = 上次匹配位置之后继续找下一条同前缀(用 jump_anchor_idx_
    // 记上次匹配,实现"按 d 反复跳过所有 d* 文件"的体验,跟 Explorer 一致)。
    std::string jump_prefix_;
    std::chrono::steady_clock::time_point jump_last_time_ {};
    int jump_anchor_idx_ {-1};
    static constexpr int kJumpTimeoutMs = 700;

    // 拖出下载 gesture(右栏文件 → 桌面) — MouseDown 命中某行时 arm,
    // on_mouse_move 检测 |delta| 超 SM_CXDRAG/SM_CYDRAG 才触发 RemoteDragSession::
    // start_drag_out。MouseUp / 任何其它 drag 模式起步时 reset。
    //   - drag_out_path_ = 远端绝对 UTF-8 路径
    //   - drag_out_is_dir_ = 是否需要 RemoteDragSession 递归预扫
    bool drag_out_armed_ {false};
    jtui::PointF drag_out_start_pos_ {};
    std::string drag_out_path_;
    bool drag_out_is_dir_ {false};

    // Left-pane (tree) state.
    std::string tree_root_;
    std::unordered_map<std::string, std::vector<SftpEntry>> tree_children_;
    std::unordered_set<std::string> tree_expanded_;
    int tree_scroll_offset_ {0};
    // Tree 右击目标路径(空 = 无)。Tree 默认高亮 current_path_(「你在
    // 这」),但用户右击别的 tree 行时菜单的操作目标不是 current_path_,
    // 必须把这行也标出来 — paint_tree_ 优先这个值。下次左键单击 / 切
    // 目录时清空。
    std::string rclick_tree_path_;

    // Async sftp_list 代际跟踪 — Session 写 cache 时 bump,FileBrowser
    // tick 比对变化决定是否重读。0 是初始值(未观察过)。
    std::uint64_t last_dir_gen_ {0};

    // 列宽拖拽 — hover_divider_idx_ 是 cursor 当前在哪根分隔线上(-1 = 无),
    // 用于 paint 高亮反馈(代替没法改的 mouse cursor 形状)。drag_divider_idx_
    // 是正在拖的分隔线 idx(-1 = 无),drag_anchor_x_ + drag_start_w_ 记录
    // mouse-down 瞬间的锚点 + 该列原始宽度,drag 持续时按 dx 推算新宽度。
    int   hover_divider_idx_ {-1};
    int   drag_divider_idx_  {-1};
    float drag_anchor_x_     {0.0F};
    float drag_start_w_      {0.0F};

    // 滚动条 thumb 拖拽 — paint 时缓存 thumb 屏幕矩形 + track 高度 + 最大
    // offset,supplying on_event hit-test 区域与 on_mouse_move 拖拽换算用的
    // 参数。tree/list 各一对。10px 宽 + 圆角,沿用终端 thumb 风格。
    // tree_track_rect_/list_track_rect_ 是完整 track,用于"track 空白点击 →
    // 同方向 PageUp/PageDown"。tree/list_page_step_ 是当前可见行数。
    mutable jtui::RectF tree_thumb_rect_  {};
    mutable jtui::RectF list_thumb_rect_  {};
    mutable jtui::RectF tree_track_rect_  {};
    mutable jtui::RectF list_track_rect_  {};
    mutable float       tree_track_h_     {0.0F};
    mutable float       list_track_h_     {0.0F};
    mutable int         tree_max_off_     {0};
    mutable int         list_max_off_     {0};
    mutable int         tree_page_step_   {0};
    mutable int         list_page_step_   {0};

    bool  tree_dragging_       {false};
    bool  list_dragging_       {false};
    float drag_start_y_        {0.0F};
    int   drag_start_tree_off_ {0};
    int   drag_start_list_off_ {0};
    // MouseUp 结束 thumb 拖拽后,紧接着 dispatcher 可能补一个 on_click。
    // 列分隔线那边已经用 hit_test_divider_ 防御过(见 on_click 注释),
    // thumb 用这个 sentinel:end-drag 时置 true,on_click 头部检测到立刻
    // 清空 + return,避免拖完 thumb 落点恰好命中一行触发误选/导航。
    bool  drag_consumed_click_ {false};
};

}  // namespace jtcli
