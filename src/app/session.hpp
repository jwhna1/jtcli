#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "app/connection_store.hpp"
#include "app/remote_monitor.hpp"
#include "app/ssh/sftp_entry.hpp"
#include "app/ssh/session.hpp"
#include "app/terminal/terminal_state.hpp"
#include "jtui/jtui.hpp"

namespace jtcli {

// One concurrent remote session — wraps the per-tab TerminalState +
// SshSession + RemoteMonitor triplet so OpenedSessions can manage their
// lifetime as a single unit (one shared_ptr<Session> per opened tab).
//
// Member-order is significant. Destruction runs in reverse declaration
// order:
//   ~SshSession    — sets stop, tears down libssh2, returns; detached
//                    threads still hold shared_ptr<SshSession::State>
//                    refs but no longer touch *this.
//   ~RemoteMonitor — same pattern: stop flag set, detached poller exits
//                    soon and drops its shared_ptr<State>.
//   ~TerminalState — last to die. By the time we get here neither the
//                    SshSession reader nor any widget reads from it,
//                    because the tab is being closed and its widgets
//                    were destroyed by the prior set_content rebuild.
//
// The on_bytes callback that SshSession's reader uses to push received
// bytes captures `&terminal_` by raw pointer. That's safe because the
// reader thread only fires the callback while the channel is alive,
// and SshSession's destructor closes the channel before TerminalState
// dies (see member order above).
class Session {
public:
    Session(jtui::Application& app, const Connection& conn);
    ~Session() = default;

    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;

    [[nodiscard]] const std::string& conn_id() const noexcept { return conn_id_; }
    [[nodiscard]] const std::string& display_name() const noexcept { return display_name_; }
    // 用户在新建/编辑连接对话框里填的 host(IP 或域名)。sidebar IP 行
    // 优先显示这个 — 远端有多块网卡时(双网段:.6.x + .194.x),`hostname -I`
    // 第一个 token 不一定是用户实际 SSH 进来的那个,反而误导。conn.host
    // 才是"我连的这台机器是哪个地址"的语义答案。
    [[nodiscard]] const std::string& connected_host() const noexcept { return host_; }
    [[nodiscard]] int connected_port() const noexcept { return port_; }
    [[nodiscard]] const std::string& connected_user() const noexcept { return user_; }
    // 认证方式 — 给 wire_state_change_signal 判 "Failed + AuthFailed +
    // Password" 时要不要弹密码窗用。PublicKey / KeyboardInteractive 也会
    // 命中 AuthFailed,但弹密码框对那两种没意义,所以这里得能区分出来。
    [[nodiscard]] AuthMethod connected_auth() const noexcept { return auth_; }

    [[nodiscard]] TerminalState& terminal() noexcept { return terminal_; }
    [[nodiscard]] const TerminalState& terminal() const noexcept { return terminal_; }
    [[nodiscard]] SshSession& ssh() noexcept { return ssh_; }
    [[nodiscard]] const SshSession& ssh() const noexcept { return ssh_; }
    [[nodiscard]] RemoteMonitor& monitor() noexcept { return monitor_; }
    [[nodiscard]] const RemoteMonitor& monitor() const noexcept { return monitor_; }

    // Per-session terminal font size. Persisted in Session (not the
    // TerminalView widget) because the right-click menu triggers a window
    // rebuild between open() and dismiss() — capturing the widget by raw
    // pointer would dangle on click. Menu actions write here, the (newly
    // built) widget reads here on the next paint.
    [[nodiscard]] float terminal_font_size() const noexcept {
        return font_size_.load(std::memory_order_relaxed);
    }
    void set_terminal_font_size(float size) noexcept {
        font_size_.store(size, std::memory_order_relaxed);
    }

    // 终端选区跨 rebuild 持久化 — 右键菜单 open 触发整窗 rebuild,
    // 新 TerminalView 字段重置成默认会让高亮丢失(但 copy 还能用,因为
    // 菜单 lambda 已经把 selection_text 按值捕获了)。anchor / cursor
    // 都是 TerminalState::total_rows_pushed() 的绝对行号体系,跨 scroll /
    // scrollback cap 顶行都稳定。同时改一组字段需要原子可见,所以加一把
    // 独立锁,不复用 file_browser_mu_(语义无关)。
    struct TerminalSelection {
        std::int64_t anchor_abs_row {0};
        int anchor_col {0};
        std::int64_t cursor_abs_row {0};
        int cursor_col {0};
        bool has_anchor {false};
    };
    [[nodiscard]] TerminalSelection terminal_selection() const {
        std::lock_guard<std::mutex> lk(terminal_selection_mu_);
        return terminal_selection_;
    }
    void set_terminal_selection(const TerminalSelection& s) {
        std::lock_guard<std::mutex> lk(terminal_selection_mu_);
        terminal_selection_ = s;
    }

