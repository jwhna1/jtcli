# jtUI V2+ 路线图

- 时间：2026-04-25
- 作者：曾能混 <jwhna1@gmail.com>
- 维护：jtai 团队
- 状态：**规划文档**（V1 已闭环，本文件是后续工作的方向锚）

## 0. 文档定位

V1 在 Windows 平台已经功能闭环（详见 `spec_vs_code_gap.md` §20）。本文件梳理 V1 之后的所有候选方向，明确每条的**触发条件 / 工作分解 / 风险 / 工作量预估**，让"下一步该做什么"是判断题而不是开放题。

## 1. V1 状态摘要

- Runtime 完整：对象模型 + 脏冒泡 + 三阶段事件 + 主题/Token + RealtimeSource 高频通道 + Win32+D2D 渲染 + MF/WASAPI 媒体后端
- Widget 28 件，spec §13 全覆盖（含差异化四件套 VideoView/WaveformView/Timeline/LevelMeter）
- 边界就位：`platform/win32/`（媒体部分）+ `jtui::` 公共 API + C ABI 基础
- 双目标构建持续绿，57 测试断言

跳过项三件，构成"Skia 包"：SDL3+Skia 后端 / GPU TextureHandle cache / application.cpp Win32 渲染拆出。触发条件相同（走 macOS），合并到一轮做。

## 2. 三大方向

| 方向 | 触发条件 | 工作量 | 优先建议 |
|---|---|---|---|
| **A. 用 V1 做真实产品** | 手头有 Windows 桌面工具需求 | 与产品规模相关 | **强烈推荐先做** —— 验证 V1 设计、暴露未遇到的 P0、给后续路线提供真实数据 |
| **B. Skia 包（跨平台）** | 决策"走 macOS / Linux GUI" | 大（4-6 周等价工时） | 等 A 暴露真实跨平台需求后再启动 |
| **C. DSL `.hui` + Vue 摄取（V2）** | 想批量摄取 Vue 组件库 | 中-大（3-5 周） | 仅当业务侧需要"快速搭表单 / 工作台"时启动 |

依赖关系：
- B 不依赖 A，但 A 暴露 B 的真实需求（哪些 widget / API 在跨平台里成问题）
- C 不依赖 B；token 注册表 + override + CSS→token 规约下游已就位，C 启动只剩 SFC 解析器 + `.hui` 解析器
- A 和 B/C 可并行（A 不引入新的跨平台代码）

---

## 3. 方向 A：用 V1 做真实产品

### 3.1 为什么先做这个

1. **架构验证唯一可信路径**：单测和 Gallery 是"我们认为框架对"的证明，真实产品是"框架真的对"的证明
2. **暴露未发现的 P0**：当前 P0 全部解锁是基于 spec 推断；真实产品会发现 spec 没列的需求（host 集成 ABI、widget 增量、性能瓶颈、文档完整性）
3. **给 B / C 提供决策数据**：产品要不要跨平台 = B 的触发条件；产品要不要快速搭页面 = C 的触发条件

### 3.2 适合用 V1 做的产品类型

按"jtUI 当前能力 vs. 产品需求"匹配度排序：

**强匹配（jtUI 差异化能力直接用上）：**
- 音视频编辑 / 监听工具（Waveform + Timeline + LevelMeter + VideoPlayer + AudioPlayer 现成）
- 实时数据面板 / 监控仪表盘（RealtimeCanvas + RealtimeSource + Gauge / RadialGauge / SemiGauge / MetricCard）
- 设备调参 / 自动化控制台（Slider + Toolbar + Dialog + 主题切换）

**中匹配（够用但 jtUI 没特别优势）：**
- 表单录入 / 配置管理工具（TextInput + Checkbox + Switch + Dropdown + Tabs）
- 数据库 / API 调试客户端（Tabs + TextInput + Tooltip + 多窗口）

**弱匹配（V1 缺关键 widget）：**
- 富文本编辑器（缺多行 TextArea / 选区 IME）
- 文件浏览器 / 树形数据展示（缺 TreeView / VirtualList）
- 数据表格应用（缺 Table / Grid / 虚拟滚动）

### 3.3 真实产品很可能暴露的 P0

预估清单（实际遇到再处理）：

