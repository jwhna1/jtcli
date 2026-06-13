#pragma once

#include <functional>
#include <string>

#include "jtui/jtui.hpp"

namespace jtcli {

// 跨线程 hostkey 校验弹窗状态。worker thread (do_real_connect /
// ensure_secondary_transport) 在 SSH handshake 之后、auth 之前调
// open_and_wait 阻塞等用户决定,UI thread 渲染弹窗 + 用户点按钮触发
// resolve(decision)。
//
// 跟 ConfirmDialogState / PromptDialogState 的关键差异:
//   1. open 是阻塞的 — worker thread 同步等结果,不能像 ConfirmDialog
//      那样 fire-and-forget callback。
//   2. 多 worker 并发时(同时新建两个 tab)用一把串行锁排队,一次只弹一
//      个对话框。
//   3. emit signal 必须经 jtui::Application::instance()->post 排到 UI
//      线程 — Signal 不是线程安全的(§3.11/§3.15 的教训)。
//   4. 30s 超时兜底:用户关掉对话框直接退出整个 app 时,worker 不能永
//      远 wait(析构期 jtui::Application 已经死了,instance() 返回
//      nullptr,signal emit 路径失效);超时后按 Reject 自然回到 publish
//      Failed 路径,SshSession 整段析构。
class HostKeyDialogState {
public:
    enum class Mode {
        FirstTime,  // NOTFOUND — 三选项: 拒绝 / 仅本次 / 信任并保存
        Mismatch,   // MISMATCH — 二选项: 拒绝 / 接受新指纹(覆写)
    };

    enum class Decision {
        Reject,         // 不连
        AcceptOnce,     // 本次连接,但不写 known_hosts(仅 FirstTime 可达)
        AcceptAndSave,  // 写入 known_hosts(MISMATCH 时覆写老条目)
    };

    struct Display {
        Mode mode {Mode::FirstTime};
        std::string host;
        int port {0};
        std::string key_type;
        std::string sha256_b64;  // 不带 "SHA256:" 前缀
        std::string md5_hex;     // 已 ":"-separated
    };

    // UI 线程读 — paint 用。
    [[nodiscard]] static bool is_open() noexcept;
    [[nodiscard]] static Display snapshot();

    // worker thread 调,阻塞至用户决定 / 超时 / should_cancel 命中。
    //
    // should_cancel: 周期回调(500ms 一次),返回 true 时按 Reject 立即返
    // 回。让 SshSession 析构(设 stop flag)能 timely 唤醒 worker —
    // 否则关 tab 后 worker 还在 wait_for 上等到 30s 超时,期间程序若退
    // 出会在 mutex/cv 析构时撞 UB。caller 通常传 [s]() { return s->stop.load(); }。
    //
    // timeout_secs: 30s 兜底,防止 should_cancel == nullptr 时永远等。
    [[nodiscard]] static Decision open_and_wait(
        Mode mode,
        std::string host, int port,
        std::string key_type,
        std::string sha256_b64,
        std::string md5_hex,
        std::function<bool()> should_cancel = nullptr,
        int timeout_secs = 30);

    // UI 线程调 — 用户点了某个按钮。
    static void resolve(Decision d);

    // 全局唤醒所有等待中的 worker(按 Reject 处理)。app 退出时可调,目前
    // 主要靠 wait_for 的 30s 超时兜底,这个 API 留作未来 graceful shutdown
    // 钩子。
    static void abort_all();

    [[nodiscard]] static jtui::Signal<>& on_changed() noexcept;

    HostKeyDialogState() = delete;
};

}  // namespace jtcli
