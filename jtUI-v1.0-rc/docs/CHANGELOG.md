# jtUI Changelog

> 记录 v1.0-rc 之后由 consumer (jtcli) 驱动的 API 扩展。每条说明动机 +
> 接口 + 兼容性。

---

## 2026-04-28

### `Application::instance()` — 进程级 current Application 访问器

**动机**：consumer widget 的 `on_click` callback 想 `app.post(...)` 把
副作用推迟到 dispatch 栈展开之后,但 widget 自己无法干净地拿到
Application 引用 —— 持 raw pointer 会跨 widget rebuild dangling,持
shared_ptr 又跟 jtUI 现有 Application 生命周期模型 (host-owned 单例)
不匹配。

**典型场景**:`ContextMenu::on_click` 把 item callback 走 `app.post()`
推迟。如果 inline 调 callback,callback 内部开 Win32 模态 (file picker
等) 会嵌套泵主线程消息队列,把当前 dispatch 之前 posted 的 set_content
rebuild 当场抽出来执行,销毁正在 on_click 上的 *this widget,callback
返回后 dispatcher 用 dangling 指针 → UAF。post 让 callback 在所有
posted rebuild drain 完之后才跑。

**API**:

```cpp
class Application {
public:
    Application();          // 改为非 default,内部 store this 进 atomic
    ~Application();         // CAS clear (多实例 LIFO 友好)
    static Application* instance() noexcept;
};
```

返回当前活着的 Application;没有 (还没构造或已析构) 返回 nullptr。多
实例并存时返回最后构造、还没析构的那个 (最常见的 single-app 场景下
等价于全局)。

**实现**:`std::atomic<Application*>` 在匿名 namespace,ctor store /
dtor compare_exchange_strong。

**兼容性**:Application 构造从 `= default` 改成显式 body,但接口和
ABI 不变。consumer 不强制使用 instance(),原有 `app.post(...)` 直接
调用仍然有效。

### `Window::set_focused_widget(Widget*)` — public focus API

**动机**:overlay (右键菜单 / find bar / 模态对话框) 关闭后会 rebuild,
`Window::set_content` 把 `focused_widget_` 重置成 nullptr。结果用户
右键选「粘贴」、Esc 关 find bar 之后,再按键盘什么都没反应,得鼠标
重新点终端。CLI 工具这种"粘贴后保留输入态"的预期跟这个行为冲突。

**API**:

```cpp
void Window::set_focused_widget(Widget* widget) noexcept;
```

跟内部 `EventDispatcher::set_focus` 同步:旧 widget set_focused(false),
新 widget set_focused(true)。

**用法**:overlay close-rebuild slot 里 `app.post(refocus_lambda)` —
利用 `pending_callbacks_` FIFO drain,这条 post 排在 rebuild 的
set_content post 后面,新 widget 树挂上时找到目标 widget 调
set_focused_widget。

### `Widget::wants_tab()` — focused widget 自己消费 Tab

**动机**:VK_TAB 默认走 application 焦点循环 (advance_focus)。但终端 /
编辑器 / IDE 风格的多行 TextArea 想把 Tab 当字符消费 (shell 补全 /
插入缩进)。原 jtUI v1 简化处理:Tab 不传给 widget。

**API**:

```cpp
class Widget {
public:
    [[nodiscard]] virtual bool wants_tab() const noexcept {
        return false;
    }
};
```

**调用约束**:application 在 WM_KEYDOWN VK_TAB 时只 query 当前
**focused widget** 的 wants_tab —— 非 focused widget 即便 returns true
也不影响 Tab 行为。这跟 IME 的 text_input 路径同源:Tab 字符化是
widget-local 的语义选择。

**dispatcher 行为**:

```cpp
// application.cpp WM_KEYDOWN
if (wparam == VK_TAB) {
    Widget* focused = WindowRuntimeAccess::focused_widget(*window);
    if (focused != nullptr && focused->wants_tab()) {
        // fall through 到 dispatch_key_down,把 Tab 派发给 widget
    } else {
        EventDispatcher::advance_focus(state, root, /*reverse=*/shift);
        return;
    }
}
EventDispatcher::dispatch_key_down(state, VK_TAB, ...);
```

**兼容性**:默认 returns false,所有现有 widget 行为不变。新增 widget
按需 override。

**典型用法** (consumer 侧):

```cpp
class TerminalView : public jtui::Widget {
public:
    bool wants_tab() const noexcept override {
        return enabled() && session_ != nullptr;
    }
    // on_event KeyDown 收到 VK_TAB 后:
    //   shift → "\x1b[Z" (CSI Z = back-tab)
    //   no shift → "\t"
    // 写进 ssh channel,远端 shell 自己做补全。
};
```