    // 终端滚动位置跨 rebuild 持久化 — 跟 font_size_ / file_browser_*_offset 同
    // 思路。右键菜单 open 触发整窗 rebuild,默认 0 会让 viewport 跳回 live tail
    // (用户在历史里浏览时被打断,体感非常糟)。两个 offset 互相独立,各自 atomic
    // int 就够,不需要凑一把锁。
    [[nodiscard]] int terminal_scrollback_offset() const noexcept {
        return terminal_scrollback_offset_.load(std::memory_order_relaxed);
    }
    void set_terminal_scrollback_offset(int off) noexcept {
        terminal_scrollback_offset_.store(off, std::memory_order_relaxed);
    }
    [[nodiscard]] int terminal_h_scroll_offset() const noexcept {
        return terminal_h_scroll_offset_.load(std::memory_order_relaxed);
    }
    void set_terminal_h_scroll_offset(int off) noexcept {
        terminal_h_scroll_offset_.store(off, std::memory_order_relaxed);
    }

    // Find-bar scroll target. -1 = no pending target; otherwise the find
    // bar (or any future caller) wants the TerminalView to scroll the
    // given logical row (in the scrollback ++ live virtual stream) into
    // the viewport. TerminalView::tick consumes and resets to -1 after
    // adjusting its scrollback_offset_. Per-Session so each tab tracks
    // its own pending request — switching tabs doesn't mix them up.
    [[nodiscard]] int scroll_target_logical_row() const noexcept {
        return scroll_target_row_.load(std::memory_order_relaxed);
    }
    void set_scroll_target_logical_row(int row) noexcept {
        scroll_target_row_.store(row, std::memory_order_relaxed);
    }

    // FileBrowser cross-rebuild state. Theme/locale toggles destroy the
    // FileBrowser widget and a fresh one mounts; without these the user
    // would snap back to home and lose their expanded tree on every theme
    // flip. Reads/writes are guarded by file_browser_mu_ — the FileBrowser
    // copies into local fields on tick() and writes back on navigation.
    [[nodiscard]] std::string file_browser_path() const {
        std::lock_guard<std::mutex> lk(file_browser_mu_);
        return file_browser_path_;
    }
    void set_file_browser_path(std::string path) {
        std::lock_guard<std::mutex> lk(file_browser_mu_);
        file_browser_path_ = std::move(path);
    }
    [[nodiscard]] std::unordered_set<std::string> file_browser_expanded() const {
        std::lock_guard<std::mutex> lk(file_browser_mu_);
        return file_browser_expanded_;
    }
    void set_file_browser_expanded(std::unordered_set<std::string> ex) {
        std::lock_guard<std::mutex> lk(file_browser_mu_);
        file_browser_expanded_ = std::move(ex);
    }

    // 右栏选中 idx + tree 右击高亮 path 跨 rebuild 持久化 — 右键菜单
    // 打开会触发整窗 rebuild,新 FileBrowser 读这俩值还原高亮,让用户
    // 在菜单旁边继续看见操作目标行(否则视觉锚点丢失,跟原 bug 同症)。
    [[nodiscard]] int file_browser_selected_idx() const {
        std::lock_guard<std::mutex> lk(file_browser_mu_);
        return file_browser_selected_idx_;
    }
    void set_file_browser_selected_idx(int idx) {
        std::lock_guard<std::mutex> lk(file_browser_mu_);
        file_browser_selected_idx_ = idx;
    }
    [[nodiscard]] std::string file_browser_rclick_tree_path() const {
        std::lock_guard<std::mutex> lk(file_browser_mu_);
        return file_browser_rclick_tree_path_;
    }
    void set_file_browser_rclick_tree_path(std::string p) {
        std::lock_guard<std::mutex> lk(file_browser_mu_);
        file_browser_rclick_tree_path_ = std::move(p);
    }

