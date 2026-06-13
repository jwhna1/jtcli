#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include "hui/foundation/geometry.hpp"
#include "hui/object/widget.hpp"
#include "hui/property/signal.hpp"
#include "hui/render/paint_context.hpp"

namespace hui {

struct WindowOptions {
    std::string title {"jtUI"};
    SizeF size {1280.0F, 720.0F};
    bool resizable {true};
    bool frameless {false};
    // Center the window on the active monitor's work area at startup. When
    // false the OS picks via CW_USEDEFAULT (often top-left or staircased
    // off the previous app's window).
    bool center_on_screen {false};
};

class Window {
public:
    explicit Window(WindowOptions options);

    [[nodiscard]] const WindowOptions& options() const noexcept;
    [[nodiscard]] const std::string& title() const noexcept;
    [[nodiscard]] bool visible() const noexcept;
    [[nodiscard]] Widget* content() const noexcept;

    void set_title(std::string title);
    void set_visible(bool visible) noexcept;
    void set_content(std::unique_ptr<Widget> root);

    // 程序化把焦点钉到 widget 上(模仿 EventDispatcher::set_focus 的旧→新切换:
    // 给旧 focused 发 set_focused(false),换 pointer,新 focused 发 set_focused(true))。
    // 用途:set_content 重建后焦点会被清成 nullptr —— 调用方(菜单/对话框关闭、find
    // bar 退出等)需要把焦点显式还给主 widget,否则 keystroke 落空,用户得多点一次。
    // 传 nullptr 等价于"取消焦点"。
    void set_focused_widget(Widget* widget) noexcept;

    // 把 window 缓存的 hover / press / focus widget 指针清成 nullptr,并
    // (Win32)释放鼠标 capture。用于宿主进入 OS 主动接管的 modal 流程之前(典型:OLE
    // DoDragDrop 阻塞 UI 线程 16+s,期间 ole 拦截了 LBUTTONUP,我们 wndproc
    // 永远收不到 → state.pressed / state.hovered 长期残留;同时 modal 内仍
    // 有 WM_TIMER / WM_PAINT 转发,可能触发 widget 树重建 → 残留指针变悬空
    // → modal 结束后第一个 WM_MOUSEMOVE 走 dispatch_pointer_move 触碰悬空
    // vtable,在 propagate_subtree_dirty 的 dynamic_cast 处 UAF terminate)。
    //
    // 语义两阶段(供宿主分别调用):
    //   - safe_to_deref=true (modal 进入前):此时 widget 指针绝对有效,先给
    //     当前 hovered/pressed 发 set_hovered(false)/set_pressed(false) 把
    //     视觉态归零,再把指针置空。
    //   - safe_to_deref=false (modal 退出后):指针可能已悬空,只置空不解
    //     引用,纯兜底。
    // focused 也清掉 — modal 期间 IME / 快捷键 / rebuild 都可能经过焦点
    // 路径,旧 focused 指针一旦跨 widget tree rebuild 保留下来同样会悬空。
    void reset_pointer_state(bool safe_to_deref) noexcept;

    [[nodiscard]] class Application* application() const noexcept { return application_; }

    // 当前 window 的 DPI 缩放因子 (96 DPI = 1.0,125% = 1.25,150% = 1.5)。
    // widget 想自己做精确文本测量(光标定位等)时需要这个值跟 paint 路径
    // 对齐:jtUI 的 replay_paint_commands 内部 scaled_command 把 font_size
    // 乘 scale,而 D2D render target 硬编码 96 DPI,所以 widget 视觉宽度 =
    // measure(in 96 DPI) * scale。
    [[nodiscard]] float dpi_scale() const noexcept { return dpi_scale_; }

    // window 客户区尺寸变化(WM_SIZE / 最大化 / 拖动 resize handle)时 emit。
    // host 监听这个 signal 重新 build content tree(传新 size),让所有 widget
    // 按新窗口大小排版。Linux 没 GUI loop,这个 signal 不会触发。
    [[nodiscard]] Signal<SizeF>& on_resized() noexcept { return resized_; }

    // WM_CLOSE 拦截 handler。设置后,关闭按钮 / Alt+F4 / 系统菜单关闭 都会
    // 先调 handler:返回 true → 真正关 (DestroyWindow);返回 false → 静默
    // 不关。典型用途:有未保存数据 / 活跃连接时弹 ConfirmDialog 二次确认。
    //
    // 重入保护:host 在 confirm 确认后调 confirm_close() 设 force flag,
    // 然后 PostMessage(WM_CLOSE) 重触发关闭;handler 内部检测 force flag
    // 后直接放行不再弹窗。
    void set_close_handler(std::function<bool()> handler) noexcept {
        close_handler_ = std::move(handler);
    }
    [[nodiscard]] const std::function<bool()>& close_handler() const noexcept {
        return close_handler_;
    }
    // host 在 confirm 弹窗 OK callback 里调:set 一次性 force flag,下次
    // WM_CLOSE 时 application 内部检测 flag 放行,然后清掉 flag。
    void confirm_close() noexcept {
        force_close_.store(true, std::memory_order_relaxed);
    }
    [[nodiscard]] bool consume_force_close() noexcept {
        return force_close_.exchange(false, std::memory_order_relaxed);
    }
    // 主动触发关闭:内部走 PostMessage(WM_CLOSE) 进 wndproc,会再次走
    // close_handler / force_close 那一套(消费一次 force 就放行)。配合
    // confirm_close() 使用:host confirm OK 后 confirm_close() + request_close()
    // → wndproc 收到 WM_CLOSE → consume_force_close() 返回 true → DestroyWindow。
    void request_close() noexcept;

private:
    friend class Application;
    friend struct WindowRuntimeAccess;

    class Application* application_ {nullptr};
    WindowOptions options_;
    std::unique_ptr<Widget> content_ {};
    bool visible_ {true};
    void* native_handle_ {nullptr};
    void* back_buffer_dc_ {nullptr};
    void* back_buffer_bitmap_ {nullptr};
    void* back_buffer_old_bitmap_ {nullptr};
    int back_buffer_width_ {0};
    int back_buffer_height_ {0};
    float dpi_scale_ {1.0F};
    float arranged_width_ {0.0F};
    float arranged_height_ {0.0F};
    bool animation_timer_active_ {false};
    bool deferred_repaint_pending_ {false};
    Widget* hovered_widget_ {nullptr};
    Widget* pressed_widget_ {nullptr};
    Widget* focused_widget_ {nullptr};
    // 跨帧复用的 PaintContext —— 每帧 clear() 保留 capacity，无分配。
    PaintContext paint_context_ {};
    // QueryPerformanceCounter 上次 tick 时间戳，用来算真实 delta（替代硬编码 1/60）
    std::int64_t last_tick_qpc_ {0};
    Signal<SizeF> resized_ {};
    std::function<bool()> close_handler_ {};
    std::atomic<bool> force_close_ {false};
};

}  // namespace hui
