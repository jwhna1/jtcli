# jtUI 文本类 widget 开发 checklist

写或改"自管文本输入 / 选区 / 光标"的 widget 时,逐条对照本文档。每一条都对应至少一次踩坑,跳过任意一条都有较高概率把同样的 bug 再写一遍。

适用对象:`TextInput`, `TerminalView`, `EditorView`, `FindBar`, 以及后续的多行编辑器 / Diff Viewer / 查找替换栏等。

---

## 一、坐标系统:三条路径必须用同一套实测坐标

文本类 widget 至少存在三条独立路径需要把"行内 byte 偏移"换算成像素 x:

| 路径 | 用途 | 不准的后果 |
|---|---|---|
| **选区背景** | `fill_rect` 高亮区 | 行尾几个字漏盖 / 多盖 |
| **光标竖线** | `fill_rect` 1.5px 竖线 | 光标位置跟实际字符错位 |
| **鼠标 hit-test** | 反查"点击落到第几个 byte" | 点击位置和落入的 col 错位 |

三条路径**必须**使用 `jtui::Application::measure_text_width(prefix, font, size, bold)`,**严禁** cell-based 估算(例如 `kCellW * char_count`)。

文字 paint 内部走 DirectWrite advance,跟 `measure_text_width` 同源;cell 估算用的是手填常量(Cascadia Mono 13.5pt 实测 ASCII advance 是 ~7.x px,常见估算用的 6.875 差零点几像素),**一行 80 字累积偏差 10-20 px,刚好是行尾两三个字宽度**。

```cpp
// ✓ 正确:三路统一,measure 实测
float visual_x_for_byte(const std::string& line, int byte_pos) {
    auto* app = jtui::Application::instance();
    if (app == nullptr || byte_pos <= 0) return 0.0F;
    const int limit = std::min(byte_pos, static_cast<int>(line.size()));
    return app->measure_text_width(
        line.substr(0, limit), kFont, kSize, /*bold=*/false);
}

// ✗ 错误:cell 估算,跟文字 paint 错位
float visual_x_for_byte_bad(const std::string& line, int byte_pos) {
    float vx = 0;
    for (int bp = 0; bp < byte_pos; ) {
        bp += (line[bp] < 0x80) ? (vx += kCellW, 1)
                                 : (vx += 2 * kCellW, 3);
    }
    return vx;
}
```

**font / size / bold 在 widget 内抽常量**,三条路径共用一份。任何一处改了字号,另外两处必须同步。

---

## 二、UTF-8 边界:删除 / 光标移动只动整字符

`std::string` 内部是 UTF-8 字节,但**逻辑操作必须以 codepoint 为单位**。删除 1 字节会切断 multi-byte 序列,产生畸形 UTF-8,后续 `measure_text_width` / `draw_text` 行为未定义。

提供以下两个工具函数(本框架后续会提到 `hui/text/utf8.hpp`):

```cpp
// byte_pos 处或之前的最近一个 codepoint lead byte 的位置
static int utf8_prev(const std::string& s, int byte_pos) {
    if (byte_pos <= 0) return 0;
    int i = byte_pos - 1;
    while (i > 0
           && (static_cast<unsigned char>(s[i]) & 0xC0u) == 0x80u) {
        --i;
    }
    return i;
}

// byte_pos 处的 codepoint 之后的下一个 lead byte 位置
static int utf8_next(const std::string& s, int byte_pos) {
    const int n = static_cast<int>(s.size());
    if (byte_pos >= n) return n;
    int i = byte_pos + 1;
    while (i < n
           && (static_cast<unsigned char>(s[i]) & 0xC0u) == 0x80u) {
        ++i;
    }
    return i;
}
```

Backspace / Delete / 左右光标移动**永远**用 `[utf8_prev(line, cur), cur)` 或 `[cur, utf8_next(line, cur))` 范围,不要硬编码 `cur-1` / `cur+1`。

---

## 三、选区模型:MouseDown 不要立刻设 anchor

最经典的踩坑(2026-05-15 用户报告"BS 把后面的标点吃掉"):

```
MouseDown: sel_anchor = cur = N           # 看着 anchor==cur, has_sel=false
按 BS #1:  backspace_() 改 cur 到 N-1
           但 sel_anchor 还停在 N         # anchor != cur → has_sel = TRUE!
按 BS #2:  has_sel=true → delete_selection_()
           删 [N-1, N) → 吃掉光标右边一位
```