    // 滚动位置跨 rebuild 持久化 — 右键菜单 / theme 切换都会重建 widget,
    // 默认 0 会让用户的视图突然跳回顶部。两栏(tree / list)分开存,语义
    // 上独立。导航(切目录)由调用方显式归零,这里只承载 transient 视
    // 觉状态。
    [[nodiscard]] int file_browser_scroll_offset() const {
        std::lock_guard<std::mutex> lk(file_browser_mu_);
        return file_browser_scroll_offset_;
    }
    void set_file_browser_scroll_offset(int off) {
        std::lock_guard<std::mutex> lk(file_browser_mu_);
        file_browser_scroll_offset_ = off;
    }
    [[nodiscard]] int file_browser_tree_scroll_offset() const {
        std::lock_guard<std::mutex> lk(file_browser_mu_);
        return file_browser_tree_scroll_offset_;
    }
    void set_file_browser_tree_scroll_offset(int off) {
        std::lock_guard<std::mutex> lk(file_browser_mu_);
        file_browser_tree_scroll_offset_ = off;
    }

    // 文件浏览器列宽 — 跨重建保留(主题切换 / context menu 触发的 rebuild
    // 都会销毁 widget,新 widget 读这里恢复用户调整的列宽)。
    //
    // 存储模型:前 4 列(name/size/type/mtime)绝对 px,第 5 列(perm)动态
    // 吃剩余空间。Win Explorer 风格 — 拖宽 name 列时 size/type/mtime 整体
    // 右移 +/- 不变,perm 缩小;反之亦然。
    //
    // -1 sentinel = 还没用户拖拽过,FileBrowser tick 时用 list 区总宽 ×
    // 默认比例(0.36/0.12/0.13/0.24)初始化一次,之后用户拖到的就持久化。
    [[nodiscard]] std::array<float, 4> file_browser_col_widths() const {
        std::lock_guard<std::mutex> lk(file_browser_mu_);
        return file_browser_col_widths_;
    }
    void set_file_browser_col_widths(std::array<float, 4> w) {
        std::lock_guard<std::mutex> lk(file_browser_mu_);
        file_browser_col_widths_ = w;
    }

    // 列头点击排序 — 选中的列 + 升降序方向,跨 rebuild 保留。Permissions
    // 列不参与排序(uid/gid/位掩码没"自然顺序"意义)。Name 默认升序,跟
    // 原行为兼容(老逻辑就是按 name 升序)。"directories first" 始终生效,
    // 在排序前先按 is_directory 分组,这是 Explorer 通行规则。
    // ProcessTable 当前 sort 列 + 升降序。Memory/Cpu 默认降序(看占资源最多
     // 的进程是主用例),Command/Pid 默认升序(PID 按数字 1→N,Command 字母序)。
     // 状态进 Session 是为了 theme / 菜单触发的 rebuild 后保留选择,而不是
     // 退回默认 Memory desc。
    enum class ProcessSortColumn { Pid, Memory, Cpu, Command };
    [[nodiscard]] ProcessSortColumn process_sort_column() const {
        std::lock_guard<std::mutex> lk(file_browser_mu_);
        return process_sort_column_;
    }
    void set_process_sort_column(ProcessSortColumn col) {
        std::lock_guard<std::mutex> lk(file_browser_mu_);
        process_sort_column_ = col;
    }
    [[nodiscard]] bool process_sort_ascending() const {
        std::lock_guard<std::mutex> lk(file_browser_mu_);
        return process_sort_ascending_;
    }
    void set_process_sort_ascending(bool asc) {
        std::lock_guard<std::mutex> lk(file_browser_mu_);
        process_sort_ascending_ = asc;
    }

    enum class FileBrowserSortColumn { Name, Size, Type, Mtime };
    [[nodiscard]] FileBrowserSortColumn file_browser_sort_column() const {
        std::lock_guard<std::mutex> lk(file_browser_mu_);
        return file_browser_sort_column_;
    }
    void set_file_browser_sort_column(FileBrowserSortColumn col) {
        std::lock_guard<std::mutex> lk(file_browser_mu_);
        file_browser_sort_column_ = col;
    }
    [[nodiscard]] bool file_browser_sort_ascending() const {
        std::lock_guard<std::mutex> lk(file_browser_mu_);
        return file_browser_sort_ascending_;
    }
    void set_file_browser_sort_ascending(bool asc) {
        std::lock_guard<std::mutex> lk(file_browser_mu_);
        file_browser_sort_ascending_ = asc;
    }