- **Window 多窗口 / 子窗口** — Application 当前只支持顶级 window，模态 / 非模态 dialog window 缺
- **文件 IO / 异步任务** — 没有 Task / Future / 主线程 marshal 抽象（host 自己用 std::thread 凑合）
- **本地化系统** — Gallery 是手写中英对照，没有 string table / format
- **图标 / 字体资源管理** — 当前都是 Unicode 字符（▶ ◀ ▼），没有 SVG / 位图图标管线
- **拖放** — DragMove 仅做了无边框窗口标题栏拖动，widget 间 drag-drop 无
- **滚动** — 没有 ScrollView / 滚轮事件
- **菜单 / 上下文菜单** — Menu / ContextMenu / MenuBar 缺
- **对话框模板** — File picker / Color picker / Confirm 等，spec 没列也没做
- **TextArea 多行输入** — TextInput 单行
- **键盘 Tab 焦点循环** — 当前 focus 切换靠点击，无 Tab 键自动切

按真实产品需要哪些，按需补。每补一件就回填 spec。

### 3.4 工作流建议

1. 选定产品方向（用户告知）
2. 起一个新仓库（jtUI 作为依赖，git submodule 或 vendored copy）— 不要把产品代码混进 jtUI
3. 跑通"最小可运行版"再迭代功能
4. 每发现一个 jtUI 缺口，分两类：
   - **缺 widget / 接口**：在 jtUI 里加（PR 回 jtUI 主仓）
   - **业务逻辑**：留产品仓库
5. 每周回填 jtUI 的 `spec_vs_code_gap.md` §18 / §19

---

## 4. 方向 B：Skia 包（跨平台）

### 4.1 范围

把 V1 的 Windows 单平台底层换成跨平台底层。**包含三件，必须一起做：**