**根本问题**:鼠标和键盘都能改 cur,但 anchor 只在鼠标路径设置 → 键盘改 cur 时 anchor 不同步 → 形成隐式选区 → 下一次"删字符"操作误判走 `delete_selection_`。

### 正确的做法

```cpp
// MouseDown(左键,target phase):
cur_row_ = clicked_row;
cur_col_ = clicked_col;
clear_selection_();                   // anchor 一律 -1
mouse_selecting_ = true;
mouse_press_pt_ = m->position;        // 暂存 click 像素位置
mouse_press_row_ = clicked_row;       // 暂存 click 时算出的 col
mouse_press_col_ = clicked_col;
mouse_dragged_ = false;
```

```cpp
// on_mouse_move (jtUI dispatcher 按住后直派, 见第四条):
if (!mouse_selecting_) return;
if (!mouse_dragged_) {
    const float dx = p.x - mouse_press_pt_.x;
    const float dy = p.y - mouse_press_pt_.y;
    if (dx*dx + dy*dy < kDragThresholdSq) return;  // 4px² = 16
    mouse_dragged_ = true;
    sel_anchor_row_ = mouse_press_row_;            // 真正开始拖,设 anchor
    sel_anchor_col_ = mouse_press_col_;
}
// update cur 到 mouse 当前位置...
```

```cpp
// MouseUp:
mouse_selecting_ = false;
// 不需要额外 clear:mouse_dragged_=false 时 anchor 一直是 -1,无选区
```

**关键不变量**:`sel_anchor_row_ = -1` ⟺ 无选区。任何路径(键盘 / 鼠标 / 程序触发)**改 cur 而不显式扩展选区**时,必须 `clear_selection_()`。包括但不限于:

- Backspace / Delete (`case 0x08`, `case 0x2E`)
- 方向键(`case 0x25`/`0x27`/`0x26`/`0x28`,Shift 修饰待 jtUI 暴露后再做扩选)
- Home / End / PgUp / PgDn
- 字符输入(`insert_codepoint`,**先** `delete_selection_` **后**插入,不需要 clear,delete 内部已清)

`delete_selection_` 内部最后一步必须 `clear_selection_()`,杜绝调用者忘清。

---

## 四、事件路由:拖动逻辑挂 `on_mouse_move`,不挂 `on_event`

jtUI `EventDispatcher::dispatch_pointer_move` 在按住状态下**直接虚函数调用** `widget->on_mouse_move(point)`,**不**走 `on_event` 三阶段链。

```cpp
// ✓ 正确:拖选 / 滚动条拖动 / 任何 drag 状态机都写在 on_mouse_move
void on_mouse_move(jtui::PointF p) override {
    if (sb_dragging_) { /* 滚动条拖动 */ return; }
    if (!mouse_selecting_) return;
    /* 更新 cur 到 p ... */
}

// ✗ 错误:写在 on_event 里的 MouseMove 分支(按住时根本走不到)
bool on_event(jtui::Event& ev) override {
    if (auto* m = std::get_if<MouseEvent>(&ev)) {
        if (m->kind == MouseMove) { /* 永远不会触发 */ }
    }
}
```

非按住状态的 hover / MouseMove 走 `on_event` 的 Target 阶段,Widget 默认 `on_event` 会路由到 `on_mouse_move`(参见 `widget.hpp` 默认实现)。

---

## 五、UI 颜色冲突:选区色 vs 当前行 highlight

如果"当前光标行高亮"和"选区背景"用同一主题色(常见是 `accent_soft`),两者叠加会让用户拖选时**分不清当前停留行 vs 选中行**。

修复策略二选一:

1. **有选区时不画当前行 highlight**(最简单,推荐):
   ```cpp
   if (row_idx == cur_row_ && sel_anchor_row_ < 0) {
       ctx.fill_rect(/* current line bg */);
   }
   ```

2. **两套色**:当前行用更弱的 `bg_surface_alt`,选区用 `accent_soft`。需要扩主题色 token。

行末右边界**减去 `kScrollbarW`**,避免高亮压到滚动条让 thumb 看不清:

```cpp
ctx.fill_rect(jtui::RectF{br.x + num_w, y,
                          br.width - num_w - kScrollbarW, kLineH},
              c.accent_soft);
```

跨行选区"中间行"的右边界处理:文字末尾 `+8px` padding 暗示"到行尾"(`x1 += 8.0F`),**不要**扩到整行 right boundary —— 用户期望看到的是"选了这一行内容",不是"涂满了背景"。

---

## 六、后台线程的异常 + Mutex 嵌套

文本 widget 常常有"加载 / 保存"异步路径(sftp 读、http 下载、本地文件 IO)在 worker 线程里跑。worker 线程的 lambda 顶层**必须** try/catch,否则任何异常(`std::mutex::lock` 抛 `std::system_error`、`std::bad_alloc`、第三方库的 `throw`)逃逸到 `std::thread` 边界 → `std::terminate` → `abort` → SIGABRT。crash_handler 会落 .dmp,但用户体验是"按 Ctrl+S 程序闪退"。

```cpp
// ✓ 推荐写法
std::thread([sess, path, content]() {
    try {
        sess->ssh().sftp_write_file(path, content);
        /* ... post 回 UI 线程 ... */
    } catch (const std::exception& e) {
        LOG_ERROR(std::string{"save worker exception: "} + e.what());
        /* post error 回 UI 线程显示给用户 ... */
    }
}).detach();
```

**非递归 mutex(`std::mutex`)严禁同线程嵌套 lock**。跟[[sftp_op_mu_no_reentry]] / [[sink_callback_no_lock]] 两条记忆一脉相承:一个 public 接口持锁期间调另一个会再 acquire 同把锁的 public 接口,直接 `resource_deadlock_would_occur` → terminate。

抽内部 `xxx_unlocked` helper 假设调用者已持锁,public 入口 `xxx` 自己持锁后委托给 unlocked 版本。

---

## 七、生命周期:EditorState 单例 signal → rebuild

`EditorState` / `TransferState` 等全局单例的 `g_signal.emit()` 会触发 `main.cpp` 的 `rebuild()` → 销毁旧 widget 重建新 widget,**`cur_row_` / `cur_col_` / 滚动位置等本地状态全部丢失**。

策略:

- **高频改 buffer 路径**(逐字符输入 / 删除)用 `set_content` —— 内部**不** emit signal,只更 g_dirty,EditorView 自己 mark_dirty 重画即可。
- **结构变更**(open / close / save 完成 / 错误)才 emit signal,触发 rebuild 让其它 widget(标题栏 / 状态栏)同步。

构造函数从 state 重新 load:

```cpp
EditorView(...) {
    load_lines_from_state_();   // 拿 EditorState::content() 切行
    // cur_row_ / cur_col_ 等本地状态从 0 开始,因为旧 widget 已死。
}
```

`tick()` 里如果检测到 `!EditorState::dirty()` 且 local 不等 state,做一次 reload + clamp cur(用户在别处改了 content)。

---

## 八、IME / 中文输入

`jtUI` 的 `Widget::on_event` 默认会把 `TextInputEvent` 转到旧虚函数 `on_text_input(char)` —— 但只取 `code_point & 0xFF`,**中文(code_point > 0xFF)整体丢弃**。

文本 widget **必须 override `on_event`** 自己处理 `TextInputEvent`,拿完整 `char32_t`,然后 UTF-32 → UTF-8 编码写进 buffer。

```cpp
bool on_event(jtui::Event& ev) override {
    if (auto* text = std::get_if<jtui::TextInputEvent>(&ev)) {
        if (base.phase == jtui::EventPhase::Target) {
            insert_codepoint_(text->code_point);  // 自管 UTF-8 编码
            return true;
        }
    }
    /* KeyEvent / MouseEvent 分支... */
    return jtui::Widget::on_event(ev);  // 其它事件交给默认
}

void insert_codepoint_(char32_t cp) {
    if (cp == '\n') { insert_newline_(); return; }
    if (cp == '\t') { insert_chars_("    "); return; }
    if (cp < 0x20) return;  // 0x08 (BS) / 0x7F (DEL) 之类不走这里
    // UTF-32 → UTF-8 拼字节,line.insert ...
}
```