    // Cached SFTP directory listings keyed by absolute path. Without this,
    // every right-click menu / theme toggle rebuilds FileBrowser → its
    // tick() re-runs sftp_list synchronously → user sees a one-frame
    // "Loading…" flash before the data populates. The cache lets a fresh
    // FileBrowser populate from memory and paint correct content on the
    // very first frame post-rebuild.
    //
    // Returns std::nullopt on miss; caller falls back to sftp_list.
    [[nodiscard]] std::optional<std::vector<SftpEntry>>
    file_browser_dir_cache(const std::string& path) const {
        std::lock_guard<std::mutex> lk(file_browser_mu_);
        auto it = file_browser_dir_cache_.find(path);
        if (it == file_browser_dir_cache_.end()) return std::nullopt;
        return it->second;
    }
    void file_browser_set_dir_cache(const std::string& path,
                                     std::vector<SftpEntry> entries) {
        std::lock_guard<std::mutex> lk(file_browser_mu_);
        file_browser_dir_cache_[path] = std::move(entries);
        ++file_browser_dir_gen_;
    }
    // Drop one path's listing — used by the "Refresh" menu item to force a
    // fresh re-fetch on the next tick.
    void file_browser_clear_dir_cache(const std::string& path) {
        std::lock_guard<std::mutex> lk(file_browser_mu_);
        if (file_browser_dir_cache_.erase(path) > 0) {
            ++file_browser_dir_gen_;
        }
    }
    // Drop everything — called on disconnect so a reconnect to a
    // different remote doesn't see another box's cached listings.
    void file_browser_clear_all_dir_cache() {
        std::lock_guard<std::mutex> lk(file_browser_mu_);
        file_browser_dir_cache_.clear();
        file_browser_dir_pending_.clear();
        ++file_browser_dir_gen_;
    }

    // Pending-fetch tracking. FileBrowser kicks a worker thread on cache
    // miss; while the worker is running this path is "pending" and the UI
    // renders "加载中…" instead of an empty pane. try_mark returns false if
    // already pending or cached — caller should NOT spawn a worker in that
    // case (避免重复请求 + 避免 worker 被同一 widget 多个 tick 内多次启动)。
    [[nodiscard]] bool file_browser_dir_is_pending(const std::string& path) const {
        std::lock_guard<std::mutex> lk(file_browser_mu_);
        return file_browser_dir_pending_.count(path) > 0;
    }
    [[nodiscard]] bool file_browser_try_mark_dir_pending(const std::string& path) {
        std::lock_guard<std::mutex> lk(file_browser_mu_);
        if (file_browser_dir_pending_.count(path) > 0) return false;
        if (file_browser_dir_cache_.count(path) > 0) return false;
        file_browser_dir_pending_.insert(path);
        return true;
    }
    // Worker 完成后调:写 cache + 清 pending + bump 代际 — 一次锁内做完
    // 避免 FileBrowser 看到「pending=false 且 cache miss」的中间态又再开
    // 一个 worker。
    void file_browser_finish_dir_fetch(const std::string& path,
                                        std::vector<SftpEntry> entries) {
        std::lock_guard<std::mutex> lk(file_browser_mu_);
        file_browser_dir_pending_.erase(path);
        file_browser_dir_cache_[path] = std::move(entries);
        ++file_browser_dir_gen_;
    }
    // Worker 失败 / 中途 SSH 断开:仅清 pending,不写 cache(保留「未知」
    // 语义,refresh / reconnect 可以再试)。
    void file_browser_abort_dir_fetch(const std::string& path) {
        std::lock_guard<std::mutex> lk(file_browser_mu_);
        file_browser_dir_pending_.erase(path);
        ++file_browser_dir_gen_;
    }

    // 代际计数 — FileBrowser tick 轮询,变化即重读 cache + mark_dirty。
    // 不用 jtui::Signal 是因为 worker 在非 UI 线程,Signal::emit 不是
    // 线程安全的(参考 §transfer_state 的 worker emit 撤销)。轮询代价
    // 是一次 atomic load,可忽略。
    [[nodiscard]] std::uint64_t file_browser_dir_gen() const noexcept {
        std::lock_guard<std::mutex> lk(file_browser_mu_);
        return file_browser_dir_gen_;
    }