1. **SDL3 + Skia 渲染后端** — 替代 Win32 + D2D + DirectWrite
2. **TextureHandle 完整 GPU 端 cache + RAII 释放** — 借 Skia 的 SkImage / GrTexture
3. **application.cpp Win32 渲染代码拆到 platform/** — 把当前的 `runtime/app/src/application.cpp` 1700 行重组到 `platform/win32/render/` + `platform/sdl3/`

### 4.2 设计骨架

新增抽象接口（在 `runtime/app` 或新 `runtime/platform_iface` 里）：

```cpp
// 平台窗口后端：抽象 Win32 / Cocoa / X11
class IWindowBackend {
public:
    virtual void create(const WindowOptions&) = 0;
    virtual void show() = 0;
    virtual void close() = 0;
    virtual void invalidate(RectF) = 0;
    virtual void* native_handle() const = 0;
    // 事件回调：on_paint(PaintContext*), on_pointer_*, on_key_*, on_resize, ...
};

// 渲染后端：抽象 D2D / Skia / 测试桩
class IRenderBackend {
public:
    virtual void begin_frame(SizeF logical) = 0;
    virtual void replay(const PaintContext& cmds, RectF clip) = 0;
    virtual void end_frame() = 0;
    virtual TextureId upload(const PixelBuffer&) = 0;
    virtual void release(TextureId) = 0;
};
```

实现：
- `platform/win32/render/d2d_renderer.cpp` — 现 application.cpp 的 D2D 代码搬过来 + 实现 IRenderBackend
- `platform/sdl3/window_backend.cpp` — SDL3 创建窗口、事件循环、转 PointerEvent
- `platform/skia/render_backend.cpp` — Skia draw command replay；GPU context 管理
- `platform/win32/window_backend.cpp` — 现 application.cpp 的 WndProc 搬过来（保留原生 Win32 路径作为 SDL3 之外的选择，frameless 窗口、IME 等高级行为 Win32 仍胜出）

### 4.3 工作分解

| 子任务 | 工作量 | 风险 |
|---|---|---|
| 抽 IWindowBackend / IRenderBackend 接口 | 1 天 | 低 |
| application.cpp 拆出 Win32 实现到 platform/win32/ | 2-3 天 | 中（friend 关系多） |
| 接 SDL3：window create / event loop / paint timing | 3-5 天 | 中（SDL3 接口学习曲线） |
| 接 Skia：CMake 集成 + SkImage / GrContext 管理 + replay | 5-7 天 | **高**（Skia 编译复杂、依赖多） |
| 把 PaintContext 命令翻译成 Skia 调用 | 3-5 天 | 中 |
| TextureHandle GPU registry + RAII 释放 | 2-3 天 | 中 |
| 字体子系统：DirectWrite → Skia / SDL_ttf | 3-5 天 | 中（字体回退链跨平台不同） |
| macOS HiDPI / 触控板事件 / 系统主题感知 | 2-4 天 | 中-高 |
| Linux GUI（X11 / Wayland）打通 | 2-3 天 | 中 |
| 跨平台 CI（GitHub Actions matrix） | 1-2 天 | 低 |

**总计：4-6 周等价工时**（单人，全职）

### 4.4 关键风险

1. **Skia 集成**：体量大、构建复杂；建议用 prebuilt（如 `vcpkg install skia` 或 Google 官方 prebuilt）而不是 from-source
2. **D2D 性能不输给 Skia**：Skia 在 GPU 上是优秀的，但 Win32 + D2D 在 Windows 上 vsync / DPI / hidpi 字体渲染都更"原生"。如果只是为 macOS，Win32 路径可保留作为 Windows 的优先选项，SDL3+Skia 仅作为 macOS/Linux 的 fallback
3. **Frameless 窗口跨平台不一致**：Win32 / Cocoa / X11 frameless 窗口拖动 / 调整大小 / 标题栏区行为差异大，需要每平台自己实现
4. **API 稳定性 vs 抽象层成本**：抽象 IWindowBackend / IRenderBackend 后，现有 widget paint 实现不变（PaintContext 还是同一份），但 Application / Window 类要重构，可能影响 jtui:: 公共 API

### 4.5 决策点

启动前回答：

1. **必须支持的目标平台**：仅 Windows + macOS？还是要 Linux？
2. **Windows 路径保留还是切换**：D2D 已经稳，切 Skia 风险换跨平台。建议保留 D2D 作为 Windows 优先，Skia 仅作为 macOS/Linux
3. **字体跨平台**：是接 Skia 自带的 shaping，还是每平台用系统 API（DirectWrite / CoreText / Pango）？后者质量更好但维护重
4. **GPU context 管理**：每窗口独立 GrDirectContext，还是共享？多窗口场景是否需要

---

## 5. 方向 C：DSL `.hui` + Vue 摄取（V2）

### 5.1 范围

让 host 用声明式 `.hui` 文件描述 UI 树，而不是 C++ 手写 widget；批量摄取 Element Plus / Naive UI / Arco / PrimeVue 的 Vue 组件成 `.hui`。

### 5.2 工作分解

| 阶段 | 子任务 | 工作量 |
|---|---|---|
| **5.2.1 `.hui` 解析器** | EBNF 草案在 spec §16.1 已有；写 parser 输出 ComponentSpec JSON | 1 周 |
| | runtime loader：把 ComponentSpec 实例化成 Widget 树 | 3-4 天 |
| | property binding（{{ counter }} 表达式 → Property<T>） | 3-5 天 |
| **5.2.2 Vue 摄取工具链** | SFC 解析器（JS / TS / Python 都行，输出 ComponentSpec） | 1-2 周 |
| | CSS variable → SemanticColor 映射器（按 css_to_token_mapping.md 实现） | 2-3 天 |
| | 自动化测试：跑 Element Plus 全套，比对 ComponentSpec 与人工对色后差异 | 3-5 天 |

**总计：3-5 周等价工时**

### 5.3 已就位的前置

- `runtime/theme/token_override.hpp` 组件级覆写（Vue prop → TokenOverride）
- `docs/dsl/css_to_token_mapping.md` 50+ CSS 变量映射规约
- `runtime/app/component_view.hpp` ComponentView 骨架（已含 root + string_properties）
- 28 件 widget 已覆盖 Vue 组件库的核心子集

### 5.4 关键设计决策

1. **runtime 解析 vs codegen**：runtime 解析（每次启动 parse `.hui`）开发体验好但启动慢；codegen（构建期把 `.hui` 编译成 C++）启动快但开发循环慢。建议 runtime 优先，codegen 作为 release build 优化
2. **绑定语法**：Vue 用 `{{ }}` / `v-bind` / `v-on`，jtUI 应该尽量靠近还是另起？建议尽量靠近（Vue 摄取后符号转换最少）
3. **作用域隔离**：每个 .hui 模块自己的 token override stack？property 变量空间？

### 5.5 风险

- **Vue 子集很难界定**：Vue 完整语义（v-for / v-if / Composition API / 响应式系统）翻译复杂；建议从最小子集开始（v-bind + slot + 静态结构）
- **token override 上游：CSS color 字符串解析** — `var(--accent)` / `rgba(0,0,0,0.5)` / `hsl(...)` 全要支持
- **生成出来的 .hui 不一定能跑**：人工 review + 修复成本可能很高

---

## 6. V1 仍可独立做的小补丁

不依赖 B / C 也不需要等"做产品发现的需求"，可以单独安排小轮次完成的：

### 6.1 hover / mouse_move 走三阶段链
当前 hover 视觉状态由 dispatcher 直调，没走 capture/bubble。spec §11 没强制但 web 模型一致；做了之后父 widget 可在 capture 阶段拦截 hover（用于 Popover auto-dismiss）。**1-2 天**。

### 6.2 Popover auto-dismiss
P3 跳了的：外部 click 自动关 popover。需要 hover/mouse_down 链冒到 root 层观察。和 6.1 一起做。**0.5 天**。

### 6.3 Tab 键盘焦点循环
当前 focus 靠点击 / 显式 set。Tab 键应该按 focus order 循环，Shift+Tab 反向。需要 root 维护 focus chain。**2-3 天**。

### 6.4 ScrollView
缺最大 widget 之一。简单实现：内部含 content widget，记录 scroll_offset，clip + offset 子树 paint，处理 wheel + 滚动条点击。**3-5 天**。

### 6.5 多行 TextArea
TextInput 当前单行。多行需要换行渲染、上下方向键跨行、selection 支持多行 anchor。**3-5 天**。

### 6.6 C ABI widget binding
当前 c_api 只到 Application / Window。给 widget 一个 opaque handle（hui_widget* + type tag），暴露 hui_button_create / hui_button_set_text / hui_widget_invalidate / hui_window_set_content 等。Host binding（Rust / Python / Go）的前置。**1-2 周**。

### 6.7 视觉回归（screenshot diff）
spec §22.3 列了未做。给 Gallery 加 `--screenshot` flag，输出每个 section 的 PNG；CI 比对。Linux native 现在不能 paint，需要 SDL3+Skia 之后才容易做（依赖 B）。**等 B 之后做**。

### 6.8 性能 overlay
spec §22 / §16 列的 FPS / 脏区可视化覆盖层。在 application.cpp 加调试 overlay（按 F12 开），画当前帧脏区、FPS 数字、widget 数量。**2-3 天**。

### 6.9 IME composition
TextInput 当前只接收 ASCII 字符（on_text_input(char)）。中文 / 日文输入需要 WM_IME_COMPOSITION 处理，TextInput 加 composition_text 状态画下划线。**3-5 天**。

### 6.10 拖放（drag and drop）
widget 间 drag。需要新事件类型 DragStart / DragOver / Drop + 拖动期间一个浮动"幽灵"widget 跟随。**1 周**。

---

## 7. 不做清单（明确不做的事）

- **Widget 全套对齐 Vue 组件库** — 我们不是 Vue 组件库的 C++ 移植，只做差异化能力 + Vue 摄取的目标
- **响应式系统全套**（Vue Composition / MobX / Recoil 风格） — Property + Signal 已经够用，强行加响应式会让事件链复杂度暴涨
- **Web 兼容渲染** — 不画 SVG / Canvas / 浏览器盒模型；jtUI 的画一切都是 PaintContext 命令
- **3D / 动画曲线编辑器 / 高级图形效果** — 超出"桌面工具 UI"定位
- **运行时主题热重载（CSS hot reload）** — Vue 摄取做好之后，host 可以在 jtUI 里实现，不进框架
- **多窗口共享 GPU context 自动管理** — 等 B 做完后视真实产品需求决定

---

## 8. 决策矩阵

如果你还没决定下一步：

| 你的目标 | 推荐路径 |
|---|---|
| 试 jtUI 能不能扛真实产品 | 方向 A，从强匹配产品开始 |
| 给一个明确的 macOS 产品打底 | 方向 B + 方向 A 并行 |
| 想让非 C++ 团队（设计师 / 前端）也能参与 UI | 方向 C |
| 暂时不做新东西，但想把 V1 的小尾巴扫干净 | §6.1 + §6.2 + §6.3 + §6.8 |
| 想让 jtUI 被外部项目用（库 release） | §6.6（C ABI widget binding）+ 写 release notes + 起 GitHub workflow |

## 9. 维护建议

- 每完成一项，回填 `spec_vs_code_gap.md` §19 优先级表 + §20 结论
- `roadmap_v2.md`（本文件）只列方向，不记录"完成情况"——完成情况由 git log + spec_vs_code_gap.md 维护
- 启动方向 B / C 之前先发一个 RFC commit message + `docs/architecture/rfc_<topic>.md`，让外部贡献者有讨论入口（虽然现在还没有外部贡献者）