**注意**:Backspace 在 Windows 上同时产生 `WM_KEYDOWN(VK_BACK)` + `WM_CHAR(0x08)`。两条路径都会进 widget:
- `KeyDown(0x08)` → `on_key_down` → 我们 backspace_ ✓
- `TextInput(0x08)` → `insert_codepoint_(0x08)` → `cp < 0x20` 直接 return ✓

不会双删,但**前提是** `insert_codepoint_` 正确过滤 control char,**且** `on_key_down` 处理完返回 true(`base.handled=true` 由 widget.hpp 默认 on_event 同步)。

如果 widget 想自己拦 IME 候选条位置,override `ime_caret_position()` 返回光标客户区坐标,jtUI 会在 `WM_IME_STARTCOMPOSITION` 把输入法候选框定位过去。

---

## 九、Ctrl 修饰键的接管路径

`Ctrl+A` / `Ctrl+C` / `Ctrl+V` / `Ctrl+X` / `Ctrl+S` / `Ctrl+Z` 等典型快捷键,**应在 `on_event` 的 KeyEvent 分支里(Target / Bubble 两阶段都试)处理**,不在 `on_key_down(vk)` 里(后者拿不到 modifier)。

```cpp
if (auto* key = std::get_if<jtui::KeyEvent>(&ev)) {
    if (key->kind == jtui::EventKind::KeyDown
        && (base.phase == jtui::EventPhase::Target
            || base.phase == jtui::EventPhase::Bubble)
        && key->ctrl) {
        switch (key->key_code) {
        case 'A': select_all_(); base.handled = true; return true;
        case 'C': copy_selection_(); base.handled = true; return true;
        /* ... */
        }
    }
}
```

**注意全局 shortcut 拦截**:`Application::register_shortcut` 在 `WM_KEYDOWN` 路径上 `try_invoke_shortcut` 先于 widget dispatch。一旦注册了 `Ctrl+V`,widget 的 `on_event` 永远收不到 `Ctrl+V` 的 `KeyEvent` —— 全局 shortcut 必须在 callback 内显式分发到当前 focused widget 的 public 方法。

`main.cpp` 已有先例:`Ctrl+V` 全局 shortcut → find_focused → 如果是 EditorView 调 `external_paste_clipboard()`,如果是 TextInput 调 `append_char`。

---

## 十、自检列表(写完 widget 跑一遍)

- [ ] 全选(`Ctrl+A`)后高亮覆盖每行**完整文字宽度**,无行尾漏盖
- [ ] 鼠标从行尾向左拖到行首,高亮覆盖整行,无尾部漏盖
- [ ] 鼠标单击后(不拖)按 Backspace 10 次,**每次只删左边一个字符**,不吃右边
- [ ] 纯键盘 Backspace 10 次,光标向左移动,无吃后字符
- [ ] 中文 / 中英混合 / Emoji(4-byte UTF-8)删除都正常,无畸形 UTF-8
- [ ] 拖选时**有选区**的状态下,"当前光标行 highlight" 不画,选区色清晰
- [ ] Ctrl+S 保存,worker 线程 sftp 操作过程中按 Ctrl+S 不会双触发崩溃
- [ ] 关闭未保存文件,弹保存确认对话框
- [ ] 鼠标 down 后微微抖动 < 4px,**不**形成隐式选区
- [ ] DPI 1.0 / 1.25 / 1.5 / 2.0 下选区高亮、光标、点击三处对齐
- [ ] IME 中文输入候选框跟随光标位置

---

## 后续框架沉淀路线

本 checklist 是 **Level 0** 沉淀。计划路线:

| Level | 内容 | 位置 |
|---|---|---|
| 0 | 本文档 | `jtUI-v1.0-rc/docs/text-widget-checklist.md` |
| 1 | `hui/text/utf8.hpp`(utf8_prev / utf8_next)<br>`hui/text/monospace_metrics.hpp`(visual_x_at_byte / locate_col_at_x) | `jtUI-v1.0-rc/runtime/text/` |
| 2 | `hui::text::SelectionModel`(anchor/cur 双指针)<br>`hui::input::TextDragSelector`(MouseDown/Move/Up 状态机 + 阈值) | 同上 |
| 3 | `hui::widgets::CodeEditor` / `MultiLineTextArea` 通用 widget | `jtUI-v1.0-rc/widgets/text/` |

Level 1 / 2 / 3 实施时本 checklist 升级为对应组件的设计依据 + API 文档。