    // 首次加载 guard:FileBrowser 第一次 mount(saved_path 为空 / cache miss)
    // 时需要 spawn worker 跑 sftp_realpath + 关键目录 sftp_list。Session
    // 可能有多个 FileBrowser widget(tab 重建 / theme rebuild 后新实例)同
    // 时进入 tick → 重复 spawn 浪费 SSH channel。用 CAS atomic flag 保证
    // 同时只有一个 worker 在飞,worker 完成后清 flag。
    //
    // 为什么不复用 file_browser_dir_pending_:realpath 不是 dir-list,语义
    // 不重叠;混用得加 sentinel path("@realpath"之类)更乱。单独一个 atomic
    // 干净。
    [[nodiscard]] bool file_browser_try_acquire_first_load() noexcept {
        bool expected = false;
        return file_browser_first_load_in_flight_.compare_exchange_strong(
            expected, true);
    }
    void file_browser_release_first_load() noexcept {
        file_browser_first_load_in_flight_.store(false);
    }
    // worker 解析完 home 路径后调:set path + bump dir_gen 让 FileBrowser
    // tick 感知到代际变化重新进 load_now_(saved_path 已设 + cache 可能也
    // 已被 worker 同步 finish_dir_fetch 装填好 → 快路径直接 loaded_=true)。
    void file_browser_finish_first_load(std::string home) {
        std::lock_guard<std::mutex> lk(file_browser_mu_);
        file_browser_path_ = std::move(home);
        ++file_browser_dir_gen_;
    }

    // ---- 全局文件搜索状态 ----
    // FileBrowser 全局搜索一份 "in-flight + 结果" 状态,跨 rebuild 持久化。
    // worker thread 起 remote find,完成后写入 results + 翻 pending=false +
    // bump gen;FileBrowser tick 轮询 gen 变化触发结果面板刷新。
    struct FileBrowserGlobalSearch {
        std::string query;
        std::string start_path;
        std::vector<std::string> results;
        bool pending {false};
        bool truncated {false};
    };
    [[nodiscard]] FileBrowserGlobalSearch file_browser_global_search() const {
        std::lock_guard<std::mutex> lk(global_search_mu_);
        return global_search_;
    }
    void set_file_browser_global_search(FileBrowserGlobalSearch s) {
        std::lock_guard<std::mutex> lk(global_search_mu_);
        global_search_ = std::move(s);
        ++global_search_gen_;
    }
    [[nodiscard]] std::uint64_t file_browser_global_search_gen() const noexcept {
        std::lock_guard<std::mutex> lk(global_search_mu_);
        return global_search_gen_;
    }

    // ---- 部署 detect 缓存 ----
    // sidebar 7 张卡片每张都要知道远端是否已装 → 缓存 detect 结果,sidebar
    // 直接读;Session 第一次连上 / 部署/卸载成功后 invalidate 才重新跑。
    //
    // 状态机:Unknown(还没探测)→ Installed / NotInstalled。
    // sidebar 渲染:Unknown 时按钮显示 "..."(loading),探测完 emit
    // signal 让主窗 rebuild,按钮换成 "部署" / "卸载"。
    enum class DetectStatus : std::uint8_t {
        Unknown,
        Installed,
        NotInstalled,
    };
    [[nodiscard]] DetectStatus deploy_detect_status(
            const std::string& recipe_id) const {
        std::lock_guard<std::mutex> lk(deploy_detect_mu_);
        auto it = deploy_detect_.find(recipe_id);
        if (it == deploy_detect_.end()) return DetectStatus::Unknown;
        return it->second;
    }
    void deploy_detect_set(const std::string& recipe_id, DetectStatus s) {
        std::lock_guard<std::mutex> lk(deploy_detect_mu_);
        deploy_detect_[recipe_id] = s;
        ++deploy_detect_gen_;
    }
    void deploy_detect_invalidate(const std::string& recipe_id) {
        std::lock_guard<std::mutex> lk(deploy_detect_mu_);
        deploy_detect_.erase(recipe_id);
        ++deploy_detect_gen_;
    }
    void deploy_detect_invalidate_all() {
        std::lock_guard<std::mutex> lk(deploy_detect_mu_);
        deploy_detect_.clear();
        ++deploy_detect_gen_;
    }
    // 跨 rebuild 跟踪代际,跟 file_browser_dir_gen_ 同思路。worker 线程
    // 写,UI tick 检查变化触发主窗 rebuild。
    [[nodiscard]] std::uint64_t deploy_detect_gen() const noexcept {
        std::lock_guard<std::mutex> lk(deploy_detect_mu_);
        return deploy_detect_gen_;
    }
    // 同时记 in-flight 探测,避免重复 spawn worker。
    [[nodiscard]] bool deploy_detect_is_pending(const std::string& recipe_id) const {
        std::lock_guard<std::mutex> lk(deploy_detect_mu_);
        return deploy_detect_pending_.count(recipe_id) > 0;
    }
    [[nodiscard]] bool deploy_detect_try_mark_pending(const std::string& recipe_id) {
        std::lock_guard<std::mutex> lk(deploy_detect_mu_);
        if (deploy_detect_pending_.count(recipe_id) > 0) return false;
        if (deploy_detect_.count(recipe_id) > 0) return false;
        deploy_detect_pending_.insert(recipe_id);
        return true;
    }
    void deploy_detect_finish(const std::string& recipe_id, DetectStatus s) {
        std::lock_guard<std::mutex> lk(deploy_detect_mu_);
        deploy_detect_pending_.erase(recipe_id);
        deploy_detect_[recipe_id] = s;
        ++deploy_detect_gen_;
    }
    void deploy_detect_abort(const std::string& recipe_id) {
        std::lock_guard<std::mutex> lk(deploy_detect_mu_);
        deploy_detect_pending_.erase(recipe_id);
        ++deploy_detect_gen_;
    }

private:
    std::string conn_id_;
    std::string display_name_;
    std::string host_;
    int port_ {22};
    std::string user_;
    AuthMethod auth_ {AuthMethod::Password};
    TerminalState terminal_;
    SshSession ssh_;          // depends on terminal_ (callback writes to it)
    RemoteMonitor monitor_;   // depends on ssh_
    std::atomic<float> font_size_ {13.0F};
    std::atomic<int> scroll_target_row_ {-1};

