# jtUI

**面向桌面应用的 C++20 原生 UI 框架 — 声明式组件、响应式属性、实时数据通道、Direct2D 渲染。**

[![status](https://img.shields.io/badge/status-v1.0--rc-22C55E)](.) [![cpp](https://img.shields.io/badge/C%2B%2B-20-blue)](.) [![platform](https://img.shields.io/badge/platform-Windows-lightgrey)](.) [![license](https://img.shields.io/badge/license-MIT-green)](LICENSE)

> English: [README.md](README.md)

---

jtUI 把 QML 风格的组件组合体验,和 ImGui 风格的高频数据通道(QML 不擅长的实时音频电平、视频帧、传感器流),装进同一个 runtime。一套底座、两条画路径,且不需要把脚本语言一起塞进发布包。

这套框架是在做一个真桌面客户端的过程中长出来的(LongClaw 桌面端 1700 行,在 [`/home/jz/longclaw_jtui`](../longclaw_jtui))。每一项架构选择 — frameless 窗口、按 tier 分级的主题、响应式属性、按帧间隙投递回调 — 都来自实际产品需求,不是 PPT。

## 亮点

- **声明式组件** — 30+ 现成组件(`Button` / `TextInput` / `ListView` / `ScrollView` / `Tabs` / `Dialog` / `VideoPlayer` / `Timeline` / `LevelMeter` / ...),用 `Widget::append_child` 组合。
- **响应式原语** — `Property<T>` + `Signal<...>` + `Command` 提供 Qt 风格数据绑定,无 MOC、无代码生成,全是普通 C++ 类 + `std::function` 回调。
- **实时通道** — `RealtimeSource<T>` + `RealtimeCanvas::bind_source` 让 producer/consumer 走 60Hz 路径,用 `atomic<uint64_t>` generation counter 做协作,publish 路径无堆分配。
- **Capture / Target / Bubble 事件** — DOM 风格三阶段派发。`KeyEvent` 带 Ctrl/Shift/Alt 修饰位。press capture 即使鼠标移出窗口也保持。
- **DirtyFlags + 子树摘要** — 只重画变化的部分。`Element::subtree_dirty_` 让整树扫描可早停。
- **Direct2D + DirectWrite 渲染** — 抗锯齿文本、渐变填充、PathGeometry、预乘 alpha 纹理。`WM_APP+2` 帧间隙投递回调。
- **主题 token** — 语义色(`accent` / `bg_surface` / `text_secondary` / ...)按 Dark/Light 解析,组件级 `TokenOverride` 支持按 tier 品牌定制。
- **后台任务安全** — `Application::run_async(work, completion)` 在 worker thread 跑 HTTP / 磁盘 I/O,完成后 post 回主线程。Application 析构会等所有 worker 退出。
- **`jtui::` facade** — host 一个 include(`jtui/jtui.hpp`)用 90 个 typedef,内部 `hui::` 类型不在公共边界里。

## 当前状态

**v1.0-rc** — 公共 API 已冻结,通过真实下游产品(LongClaw 桌面端)验证。

| 层 | 状态 |
|---|---|
| 核心(foundation / object / property / event / layout / render / theme) | 稳定,平台无关 |
| Widgets(basic / common / media)— 30+ 组件 | 稳定 |
| 渲染器(Direct2D + DirectWrite) | Windows 稳定 |
| 媒体后端(Media Foundation + WASAPI) | Windows 稳定;Linux null fallback |
| 应用循环(window / message pump / shortcuts / `post`) | **仅 Win32** |
| 线程安全:`Application::run_async` + `post` 互斥 | 稳定 |
| macOS / Linux GUI 后端 | 未实现(见 [`platform/PORTING.md`](platform/PORTING.md)) |

## 架构鸟瞰

```
                    ┌────────────────────────────────────────┐
                    │  Host 应用(任意 C++20 项目)           │
                    │  #include "jtui/jtui.hpp"              │
                    └───────────────┬────────────────────────┘
                                    │  用 jtui:: 命名空间
                    ┌───────────────▼────────────────────────┐
                    │  api/  (公共 facade — 90 个 typedef)   │
                    └───────────────┬────────────────────────┘
                                    │
   ┌────────────────┬───────────────┼───────────────┬────────────────┐
   ▼                ▼               ▼               ▼                ▼
foundation       object          property        event           render
geometry /       Node /          Property<T> /   Capture/        PaintContext IR
color /          Element /       Signal /        Target/         (DrawCommand 列表)
PixelBuffer      Widget          Command         Bubble 派发
   │                │               │               │                │
   └────────────────┴───────────────┴───────────────┴────────────────┘
                                    │
                    ┌───────────────▼────────────────────────┐
                    │  widgets/  (basic / common / media)    │
                    │  Panel / Button / ListView / VideoPlayer │
                    └───────────────┬────────────────────────┘
                                    │
                    ┌───────────────▼────────────────────────┐
                    │  runtime/app  (Application + Window)   │
                    │  Win32 message loop + D2D 回放          │
                    └───────────────┬────────────────────────┘
                                    │
                    ┌───────────────▼────────────────────────┐
                    │  platform/win32  (MF + WASAPI 媒体)    │
                    └────────────────────────────────────────┘
```

详细分层:见 [`platform/PORTING.md`](platform/PORTING.md)。

## 快速开始

### 构建

```bash
# Windows native(推荐 VS Developer PowerShell 或先加载 vcvars64.bat)
cmake -S . -B build -G Ninja -DCMAKE_CXX_COMPILER=clang++
cmake --build build

# Linux native — 跑单元测试 + 构建 gallery(Application::run() return 0)
cmake -S . -B build -G Ninja
cmake --build build
ctest --test-dir build --output-on-failure

# Linux → Windows 交叉编译(MinGW-w64,在 Wine 下能跑)
cmake -S . -B build-mingw -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE=cmake/toolchains/mingw-w64-x86_64.cmake
cmake --build build-mingw
```

CMake 选项:

- `HUI_BUILD_EXAMPLES`(默认 ON)— 构建 `examples/gallery`
- `HUI_BUILD_TESTS`(默认 ON)— 构建 `tests/unit_tests`
- `HUI_WARNINGS_AS_ERRORS`(默认 OFF)

### Hello jtUI

```cpp
#include "jtui/jtui.hpp"

int main() {
    jtui::Application app;

    jtui::WindowOptions opts;
    opts.title = "Hello jtUI";
    opts.size  = {640.0F, 400.0F};

    jtui::Window& win = app.create_window(opts);

    auto root = std::make_unique<jtui::Panel>();
    root->set_role(jtui::PanelRole::Base);
    root->set_frame({0, 0, 640, 400});

    auto button = std::make_unique<jtui::Button>("点我");
    button->set_frame({270, 180, 100, 36});
    button->set_command(jtui::Command([] { /* on click */ }));
    root->append_child(std::move(button));

    win.set_content(std::move(root));
    return app.run();
}
```

在自己的 CMake 项目里引用 jtUI:

```cmake
add_subdirectory(path/to/jtUI-v1.0-rc)
target_link_libraries(my_app PRIVATE jtui::api)
```

更多细节:[`docs/QUICKSTART.md`](docs/QUICKSTART.md)、[`docs/INSTALL.md`](docs/INSTALL.md)。

## 目录结构

```
api/             公共 jtui:: facade(单 header + INTERFACE 库)
runtime/         foundation / object / property / theme / layout / event / render / media / app
widgets/         basic(7)/ common(18)/ media(7)— 共 32 件组件
platform/        win32(MF + WASAPI)、PORTING.md(移植指南)
ffi/             c_api(C ABI,留给未来 binding)
examples/        gallery(Buttons / Inputs / Gauges / Video / Audio / Palette)
tests/           unit_tests(ctest,平台无关)
cmake/           HuiWarnings / HuiOptions / toolchains/(MinGW 交叉)
docs/            architecture / dsl / ffi / performance
```

## 公共 API 表(jtui::)

`jtui::` 暴露 90 个类型。完整列表见 [`api/include/jtui/jtui.hpp`](api/include/jtui/jtui.hpp)。重点:

| 分类 | 类型 |
|---|---|
| Foundation | `Color` / `RectF` / `SizeF` / `PointF` / `PixelBuffer` |
| 对象模型 | `Node` / `Element` / `Widget` / `DirtyFlags` |
| 响应式 | `Property<T>` / `Signal<...>` / `Command` |
| 事件 | `Event` / `KeyEvent` / `MouseEvent` / `EventDispatcher` |
| 渲染 | `PaintContext` / `DrawCommand` / `TextAlignment` |
| 应用 | `Application` / `Window` / `WindowOptions` / `Shortcut` |
| 布局 | `FlexBox` / `Length` / `Edges` / `LayoutDirection` |
| 组件 | `Panel` / `Text` / `Button` / `TextInput` / `ListView` / `ScrollView` / `Tabs` / `Dialog` / `VideoPlayer` / `Timeline` / `LevelMeter` / `RealtimeCanvas` / ... |
| 高频通道 | `RealtimeSource<T>` / `LatestValue<T>` / `RealtimeRingBuffer<T>` |
| 主题 | `theme::Theme` / `theme::SemanticColor` / `theme::ThemeMode` |

## 示例

`examples/gallery/` — 六个 section(Buttons / Inputs / Gauges / Video / Audio / Palette),顶部 Dark/Light 主题切换 + 中英文切换。媒体 section 需要在仓库根放一份 `test.mp3` 和 `test.mp4`(已被 `.gitignore` 忽略)。

完整真实产品参考:**LongClaw 客户端**(`/home/jz/longclaw_jtui`)— 含登录 + session 管理、仪表盘(系统探针 + 设备列表 + 实时动态)、主题 + 语言切换、frameless 窗口 + 自定义标题栏、嵌入 mascot PNG、Lucide 风格矢量图标。约 1700 行 host 代码使用 jtUI。

## 文档

- [`docs/INSTALL.md`](docs/INSTALL.md) — 构建 / 安装 / 打包细节
- [`docs/QUICKSTART.md`](docs/QUICKSTART.md) — Hello world 到第一个仪表盘
- [`docs/ARCHITECTURE.md`](docs/ARCHITECTURE.md) — 分层图、线程模型、渲染管线
- [`platform/PORTING.md`](platform/PORTING.md) — 移植到 macOS / Linux X11 / Wayland 的指南
- [`docs/architecture/`](docs/architecture/) — 深度架构笔记
- [`docs/dsl/css_to_token_mapping.md`](docs/dsl/css_to_token_mapping.md) — Element Plus / Naive UI / Arco / PrimeVue 上游 CSS 字段映射

## 贡献

见 [`CONTRIBUTING.md`](CONTRIBUTING.md);行为准则:[`CODE_OF_CONDUCT.md`](CODE_OF_CONDUCT.md)。

## 许可证

[MIT](LICENSE) © jtai 团队 — 曾能混(`jwhna1@gmail.com`)、tang 先森。

Mascot 形象、品牌资源、截图:© jtai 团队保留全部权利。
