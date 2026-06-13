# jtUI 设计文档 vs 代码现状差异清单

- 时间：2026-04-25（轮次 1：脏冒泡 + on_event 三阶段；轮次 2：Tabs 键盘 / Dialog 模态 / TextInput 选区；轮次 3：RealtimeSource 高频通道 + RealtimeCanvas 绑定 + VideoPlayer stable texture id；轮次 4：Timeline / LevelMeter 落地 + 组件级 TokenOverride + Checkbox/Switch/Slider 键盘 + disabled 收尾；轮次 5：platform/win32 层独立 + jtui:: 公共 API facade + c_api 补齐；轮次 6：Toolbar / Dropdown / Popover 三件常规 widget 落地 已落地）
- 作者：曾能混 <jwhna1@gmail.com>
- 维护：jtai 团队

## 0. 目标与方法

把根目录四份设计文档（5760 行）与当前 runtime / widgets / ffi 实际落地情况对齐，输出一份"已落地 / 部分 / 未落地 / 代码超出 spec"的清单，用于后续路线图决策。

每一条用以下标签：

- [已落地]：spec 指定的能力，代码里有等价实现。
- [部分]：能力存在但覆盖度不全或接口尚未完整。
- [未落地]：spec 里有明确定义，代码里目前没有。
- [超出]：代码已经做了但 spec 没写，需要回填 spec 或评估是否保留。

锚点格式用 `path[:line]`。数据基线：commit `fd3600f`（2026-04-25）。

## 1. 整体架构分层（v1_spec §5 / plan §5）

- [已落地] Host App -> Public API -> Runtime Core -> Paint Graph -> Renderer Backend 这条五层骨架：对应 `examples/gallery` -> `ffi/c_api` + `runtime/app` -> `runtime/{foundation,object,property,layout,event,render,theme,media}` -> `PaintContext` -> Win32/D2D/DirectWrite 后端。
- [已落地] Public API 层：`api/include/jtui/jtui.hpp` 顶层 facade 暴露 50+ 公共类型在 `jtui::` 命名空间下，namespace alias `jtui::theme = hui::theme`。INTERFACE library `jtui::api` 聚合所有 hui:: 模块 link，host / examples / 未来 binding 层 link 一个 target 即可。examples/gallery 已切换到 jtui:: 命名空间 + `#include "jtui/jtui.hpp"` 单入口。
- [未落地] Renderer Backend 没接 SDL3 + Skia。当前 `runtime/app/src/application.cpp` 直接走 Win32 + Direct2D + DirectWrite（GDI+ 已退出），是过渡实现。spec §3 指定 SDL3 + Skia 为 V1 技术栈，这是本仓库**最大的一条缺口**；是否仍走 SDL3+Skia 取决于是否要扩 macOS。

## 2. 模块依赖规则（v1_spec §7 / bootstrap §7）

