#pragma once

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

#include "hui/app/window.hpp"

namespace hui {

// 全局键盘快捷键。WM_KEYDOWN 进入 EventDispatcher::dispatch_key_down 之前先
// match application 的 shortcut 表;match 上则执行 callback,事件不再传给 widget。
// 典型场景:Ctrl+B 切侧栏、Ctrl+, 打开设置、Esc 关弹窗。
struct Shortcut {
    std::int32_t key_code{0};
    bool ctrl{false};
    bool shift{false};
    bool alt{false};
    std::function<void()> callback;
};

using ShortcutId = std::size_t;

class Application {
public:
    Application();
    ~Application();

    Application(const Application&) = delete;
    Application(Application&&) = delete;
    Application& operator=(const Application&) = delete;
    Application& operator=(Application&&) = delete;

    // 进程级"当前 Application"访问器。给应用层 callback 提供一个不持
    // raw Application* 也能 post 的入口 — 否则跨 widget rebuild 持有
    // raw 指针会 dangling,而 widget 的 lambda 又没法干净拿到 app 引用。
    // 典型场景:ContextMenu item click 想把回调推迟到 dispatch 栈展开
    // 之后再跑(避免 cb 内部开 Win32 模态 → 嵌套 message pump → drain
    // 排在前面的 set_content rebuild → 销毁正在 on_click 的 widget →
    // UAF)。返回当前活着的 Application;没有(还没构造或已析构)返回
    // nullptr。多实例并存时返回最后构造、还没析构的那个。
    static Application* instance() noexcept;

    Window& create_window(WindowOptions options = {});
    [[nodiscard]] const std::vector<std::unique_ptr<Window>>& windows() const noexcept;
    int run();

    // 注册 / 移除 / 匹配快捷键。register_shortcut 返回 id 用于后续 remove。
    // try_invoke_shortcut 由平台层在 WM_KEYDOWN 调用,匹配则触发 callback 返回 true。
    ShortcutId register_shortcut(Shortcut shortcut);
    void remove_shortcut(ShortcutId id);
    bool try_invoke_shortcut(std::int32_t key_code, bool ctrl, bool shift, bool alt) const;
    [[nodiscard]] std::size_t shortcut_count() const noexcept { return shortcuts_.size(); }

    // 把 callback 排到 message pump 的下一个 iteration 执行(典型场景:在事件
    // dispatch / widget tick 内部需要"销毁旧 widget tree 重建新树"时,直接调
    // 会 UAF — dispatch_event_along_path 的 bubble phase 还在引用 path 上的
    // widget,tick_widget_tree 在 widget.tick 返回后还要访问 widget.children())。
    // 用 post(rebuild_fn) 把 rebuild 延后到所有当前栈帧退出之后。
    //
    // Win32:用 PostMessageW(custom WM_APP message),WndProc 在 message 到来时
    // drain pending callbacks。Linux:Application::run() 直接 return 0,post
    // 立即同步调 callback(因为没 GUI loop,不存在"延后到下一帧"语义)。
    //
    // 线程安全:可从任意线程(典型:HTTP worker)调。内部 mutex + 平台 wakeup
    // (PostMessageW)让 UI 线程在下次 message pump iteration drain。
    void post(std::function<void()> callback);

    // 平台层调用:把 pending callbacks 全部 drain 出来执行。WndProc 在收到自定
    // 义 WM_APP 消息时调本函数。callback 内部如果再 post,新 callback 进入 pending,
    // 不在本次 drain 内执行。
    void drain_pending_callbacks();

    // run_async - 在内部托管的 worker thread 上跑 work,完成后用 post() 把
    // completion 拿回 UI 线程跑。比裸 std::thread().detach() 安全:
    //   1. Application 析构时会等所有 in-flight worker 退出(避免 worker 在
    //      Application 死后访问 *this → UAF);
    //   2. completion 通过 post 走 message pump,不会跨线程触 UI。
    // 用法:
    //   app.run_async([url, account]() -> Result {
    //       return WebGatewayClient(url).LoginDesktop(account, password, ...);
    //   }, [self](Result r) {
    //       // 主线程:更新 ViewModel Property
    //       self->apply_login_result(r);
    //   });
    // 如果 work 抛异常,异常被 swallow,completion 不会被调用(避免乱传抛)。
    template <typename Work, typename Completion>
    void run_async(Work work, Completion completion);

    // 测量一段文本在指定字体 / 字号 / 粗细下的视觉宽度 (logical px,跟
    // RectF 同坐标系)。给富文本编辑 widget 算精确光标位置 / 鼠标 hit-test。
    // text 是 UTF-8;font_family 空字符串走 jtUI 默认 ("Segoe UI")。
    // 失败 (DWrite 未初始化 / 无效字体) 返回 0.0F。
    [[nodiscard]] float measure_text_width(const std::string& text,
                                            const std::string& font_family,
                                            float font_size,
                                            bool bold = false) const;

private:
    // run_async 用的非模板内部:管 worker thread 计数,提供 enqueue + wait 接口。
    void register_async_worker();
    void release_async_worker();

private:
    struct ShortcutEntry {
        ShortcutId id;
        Shortcut shortcut;
    };
    std::vector<std::unique_ptr<Window>> windows_ {};
    std::vector<ShortcutEntry> shortcuts_ {};
    ShortcutId next_shortcut_id_ {1};
    // pending_callbacks_ 跨 worker thread 写、UI thread 读 → 必须 mutex。
    // 之前没锁是 latent bug,worker 完成 push_back 与 UI drain 的 swap 会
    // 同时改 vector → 数据 corruption / crash。
    mutable std::mutex pending_mu_ {};
    std::vector<std::function<void()>> pending_callbacks_ {};
    // run_async in-flight tracking:析构时等到 0 才返回。
    std::atomic<int> in_flight_workers_ {0};
    std::mutex worker_done_mu_ {};
    std::condition_variable worker_done_cv_ {};
};

template <typename Work, typename Completion>
inline void Application::run_async(Work work, Completion completion) {
    register_async_worker();
    // 不能在 lambda 里把 *this(Application 引用)拷贝(它 noncopyable),所以传 raw
    // pointer。Application 析构会等到 in_flight=0,所以 worker 内部 *this 一定有效。
    Application* self = this;
    std::thread([self, work = std::move(work),
                 completion = std::move(completion)]() mutable {
        try {
            auto result = work();
            // 把 completion + 结果包成 closure post 回 UI thread。result 必须可拷贝
            // 或可移动到 lambda 捕获(C++20 lambda init capture)。
            self->post([completion = std::move(completion),
                         result = std::move(result)]() mutable {
                completion(std::move(result));
            });
        } catch (...) {
            // work 抛异常:swallow,不调 completion。生产代码 work 应自己 try/catch
            // 把异常映射成 result.ok=false。
        }
        self->release_async_worker();
    }).detach();
}

}  // namespace hui
