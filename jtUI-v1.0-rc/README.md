# jtUI

**A native desktop UI framework for C++20 — declarative widgets, reactive properties, real-time data channels, Direct2D rendering.**

[![status](https://img.shields.io/badge/status-v1.0--rc-22C55E)](.) [![cpp](https://img.shields.io/badge/C%2B%2B-20-blue)](.) [![platform](https://img.shields.io/badge/platform-Windows-lightgrey)](.) [![license](https://img.shields.io/badge/license-MIT-green)](LICENSE)

> 中文版:[README.zh-CN.md](README.zh-CN.md)

---

jtUI gives you the QML-style component composition you'd expect from a modern framework, plus an ImGui-style high-frequency data channel for things QML is bad at — live audio meters, video frames, sensor streams. One runtime, two paint paths, no scripting language to ship.

The framework is the result of building a real desktop client (a 1700-line LongClaw client at [`/home/jz/longclaw_jtui`](../longclaw_jtui)) on top of it. Every architectural decision — frameless windows, per-tier theming, reactive properties, frame-interval message posting — comes from a real product requirement, not a slide deck.

## Highlights

- **Declarative widgets** — 30+ ready-to-use components (`Button`, `TextInput`, `ListView`, `ScrollView`, `Tabs`, `Dialog`, `VideoPlayer`, `Timeline`, `LevelMeter`, ...) that compose with `Widget::append_child`.
- **Reactive primitives** — `Property<T>` + `Signal<...>` + `Command` give you Qt-style data binding without MOC or codegen. Plain C++ classes, plain `std::function` callbacks.
- **Real-time channel** — `RealtimeSource<T>` + `RealtimeCanvas::bind_source` runs producer/consumer at 60 Hz with `atomic<uint64_t>` generation counters. No allocations on the publish path.
- **Capture / Target / Bubble events** — three-phase dispatch like the DOM. `KeyEvent` carries Ctrl/Shift/Alt modifiers. Press capture survives mouse-leave.
- **DirtyFlags + subtree summary** — paints only what changed. `Element::subtree_dirty_` short-circuits whole-tree traversal.
- **Direct2D + DirectWrite renderer** — anti-aliased text, gradient fills, path geometry, premultiplied alpha textures. Frame-interval message posting via `WM_APP+2`.
- **Theme tokens** — semantic colors (`accent`, `bg_surface`, `text_secondary`, ...) resolved per Dark/Light, with per-widget `TokenOverride` for tier branding.
- **Background work safety** — `Application::run_async(work, completion)` runs HTTP / disk I/O on a worker thread, then posts the completion back to the UI thread. The Application destructor waits for in-flight workers to finish.
- **`jtui::` facade** — host code includes one header (`jtui/jtui.hpp`) and uses 90 typedefs from a single namespace. Internal `hui::` types are not part of the public API.

## Status

**v1.0-rc** — public API frozen, validated by a real downstream product (LongClaw desktop client).

| Layer | Status |
|---|---|
| Core (foundation, object, property, event, layout, render, theme) | Stable, platform-neutral |
| Widgets (basic, common, media) — 30+ components | Stable |
| Renderer (Direct2D + DirectWrite) | Stable on Windows |
| Media decoder backend (Media Foundation + WASAPI) | Stable on Windows; null fallback on Linux |
| Application loop (window / message pump / shortcuts / `post`) | **Win32 only** |
| Threading: `Application::run_async` + thread-safe `post` | Stable |
| macOS / Linux GUI backend | Not implemented (see [`platform/PORTING.md`](platform/PORTING.md)) |

## Architecture in one screen

```
                    ┌────────────────────────────────────────┐
                    │  Host application (any C++20 project)  │
                    │  #include "jtui/jtui.hpp"              │
                    └───────────────┬────────────────────────┘
                                    │  uses jtui::
                    ┌───────────────▼────────────────────────┐
                    │  api/  (public facade — 90 typedefs)   │
                    └───────────────┬────────────────────────┘
                                    │
   ┌────────────────┬───────────────┼───────────────┬────────────────┐
   ▼                ▼               ▼               ▼                ▼
foundation       object          property        event           render
geometry,        Node /          Property<T>,    Capture/        PaintContext IR
color,           Element /       Signal,         Target/         (DrawCommand list)
PixelBuffer      Widget          Command         Bubble dispatch
   │                │               │               │                │
   └────────────────┴───────────────┴───────────────┴────────────────┘
                                    │
                    ┌───────────────▼────────────────────────┐
                    │  widgets/  (basic / common / media)    │
                    │  Panel, Button, ListView, VideoPlayer..│
                    └───────────────┬────────────────────────┘
                                    │
                    ┌───────────────▼────────────────────────┐
                    │  runtime/app  (Application + Window)   │
                    │  Win32 message loop + D2D replay       │
                    └───────────────┬────────────────────────┘
                                    │
                    ┌───────────────▼────────────────────────┐
                    │  platform/win32  (MF + WASAPI media)   │
                    └────────────────────────────────────────┘
```

Detailed layer map: [`platform/PORTING.md`](platform/PORTING.md).

## Quick start

### Build

```bash
# Windows native (recommended: VS Developer PowerShell or after vcvars64.bat)
cmake -S . -B build -G Ninja -DCMAKE_CXX_COMPILER=clang++
cmake --build build

# Linux native — runs unit tests + builds gallery (Application::run() returns 0)
cmake -S . -B build -G Ninja
cmake --build build
ctest --test-dir build --output-on-failure

# Linux → Windows cross-compile (MinGW-w64, runs under Wine)
cmake -S . -B build-mingw -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE=cmake/toolchains/mingw-w64-x86_64.cmake
cmake --build build-mingw
```

CMake options:

- `HUI_BUILD_EXAMPLES` (default ON) — build `examples/gallery`
- `HUI_BUILD_TESTS` (default ON) — build `tests/unit_tests`
- `HUI_WARNINGS_AS_ERRORS` (default OFF)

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

    auto button = std::make_unique<jtui::Button>("Click me");
    button->set_frame({270, 180, 100, 36});
    button->set_command(jtui::Command([] { /* on click */ }));
    root->append_child(std::move(button));

    win.set_content(std::move(root));
    return app.run();
}
```

Consume jtUI from your CMake project:

```cmake
add_subdirectory(path/to/jtUI-v1.0-rc)
target_link_libraries(my_app PRIVATE jtui::api)
```

More: [`docs/QUICKSTART.md`](docs/QUICKSTART.md), [`docs/INSTALL.md`](docs/INSTALL.md).

## What's in the box

```
api/             public jtui:: facade (single include header + INTERFACE library)
runtime/         foundation, object, property, theme, layout, event, render, media, app
widgets/         basic (7), common (18), media (7) — 32 components total
platform/        win32 (MF + WASAPI), PORTING.md (porting guide)
ffi/             c_api (C ABI for future bindings)
examples/        gallery (Buttons / Inputs / Gauges / Video / Audio / Palette)
tests/           unit_tests (ctest, platform-neutral)
cmake/           HuiWarnings, HuiOptions, toolchains/ (MinGW cross)
docs/            architecture, dsl, ffi, performance
```

## Public API surface (jtui::)

90 types exposed under `jtui::`. Browse [`api/include/jtui/jtui.hpp`](api/include/jtui/jtui.hpp) for the full list. Highlights:

| Category | Types |
|---|---|
| Foundation | `Color`, `RectF`, `SizeF`, `PointF`, `PixelBuffer` |
| Object model | `Node`, `Element`, `Widget`, `DirtyFlags` |
| Reactive | `Property<T>`, `Signal<...>`, `Command` |
| Events | `Event`, `KeyEvent`, `MouseEvent`, `EventDispatcher` |
| Render | `PaintContext`, `DrawCommand`, `TextAlignment` |
| App | `Application`, `Window`, `WindowOptions`, `Shortcut` |
| Layout | `FlexBox`, `Length`, `Edges`, `LayoutDirection` |
| Widgets | `Panel`, `Text`, `Button`, `TextInput`, `ListView`, `ScrollView`, `Tabs`, `Dialog`, `VideoPlayer`, `Timeline`, `LevelMeter`, `RealtimeCanvas`, ... |
| High-freq | `RealtimeSource<T>`, `LatestValue<T>`, `RealtimeRingBuffer<T>` |
| Theme | `theme::Theme`, `theme::SemanticColor`, `theme::ThemeMode` |

## Examples

`examples/gallery/` — six sections (Buttons, Inputs, Gauges, Video, Audio, Palette) with Dark/Light theme switch and English/中文 locale toggle. Drop a `test.mp3` and `test.mp4` in the repo root before building if you want the media sections to play (both are `.gitignore`d).

A full real-world product built on jtUI: **LongClaw client** (`/home/jz/longclaw_jtui`) — login + session management, dashboard with system probe + device list + real-time activity feed, theme + locale switching, frameless window with custom title bar, embedded mascot PNG, Lucide-style vector icons. ~1700 lines of host code consuming jtUI.

## Documentation

- [`docs/INSTALL.md`](docs/INSTALL.md) — Detailed build / install / packaging
- [`docs/QUICKSTART.md`](docs/QUICKSTART.md) — Hello world to first dashboard
- [`docs/ARCHITECTURE.md`](docs/ARCHITECTURE.md) — Layer map, threading model, render pipeline
- [`platform/PORTING.md`](platform/PORTING.md) — How to port to macOS / Linux X11 / Wayland
- [`docs/architecture/`](docs/architecture/) — Deep architectural notes
- [`docs/dsl/css_to_token_mapping.md`](docs/dsl/css_to_token_mapping.md) — Mapping for upstream CSS frameworks (Element Plus, Naive UI, Arco, PrimeVue)

## Contributing

See [`CONTRIBUTING.md`](CONTRIBUTING.md). Conduct: [`CODE_OF_CONDUCT.md`](CODE_OF_CONDUCT.md).

## License

[MIT](LICENSE) © jtai team — Tseng Nenghun (`jwhna1@gmail.com`), Tang Xiansen.

Mascot, brand assets, screenshots: © jtai team, all rights reserved.