- [已落地] foundation 不依赖上层；object 依赖 foundation；property/layout/event/render 依赖 foundation（+ object，在事件系统引入之后）。
- [已落地] widgets/* 依赖 runtime 不反向。
- [超出] `hui::event` 现在依赖 `hui::object`（因 EventDispatcher 需访问 Widget），这不在 spec 默认依赖图里，需要在 v1_spec §7 回填。
- [已落地] 顶层 `platform/win32/` 目录建立（spec §5 layer 分离）：媒体后端（MF + WASAPI + COM RAII）已整体搬到 `platform/win32/src/media/` + `platform/win32/include/hui/platform/win32/com_ptr.hpp`。新建 `hui::platform_win32` 静态库，runtime/app 在 WIN32 时 link 它，让 factory_win32.cpp 提供的 create_video_decoder/audio_decoder/audio_output 强符号取代 runtime/media 的 null fallback（null fallback 用 `#if !defined(_WIN32)` 卡掉，保证链接顺序无歧义）。Linux native 不参与 platform/win32 编译。
- [部分] `application.cpp` 的 Win32 渲染代码（D2D + DirectWrite + WndProc + 1700 行）仍塞在 `runtime/app/src/`，未拆出。决策：与 Skia 接入 / macOS 适配高度耦合（同一片代码要重写），合并到那一轮做更省事，独立拆没收益。当前 platform 层目录骨架就位，等触发再迁。

## 3. 核心对象模型（v1_spec §8 / plan §7 / bootstrap §12-15）

- [已落地] `Node`(`runtime/object/include/hui/object/node.hpp`) / `Element` / `Widget`(`runtime/object/include/hui/object/widget.hpp`) 三层。
- [已落地] `Application` / `Window`(`runtime/app/include/hui/app/application.hpp`)。
- [已落地] DirtyFlags 四象（Structure/Layout/Paint/ContentStream-不使用，但 enum 里留了）。`runtime/object/include/hui/object/dirty_flags.hpp`。
- [部分] `Widget` 新加了 `measure/arrange` 两个虚函数，但 spec §12 完整布局系统（LayoutNode/measure-pass/arrange-pass/约束模型）只是最小雏形。
- [部分] `ComponentView`（`runtime/app/include/hui/app/component_view.hpp`）只有最小骨架（root widget + string_properties map），spec 期望它承载 DSL 实例化语义未实现。

## 4. 脏标记与失效传播（v1_spec §9 / plan §8）

- [已落地] `DirtyFlags` 枚举 + `mark_dirty` + `clear_dirty`。
- [已落地] `application.cpp` 的脏遍历合并：`dirty_bounds_widget_tree` / `has_dirty_widget_tree` 已做 invalidate rect 合并与大面积 defer repaint。
- [已落地] 脏标记沿父链冒泡（`Element::mark_dirty` → `propagate_subtree_dirty`）。设计：每个 Element 维护两位摘要 `dirty_flags_`（自身脏）和 `subtree_dirty_`（子树脏的并集，不含自己），`mark_dirty` 把 flags 沿 parent 链 OR 进祖先的 `subtree_dirty_`，遇到已包含目标 flag 的祖先早停。`clear_dirty_widget_tree` 整树清完后同步清 `subtree_dirty_`。`has_dirty_widget_tree` / `dirty_bounds_widget_tree` 用摘要做剪枝，clean 子树整体跳过递归。`Element::on_child_added` 也会把新子树带来的 dirty 摘要冒到自身（处理新挂节点的 Structure dirty）。
- [部分] `ContentStream` dirty 没有生产者（没有 `RealtimeSource<T>`）也没有消费者（没有独立高频通道），属于 spec 声称的"四类更新分离"里**第四类没落地**。

## 5. 属性系统（v1_spec §10 / bootstrap §19）

- [已落地] `Property<T>` + `Signal<...>` + `Command`（`runtime/property/`）。
- [部分] `Property<T>` 只有 set/get/changed，没有 spec §10.3 里的"计算属性 / 依赖追踪 / binding 网"。目前 Button/TextInput 层靠手工 Signal 订阅。
- [已落地] `RealtimeSource<T>` 抽象基类 + `LatestValue<T>` single-slot snapshot + `RealtimeRingBuffer<T>` 环形缓冲（`runtime/property/include/hui/property/realtime_source.hpp`）。每个实现暴露 atomic `generation()`，consumer widget 在 tick 里比较与上次的 generation 决定是否 mark paint dirty —— **producer publish 不触发主 dirty 传播**，consumer 自己 sample 自然限流到 tick 频率（典型 60Hz），实现 spec §14.3 "高频通道与主 dirty 流量分离"的核心约定。原 `hui/media/realtime_source.hpp` 改为转发头（搬到 `runtime/property` 因为这是通用基础设施，不只媒体用）。

## 6. 事件系统（v1_spec §11 / bootstrap §23）

- [已落地] `EventDispatcher`（`runtime/event/`）做命中测试、hover/press/focus 状态机、press capture。
- [已落地] event 数据类型（`EventKind`/`EventPhase`/`MouseEvent`/`KeyEvent`/`TextInputEvent`/`FocusEvent`/`Event` variant）下沉到 `runtime/object/include/hui/object/event.hpp`，原 `runtime/event/include/hui/event/events.hpp` 改为转发头（消除 Widget 反向依赖 hui::event 造成的循环）。
- [已落地] `Widget::on_event(Event&)` 统一入口：默认实现把 Target phase 的事件按 EventKind 路由到旧 `on_xxx` 虚函数（`on_click`/`on_press_changed`/`on_mouse_move`/`on_text_input`/`on_key_down`），现有 15+ widget 不改一行就能享受新分发链。想拦截事件的祖先 widget override `on_event` 后按 phase 判定 + `base.handled = true` 即可。
- [已落地] Capture → Target → Bubble 三阶段分发：`EventDispatcher::dispatch_event_along_path` 沿命中路径走三阶段，任意阶段 `base.handled = true` 终止后续分发。当前覆盖的事件链：MouseDown / MouseUp（press 链）、MouseClick（click 链，由 `application.cpp::activate_widget` 在 window_action 优先级判定后触发）、KeyDown / TextInput（沿 focused widget 的祖先链，`build_focus_path` 自动沿 parent 走到 root）。
- [已落地] `KeyEvent.shift / ctrl / alt` modifier 字段，`dispatch_key_down(state, key, shift, ctrl, alt)` 透传。`application.cpp` WM_KEYDOWN 抓 `GetKeyState(VK_SHIFT/VK_CONTROL/VK_MENU)` 填进去，TextInput 在 `on_event` 里读 `KeyEvent.shift` 决定是否扩选区。
- [已落地] **轮次 2**：用 on_event 链闭环 Tabs 键盘导航 + Dialog 模态拦截 + TextInput 选区/光标/方向键，验证轮次 1 设计的实际收益（详见 §13）。
- [部分] hover / press 视觉状态（`set_hovered` / `set_pressed`）由 dispatcher 直接设到目标 widget，不走三阶段（视觉状态属于目标 widget 自身属性，让祖先干预反而违反封装）。MouseMove / MouseLeave 暂未走三阶段链，spec §11 没明确要求 hover bubble，留作后续。
- [未落地] spec §11.3 要求的 gesture recognizer（tap/pan/hold/double-tap）未做。
- [未落地] IME composition / dead-key / ArrowKey 导航未处理。

## 7. 布局系统（v1_spec §12 / bootstrap §21）

- [已落地] `FlexBox`（`widgets/basic/include/hui/widgets/basic/flex_box.hpp`）：Row/Column、gap、padding、Align、Justify、Pixel/Fill 权重。
- [已落地] `Widget::measure(SizeF) / arrange(RectF)` 两遍布局接口。
- [部分] `runtime/layout/include/hui/layout/layout_types.hpp` 给的 `Length::Auto`（固有尺寸）、`Edges`、`LayoutDirection::Stack` 只有类型定义，没有真正的 Stack 实现。
- [未落地] spec §12 要求的约束布局（constraint-based anchor）或 Grid 没做。本次按 spec §12.4（"先做 Row/Column，稳定后再扩 Grid"）的方向走。
- [未落地] 布局沿脏标记冒泡触发 measure-invalidation（详见 §4）。

## 8. 绘制系统（v1_spec §13 / bootstrap §26）

- [已落地] `PaintContext`（`runtime/render/include/hui/render/paint_context.hpp`）抽象接口。
- [已落地] `DrawCommand` 命令队列 + 回放（`application.cpp::replay_paint_commands`），命令清单：FillRect / StrokeRect / FillRoundedRect / StrokeRoundedRect / FillEllipse / StrokeEllipse / Line / Text / DrawTexture（携带 PixelBuffer）。
- [已落地] 双缓冲 back buffer + 脏区合并 + 真 wall-clock delta（commit `fd3600f`），渲染后端从 GDI+ 全量迁移到 Direct2D + DirectWrite。
- [部分] spec §13.2 要求的 clip / path / gradient / shadow / blur 未支持；DrawTexture 的 `resource_id` 也只是 v1 占位（替 GPU 端 texture cache / Skia SkImage 留 key）。
- [未落地] Skia 后端（取决于是否走 macOS，见 §1）。

## 9. 多媒体 / 高频内容（v1_spec §14 / plan §9）

- [已落地] `runtime/media/`：`decoder.hpp`（统一解码接口）+ `frame_types.hpp` + `texture_handle.hpp` 抽象。
- [已落地] Windows 后端：Media Foundation 解码（`platform/win32/mf_decoder.cpp`） + WASAPI 共享模式输出（`platform/win32/wasapi_audio.cpp`） + 工厂 `factory_win32.cpp`。
- [已落地] Linux 走 `null_decoder.cpp` + NullAudioOutput，让 platform-neutral 单测和交叉构建保持绿。
- [已落地] 媒体组件落点：`AudioPlayer` / `VideoPlayer` / `VideoView` / `WaveformView` / `RealtimeCanvas` 头文件 + 实现。
- [已落地] `RealtimeSource<T>` + `LatestValue<T>` + `RealtimeRingBuffer<T>` 三件套（详见 §5）。
- [已落地] `RealtimeCanvas::bind_source<T>(RealtimeSource<T>*)` 走 spec §14.3 的高频通道：tick 检测 `source.generation()` 变化触发 `mark_dirty(Paint)`；绑定后 tick 始终返回 true 让 animation timer 保持 active，让 producer 在另一线程的 publish 能被主线程 60Hz sample。绑定可以与 `set_draw_callback` 并存（前者管"何时重画"，后者管"如何画"，画时从 source.latest() 取数据）。
- [已落地] `VideoPlayer` 用 stable texture id（构造时分配一次，buffer 每帧换 id 不变）—— 之前每帧 `g_texture_id.fetch_add` 一个新 id 是 bug，等同于告诉 renderer "这是新纹理"，未来 GPU registry cache 永远 miss。stop / set_source 清 buffer 但保留 id，让 renderer 知道是同一个 texture slot 内容更换。
- [部分] `TextureHandle` POD 在；VideoPlayer 用 stable id 为未来 GPU registry / Skia SkImage cache key 留前置。完整 GPU 端 cache + RAII 释放仍未做（P3 候选）。
- [已落地] **Timeline**（`widgets/media/include/hui/widgets/media/timeline.hpp`）：duration / playhead / markers，on_click 计算 x→time emit on_seek，on_key_down ←/→/Home/End 调 playhead，bind_position_source(RealtimeSource<double>*) 在 tick 自动同步 playhead（与 AudioPlayer / VideoPlayer 这种另一线程驱动 position 的场景对接）。
- [已落地] **LevelMeter**（`widgets/media/include/hui/widgets/media/level_meter.hpp`）：单通道 [0,1] 电平表，绿/黄/红三段（0.7 / 0.9 阈值），peak hold + 指数衰减，水平/竖直可切，bind_source(RealtimeSource<float>*) 与音频 producer 对接。多通道场景由调用方放多个 LevelMeter（v1 收敛）。
- 至此 spec 差异化组件四件套（VideoView / WaveformView / Timeline / LevelMeter）齐了。

## 10. Public API / C ABI（v1_spec §15 / bootstrap §29）

- [部分] `ffi/c_api/src/hui.cpp` 存在，已补齐 `hui_window_set_visible` / `hui_window_invalidate` / `hui_application_window_count` 三件常用函数；spec §15.2 完整清单（attach_content / set_property / event 等）仍未做（涉及 widget opaque handle，规模大，等真实 host 集成需求出现再扩）。
- [已落地] C++ 友好 API 层（spec §15.1）已独立于 ffi：`api/include/jtui/jtui.hpp` 顶层 facade，`examples/gallery` 已不再摸 `hui::` 内部命名空间，全部走 `jtui::`。详见 §1。

## 11. DSL 与 UI Compiler（v1_spec §16 / plan §13）

- [未落地] `.hui` DSL 文件格式：spec §16.1 给出 EBNF 草案，代码无解析器。
- [未落地] `runtime/loader` 或 `tools/uicc` 运行时加载器。
- [未落地] codegen 路径（spec §16.3 允许后续加）。

这一项是 V1 spec 里最大的单块"未启动"，属于 V2 候选；token 系统（§12）已经先行，前置依赖解开了一半。

## 12. 主题 / Design Token（v1_spec §13.4 / vue_strategy §12-13）

- [已落地] 统一 design token 注册表：`runtime/theme/` 提供 color / radius / spacing / elevation / typography / semantic 六大 token 集，dark / light 双套通过 `tokens_dark.cpp` / `tokens_light.cpp` 编译期烘焙。
- [已落地] `Theme` 单例 + Signal：`hui::theme::Theme::set(ThemeMode)` 切换，所有 widget paint 时直接 `hui::theme::colors() / radius() / spacing()` 查；`Theme::on_changed()` 信号让 host 触发根节点 invalidate。
- [已落地] accent 主色 `#22C55E`（Tailwind green-500）；字体链思源黑体 CN → HarmonyOS Sans SC → 阿里巴巴普惠体 3.0 → Microsoft YaHei / Segoe UI → sans-serif 硬编码。
- [已落地] **组件级 token override**（spec §13.4）：`hui::theme::TokenOverride` 结构（partial SemanticColor，每字段 std::optional<Color>）+ `theme::merge_override(base, override)` + `theme::resolve(override)` helper。Widget paint 时调 `theme::resolve(token_override_.get())` 替代 `theme::colors()` 即可启用。设计选择：不强制 Widget 基类持有 override（避免侵入），具体 widget 子类按需持 `std::unique_ptr<TokenOverride>`（默认 nullptr，零内存增量）。当前在 Timeline / LevelMeter 落地示范；旧 widget 暂不迁，等出现真实 override 需求再接。
- [已落地] `vue_component_ingestion_strategy §12` 的 token 上游（CSS variable -> token 映射表）：写规约文档 `docs/dsl/css_to_token_mapping.md`，覆盖 Element Plus / Naive UI / Arco Design / PrimeVue 四大库的 50+ 字段映射（accent 家族 / 背景层级 / 文本 / 边框 / 输入控件 / 状态色 / 轨道）。工具链未实现（V2 候选），但映射规约稳定后实现成本很低。

## 13. 组件库（v1_spec §18 / vue_strategy §15）

当前组件清单（代码锚点 `widgets/`）：

```
basic:  Panel / Text / TitleBar / WindowFrame / FlexBox
common: Badge / Button / Checkbox / Chip / Dialog / Dropdown / Gauge /
        MetricCard / Popover / ProgressBar / RadialGauge / SemiGauge /
        Slider / Switch / Tabs / TextInput / Toolbar / Tooltip
media:  AudioPlayer / LevelMeter / RealtimeCanvas / Timeline / VideoPlayer /
        VideoView / WaveformView
```

- [已落地] spec §18.1 首批 8 件：WindowFrame / TitleBar / Button / TextInput / Checkbox / Tabs / Gauge / Dialog 全在；button / text_input / dialog / tabs / gauge 的实现已搬到 .cpp。
- [已落地] Button：variant(Filled/Outlined/Ghost/Text) × size(Small/Medium/Large) × tone(theme::Tone) × leading/trailing icon 槽。
- [已落地] **Tabs 键盘导航**（`accepts_focus = enabled && !items.empty`，`on_key_down` 处理 ←/→/Home/End）。
- [已落地] **Dialog 模态**（`set_modal(bool)` 默认 true，`hit_test` 在 open + modal 时扩展到 parent frame 吸收 scrim 区域所有点击；`on_event` 在 Target phase 把 Mouse 事件 `base.handled = true` 截停 bubble，避免兄弟 widget 收到事件）。
- [已落地] **TextInput 光标 / 选区**（`cursor_pos_` + `selection_anchor_`，`set_cursor_pos(pos, extend_selection)`；on_event 读 `KeyEvent.shift` 实现 Shift+ ←/→ 扩选；Home/End 跳行首尾；Delete 删后字符或选区；Backspace 删前字符或选区；输入字符时若有选区自动替换；focused 态 paint 画选区高亮 + 1px 光标线，光标 x 用 7.0F * cursor_pos 估算 advance —— v1 仅 ASCII，等接 DirectWrite 真测量后换精确算）。
- [已落地] **Timeline / LevelMeter** — spec 差异化组件四件套补齐（详见 §9）。
- [已落地] **Checkbox / Switch / Slider 键盘 + disabled 态收尾**（spec §18.3 四态完整性）：
  * Checkbox：accepts_focus = enabled，Space/Enter toggle，加 on_changed signal，paint focused 加 accent 焦点环
  * Switch：accepts_focus = enabled，Space/Enter toggle，paint focused 加 track 外围焦点环
  * Slider：accepts_focus = enabled，加 step_ 字段（0 = (max-min)/100 默认）+ setter；←/→ 调 ±step，PageUp/Down 调 ±10×step，Home/End 跳极值；paint disabled 灰化（track 用 bg_raised + knob 用 text_disabled）；focused 加 knob 外围焦点环
- [超出] spec 没列、已先行实现的：Badge / Chip / MetricCard / ProgressBar / RadialGauge / SemiGauge / Slider / Switch / Text / Panel / FlexBox / Tooltip / AudioPlayer / VideoPlayer / WaveformView —— 共 14 件，等 spec 回填白名单。
- [已落地] **Toolbar / Dropdown / Popover** — spec §13 列了未实现的常规 widget 三件齐：
  * Toolbar：水平 / 垂直工具栏，自带背景 + 边框 + radius，简单 add_item / arrange 等距排列（不复用 FlexBox，避免 paint 视觉耦合；overflow / separator / grouped 等 v2 候选）
  * Dropdown：触发按钮 + 下拉列表（v1 不开真平台层 popup，下拉画在自己 frame 下方，hit_test 在 open 时扩到 panel 区域吸收 click）；Space/Enter 打开、Esc 关；on_changed signal
  * Popover：含浮层内容的小弹层（不模态、不全屏 scrim，与 Dialog 区分）；set_content 接管 content unique_ptr；open 时画背景 + 边框 + content；on_open_changed signal。auto-dismiss（外部 click 关闭）需要 root 协助，v2 候选
- [已落地] spec §18.3 hover/pressed/focused/disabled 四态：button / text_input / tabs / dialog / checkbox / switch / slider 全部接近齐全（含键盘 + disabled 态）。其它组件按各自语义实现的态也覆盖。

## 14. 测试与展示（v1_spec §22 / bootstrap §44）

- [已落地] `tests/unit_tests.cpp` 覆盖 Property / Signal / Node 挂接 / Button click / TextInput 输入 / Checkbox / Switch / Tabs / Dialog / TitleBar hit target / EventDispatcher hit_test + press capture + focus / FlexBox Row/Column/Fill / 脏冒泡 + subtree_dirty 摘要 / on_event 三阶段分发 + capture 拦截 + focus chain bubble / Tabs 键盘 / Dialog 模态 hit_test + handled 截停 / TextInput 光标 + Shift+arrow 扩选 + Delete/Backspace 删选区 + 输入替换选区 / dispatch_key_down shift modifier 透传 / RealtimeSource generation 单调 + LatestValue / RealtimeRingBuffer 行为 / 20000 次并发 publish 多线程一致性 / RealtimeCanvas bind_source 后 tick 触发 paint dirty + 解绑回退 / VideoPlayer stable texture id 跨 set_source / stop / 多帧 / Timeline click→seek + 键盘 + bind_position_source 同步 / LevelMeter 值 clamp + peak hold 衰减 + bind_source pull / TokenOverride merge 只覆 set 字段 + Timeline override 经 resolve 可见 / Checkbox/Switch/Slider 键盘 + disabled 不响应 / Toolbar 水平 + 竖直 arrange / Dropdown click trigger toggle + click item 选中 + 键盘 Space/Esc + disabled / Popover open 状态驱动 hit_test + signal + content 接管 共 57 个断言 block。
- [已落地] CMake `HUI_BUILD_TESTS` 默认 ON，ctest 单 target。
- [已落地] `examples/gallery/` 作为人肉视觉回归：六个 section（Buttons/Inputs/Gauges/Video/Audio/Palette）+ Dark/Light + 中英切换 + 真 mp3/mp4 媒体输入，覆盖了所有 widget 在不同 theme/locale 下的渲染路径。
- [部分] spec §22.2 要求的 layout 回归（大量 widget 在各种容器下的尺寸稳定性）未自动化覆盖。
- [未落地] spec §22.3 渲染正确性视觉回归（截图对比），未启动。
- [未落地] spec §22.4 性能回归（FPS / 脏区覆盖率 / 重绘次数），未启动。

## 15. Vue 摄取工具链（vue_strategy 全篇）

这份文档定义了一条独立流水线：`.vue -> SFC 解析 -> Vue 子集分析 -> ComponentSpec(JSON) -> .hui/tokens/C++骨架/notes`。

- [未落地] 工具链全部未启动，`tools/` 目录不存在。
- [未落地] `ComponentSpec` 中间格式未定义。
- [已落地] design token 上游（CSS variable → SemanticColor 字段）规约：`docs/dsl/css_to_token_mapping.md` 覆盖 Element Plus / Naive UI / Arco Design / PrimeVue 四大库的 50+ 字段映射。下游 token 注册表（§12）+ 组件级 TokenOverride（§12）也已就位，工具链上线时映射规约 + 注册表 + override 三件套是配置文件，实现成本只剩 SFC 解析器。

V2 候选；不阻塞当前 V1 闭环。

## 16. 性能路径与脏区回归（v1_spec §9.3 / plan §10）

- [已落地] 脏区合并（`application.cpp::invalidate_dirty_window`）、大脏区 defer 到 `WM_APP+1`、压缩到 `RedrawWindow(RDW_INVALIDATE|RDW_UPDATENOW)`。
- [已落地] 真 wall-clock delta（commit `fd3600f`）：动画 / 过渡的 `tick(dt)` 不再用固定 16ms 估算，按 `QueryPerformanceCounter` 算实际 delta，慢帧能被正确补偿。
- [已落地] D2D / DirectWrite 渲染（commit `fd3600f`），GDI+ 全量退出。
- [部分] `WM_TIMER` 的 60 FPS 节流路径简单，没有 vsync 对齐，也没有独立 Render thread（spec §10.3 允许 V1 单线程，但要留接口）。
- [未落地] 帧率与脏区可视化 overlay（spec §22 tools/overlay），未启动。

## 17. 跨平台与构建链

- [已落地] Windows 平台原生构建（MSVC / clang-cl / MinGW-w64 均可）。
- [已落地] Ubuntu 上走 MinGW-w64 交叉编译 + Wine 冒烟（`cmake/toolchains/mingw-w64-x86_64.cmake`）。
- [已落地] Linux native 本地构建用于 ctest（platform-neutral 模块全部能过）。
- [已落地] 仓库当前只保留一个示例 `examples/gallery`，hello_ui 已下线（Gallery 已完全覆盖其展示场景，且后者并未用 ffi/c_api 因此不构成 ABI smoke test）。
- [未落地] macOS 平台（spec 未强制但 plan 提到桌面优先）。
- [未落地] CI：`.github/workflows/` 不存在，spec §23 明确需要多平台矩阵。

## 18. 代码超出 spec 汇总（需要回填 spec）

1. `hui::event` 新增对 `hui::object` 的依赖（为 EventDispatcher），需要进 v1_spec §7 依赖图。
2. event 数据类型（`Event` variant + `EventBase` + `EventKind`/`EventPhase`/`MouseEvent`/...）下沉到 `runtime/object/include/hui/object/event.hpp`，原 `runtime/event/include/hui/event/events.hpp` 改为转发头。这是消除 Widget::on_event 反向依赖 hui::event 造成循环的最小侵入做法，spec §7 依赖图需要回填这条。
3. `Element::subtree_dirty_` 摘要字段是 spec §9 未明确的实现细节，但 spec §9.2 要求脏冒泡时未指定数据结构，建议 spec 回填"摘要位实现是允许的"。
3a. `KeyEvent.shift / ctrl / alt` modifier 字段 spec §11 没列；TextInput 选区交互依赖它，需要回填到 spec §11.2 的 KeyEvent 定义。
3b. `RealtimeSource<T>` 落点 `runtime/property` 而不是 `runtime/media`（spec bootstrap §20 暗示在 media 层）—— 高频数据通道是通用基础设施，搬到 property 层后 widget / 传感器 / 业务数据流都能复用。`hui/media/realtime_source.hpp` 保留为转发头。
3c. `RealtimeSource<T>::generation()` atomic counter 是 spec 没明确的关键约定 —— consumer widget 用它做 O(1) "数据有无变化"判定，是高频通道与主 dirty 流量分离的实现机制。需要回填到 spec §14.3。
3d. Timeline / LevelMeter 落点 `widgets/media/`（与 VideoView / WaveformView / VideoPlayer / AudioPlayer / RealtimeCanvas 同列）。spec 没规定具体目录，需要回填。
3e. `theme::TokenOverride` partial-snapshot 设计 + widget 子类按需持有 `unique_ptr<TokenOverride>`（不入 Widget 基类）的边界决策需要回填 spec §13.4。spec 只说"可被覆写"没规定持有方式。
4. `hui::media` 内置 `platform/win32/` 子目录（MF + WASAPI），spec 没规定落点，需要在 platform 层独立后搬迁。
5. `FlexBox` widget 落在 `widgets/basic` 而非 `runtime/layout` —— spec 没规定落点，需要一条位置决策。
6. 14 个 spec 未列组件（见 §13），需要回填 spec §18.1 白名单或明确废弃。
7. `application.cpp` 的 Win32+D2D+DirectWrite 实现路径是 spec §3 未批准的过渡后端，需要在 spec 里加一节"过渡实现：在 SDL3+Skia 接入前，Windows 走 Win32 原生渲染"作为 interim 决策记录；如果决定不走 macOS，这条转正。
8. 默认启用测试（`HUI_BUILD_TESTS=ON`）—— spec §22 没规定默认值，建议 spec 显式说明。
9. Theme 单例形态（`hui::theme::Theme::set` + 全局 `colors()/radius()/spacing()` 自由函数）spec §13.4 没规定具体形态，需要回填决策。

## 19. 下一步优先级建议

按风险 + 依赖关系排（轮次 1 P0 两条已完成）：

| 优先 | 项 | 依赖 | 理由 |
|---|---|---|---|
| ✓ 完成 | 脏标记父链传播（§4） | — | `subtree_dirty_` 摘要 + propagate 早停已落地，整树扫描可剪枝 |
| ✓ 完成 | Widget `on_event` 入口 + Capture/Target/Bubble（§6） | — | click / press / keydown / textinput 走三阶段链 |
| ✓ 完成 | 用 on_event 闭环 Dialog 模态 / Tabs 键盘导航 / TextInput 选区（§6/§13） | 三阶段分发已就位 | 三件具体业务能力，验证轮次 1 收益 |
| ✓ 完成 | `RealtimeSource<T>` + RealtimeCanvas 高频通道 + VideoPlayer stable texture id（§5/§9） | 无 | Timeline / LevelMeter 的前置已解锁 |
| ✓ 完成 | Timeline / LevelMeter（§9/§13） | RealtimeSource 已就位 | spec 差异化组件四件套补齐 |
| ✓ 完成 | 组件级 token override + CSS→token 上游表规约（§12/§15） | token 注册表已就位 | Vue 摄取链上线的下游件已就位（剩 SFC 解析器） |
| ✓ 完成 | Checkbox / Switch / Slider 键盘 + disabled 态收尾（§13） | on_event 链已就位 | spec §18.3 四态完整性 |
| ✓ 完成 | platform/win32 层独立（§2，媒体部分） | 无 | runtime/media/src/platform/win32/ 已搬到顶层 platform/win32/，渲染代码留待 Skia 接入轮次 |
| ✓ 完成 | jtui:: 公共 API facade + c_api 补齐基础函数（§10） | 无 | examples/gallery 已不再摸 hui:: 内部，host / binding 层有稳定 ABI 边界 |
| ✓ 完成 | Toolbar / Dropdown / Popover（§13） | 无 | spec §13 列了但未实现的常规 widget 三件齐 |
| 跳过 | Skia 后端接入（§8） | application.cpp Win32 渲染拆分 | 大工程，决策点"是否走 macOS"未明，等用户确认再启动 |
| 跳过 | TextureHandle 完整 GPU 端 cache + RAII 释放（§9） | Skia 后端 | 与 Skia 一起做更省事，不独立启动 |
| 跳过 | application.cpp Win32 渲染代码拆到 platform/win32（§2） | Skia 后端 | 同一片代码 Skia 接入时要重写，独立拆没收益 |
| P4 | DSL / UI Compiler（§11） | 稳定的 C++ API + token 系统 | V2 候选 |
| P4 | Vue 摄取工具链 SFC 解析器（§15） | DSL + 现有 token override | V2 之后 |

## 20. 结论

spec 的"骨架层"（Node/Element/Widget、DirtyFlag、Property、Event、Layout 入口、Paint 抽象、基础组件、主题/Token 注册表、媒体后端）已经基本落地。

主要差距集中在：

1. **渲染/平台后端**：仍走 Win32 + D2D 过渡实现，SDL3+Skia 未启动；platform 层未独立。
2. **高频通道**：`RealtimeSource<T>` 未做，Timeline / LevelMeter 两件差异化组件尚缺。
3. **Event 冒泡/捕获、Layout 脏传播**：两条"已有雏形但未闭环"的链。
4. **C++ 公共 API 边界**：examples 仍摸 `hui::` 内部，`jtui::` 外部命名空间未成型。
5. **DSL / Vue 摄取**：未启动，但属于 V2 候选，不阻塞当前 V1 闭环。

P0 + P1 全部完成（5 个连续轮次共完成 9 项关键能力）：
- 轮次 1：脏冒泡 subtree 摘要 + on_event 三阶段
- 轮次 2：Tabs 键盘 / Dialog 模态 / TextInput 选区 + KeyEvent modifier
- 轮次 3：RealtimeSource<T> 高频通道 + RealtimeCanvas 绑定 + VideoPlayer stable texture id
- 轮次 4：Timeline / LevelMeter 落地（差异化四件套齐）+ 组件级 TokenOverride + CSS→token 规约 + Checkbox/Switch/Slider 键盘 + disabled 收尾

P0 + P1 + P2 + P3（除 Skia 相关三件）全部完成。剩三件 P3（Skia 后端 + GPU TextureHandle + application.cpp Win32 渲染拆分）紧密耦合，决策点是"是否走 macOS"，等用户确认再启动。当前 V1 在 Windows 平台功能闭环、性能 + 视觉回归走 Gallery、单测覆盖 57 个断言、双目标构建（Linux native + MinGW 交叉）持续绿。