    mutable std::mutex terminal_selection_mu_;
    TerminalSelection terminal_selection_ {};

    std::atomic<int> terminal_scrollback_offset_ {0};
    std::atomic<int> terminal_h_scroll_offset_ {0};

    // Guarded by file_browser_mu_. Empty path means "FileBrowser hasn't
    // resolved home yet" — first tick after Connected fills it in.
    mutable std::mutex file_browser_mu_;
    std::string file_browser_path_;
    std::unordered_set<std::string> file_browser_expanded_;
    std::unordered_map<std::string, std::vector<SftpEntry>> file_browser_dir_cache_;
    std::unordered_set<std::string> file_browser_dir_pending_;
    std::uint64_t file_browser_dir_gen_ {0};
    // 首次加载 in-flight 标志 — atomic CAS,跨 widget 实例去重。
    std::atomic<bool> file_browser_first_load_in_flight_ {false};
    int file_browser_selected_idx_ {-1};
    std::string file_browser_rclick_tree_path_;
    int file_browser_scroll_offset_ {0};
    int file_browser_tree_scroll_offset_ {0};
    // 列宽 — -1 sentinel 表"未初始化",FileBrowser 首次 paint 时按 list
    // 区总宽 × 默认比例算一次,之后用户拖到的持久化。
    std::array<float, 4> file_browser_col_widths_ {-1.0F, -1.0F, -1.0F, -1.0F};
    FileBrowserSortColumn file_browser_sort_column_ {FileBrowserSortColumn::Name};
    bool file_browser_sort_ascending_ {true};
    // ProcessTable 默认按 Memory 降序(跟 RemoteMonitor 的 `ps --sort=-pmem`
     // 也一致,常见用例不用再排)。Cpu 默认降序也是降序更直观;Command 默认
     // 升序按字母看名字。这俩字段共享 file_browser_mu_ — 同属 sidebar 状态,
     // 不值得再开一把锁。
    ProcessSortColumn process_sort_column_ {ProcessSortColumn::Memory};
    bool process_sort_ascending_ {false};  // false = 降序(top consumers first)

    // 全局文件搜索 — worker / FileBrowser tick 都走这里。独立锁。
    mutable std::mutex global_search_mu_;
    FileBrowserGlobalSearch global_search_ {};
    std::uint64_t global_search_gen_ {0};

    // 部署 detect 缓存 — recipe_id → 状态。Pending 表 in-flight worker。
    mutable std::mutex deploy_detect_mu_;
    std::unordered_map<std::string, DetectStatus> deploy_detect_;
    std::unordered_set<std::string> deploy_detect_pending_;
    std::uint64_t deploy_detect_gen_ {0};
};

}  // namespace jtcli
