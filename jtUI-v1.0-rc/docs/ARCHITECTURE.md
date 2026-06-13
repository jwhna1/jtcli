# ARCHITECTURE — jtUI v1 layer map and design notes

> 分层、线程模型、渲染管线、关键设计决策 / Layer map, threading model, render pipeline, key decisions.

## Table of contents

1. [Layer map](#1-layer-map)
2. [Object model](#2-object-model)
3. [Reactive primitives](#3-reactive-primitives)
4. [Event dispatch](#4-event-dispatch)
5. [Layout](#5-layout)
6. [Render pipeline](#6-render-pipeline)
7. [Theming](#7-theming)
8. [Real-time channel](#8-real-time-channel)
9. [Application loop & threading](#9-application-loop--threading)
10. [Platform abstraction](#10-platform-abstraction)
11. [Key design decisions](#11-key-design-decisions)

## 1. Layer map

| Layer | Purpose | Platform-neutral? |
|---|---|---|
| `runtime/foundation` | `Color`, `RectF`, `SizeF`, `PixelBuffer`, `AlphaMode` | ✓ |
| `runtime/object` | `Node`, `Element`, `Widget`, `DirtyFlags` | ✓ |
| `runtime/property` | `Property<T>`, `Signal<...>`, `Command`, `RealtimeSource<T>`, `LatestValue<T>`, `RealtimeRingBuffer<T>` | ✓ |
| `runtime/event` | `Event`, `EventDispatcher`, hit-test, capture/target/bubble | ✓ |
| `runtime/layout` | `FlexBox`, `Length`, `Edges` | ✓ |
| `runtime/render` | `PaintContext` (intermediate representation) | ✓ |
| `runtime/theme` | `theme::Theme`, semantic color tokens, dark/light + per-widget overrides | ✓ |
| `runtime/media` | `IVideoDecoder`, `IAudioDecoder`, `IAudioOutput` interfaces + null fallback | ✓ |
| `widgets/basic` | `Panel`, `Text`, `FlexBox`, `ListView`, `ScrollView`, `WindowFrame`, `TitleBar` | ✓ |
| `widgets/common` | `Button`, `TextInput`, `Tabs`, `Dialog`, `Slider`, `Checkbox`, `Switch`, `Toolbar`, `Dropdown`, `Popover`, `Gauge`, `Tooltip`, `Badge`, ... | ✓ |
| `widgets/media` | `VideoPlayer`, `VideoView`, `AudioPlayer`, `Timeline`, `LevelMeter`, `WaveformView`, `RealtimeCanvas` | ✓ |
| `runtime/app` | `Application`, `Window`, message loop, D2D paint replay | **Win32** |
| `platform/win32` | Media Foundation video / audio decoder, WASAPI output | Windows |
| `api` | `jtui::` facade — single header, INTERFACE library | ✓ |
| `ffi/c_api` | C ABI for future bindings | ✓ |

## 2. Object model

```
Node                     base, owns children<unique_ptr<Node>>, has parent*
└── Element              adds frame (RectF), visible, dirty_flags + subtree_dirty summary
    └── Widget           adds enabled, focused, hovered, pressed, paint(), tick(), arrange()
        └── Panel        background fill (theme.bg_*) + role
        └── Text         DirectWrite glyph rendering
        └── Button       hover/press visuals + Command dispatch
        └── ...
```

`Element::set_frame` only updates own frame — does **not** recurse to children. To translate a whole subtree, use `Element::shift_subtree(dx, dy)`. This is a deliberate design choice; see [Key decisions](#11-key-design-decisions).

`DirtyFlags` is a bitset:

| Flag | Meaning |
|---|---|
| `Structure` | Children added/removed/reordered |
| `Layout` | Need to re-arrange children |
| `Paint` | Need to re-paint |
| `All` | All of the above |

`Element::subtree_dirty_` is a *summary* bitset of the entire subtree (excluding self). Set by `mark_dirty` propagating up the parent chain. Lets the renderer short-circuit traversal:

```
if ((node.dirty_flags() | node.subtree_dirty_flags()) & DirtyFlags::Paint) {
    paint(node);
    for (auto& c : node.children()) walk(c);
}
// else: skip whole subtree
```

## 3. Reactive primitives

`Property<T>`:
- Holds a `T`
- `get() const → const T&` / `set(T) → bool changed`
- `changed() → Signal<T>&` — subscribe with `connect(callback) → ConnectionId`

`Signal<...Args>`:
- Multi-cast publish. `emit(args...)` calls all live connections.
- `connect / disconnect` thread-safe. **Emit not thread-safe** by design — call from one thread (typically UI).

`Command`:
- `Command(std::function<void()>)` — bind once
- `execute()` from button click handler
- `set_enabled(bool)` — Button reads this to disable visuals
- Useful for shared actions (Ctrl+S menu + toolbar button + keybind triggering same handler)

`Property<T>` is just `T + Signal<T>` glued together. No magic. No MOC. Includes `<functional>` only.

## 4. Event dispatch

`EventDispatcher::dispatch(root, event)`:

1. **Hit test** — walk widget tree top-down, find the widget at `event.position` (skipping `visible=false` and `enabled=false`). Build the path from root to target.
2. **Capture phase** — call each widget on the path in root→target order with `event.phase = Capture`. Any widget can `event.stop_propagation()`.
3. **Target phase** — call the target widget with `event.phase = Target`.
4. **Bubble phase** — call each widget in target→root order with `event.phase = Bubble`.

Widgets override `on_event(Event&)` to participate. Default behaviour does nothing.

Press capture: when `MouseDown` is dispatched, the dispatcher remembers the pressed widget. Subsequent `MouseMove` and `MouseUp` go to the same widget even if the cursor leaves its frame. Released on `MouseUp` (anywhere) or window blur.

Keyboard:
- Application-level `Shortcut` matched first (e.g. Ctrl+B) — short-circuits widget dispatch.
- Otherwise dispatched to focused widget. `KeyEvent` carries `code`, `ctrl`, `shift`, `alt`.
- `TextInputEvent` for character input.

## 5. Layout

Two patterns coexist:

**Absolute positioning (default):** Widget owners call `set_frame(rect)` with global coordinates. `Panel` doesn't auto-arrange children.

**FlexBox container:** `FlexBox::arrange(rect)` recursively sizes/positions children based on `FlexItem::flex_basis`, `flex_grow`, `align`, `justify`. `LayoutDirection::Row` / `Column`. Mirrors CSS Flexbox subset.

`Widget::measure(SizeF available) → SizeF preferred` — bottom-up size negotiation.
`Widget::arrange(RectF given)` — top-down placement. Containers override and recurse.

## 6. Render pipeline

```
1. Frame begin (WM_PAINT or animation tick)
2. Walk widget tree, call paint(PaintContext&) on every dirty subtree
3. PaintContext accumulates a list of DrawCommand (intermediate representation)
4. Renderer (Direct2D backend) replays the list to ID2D1RenderTarget:
   - FillRect / StrokeRect / FillRoundedRect / StrokeRoundedRect
   - FillEllipse / StrokeEllipse
   - Line, Bezier (PathGeometry + AddBezier)
   - FillPolygon (PathGeometry + AddLines + closed figure)
   - FillGradientRect (LinearGradientBrush, top→bottom)
   - Text (DirectWrite IDWriteTextFormat, with Trailing/Center/Leading alignment)
   - DrawTexture (CreateBitmap from PixelBuffer + alpha mode hint)
5. EndDraw + Present to window via DXGI
6. Clear all DirtyFlags
```

`DrawCommand` is a plain struct (`std::vector<DrawCommand>` is the IR). This separation lets us swap the backend (Skia, WebGPU, software raster) without touching widget code.

Per-frame render target: brushes and text formats are session-cached (one `ID2D1SolidColorBrush` per unique `Color`, one `IDWriteTextFormat` per unique `(font_size, bold, alignment)` tuple). LinearGradientBrush is created per draw (gradient combinations are usually unique).

Anti-aliasing is set per-command:
- `ALIASED` for axis-aligned fills (faster, sharper)
- `PER_PRIMITIVE` for everything else (rounded rect, ellipse, line, path, gradient)

## 7. Theming

`theme::SemanticColor`: 30+ named tokens (`bg_base`, `bg_surface`, `text_primary`, `text_secondary`, `accent`, `danger`, `warning`, `border`, ...).

`theme::Theme::set(ThemeMode::Light | Dark)`:
- Resolves a different `SemanticColor` table
- Emits `theme::Theme::changed()` signal
- Widgets that call `theme::colors()` in `paint()` automatically pick up new values on next frame

`TokenOverride`:
- `std::optional<Color>` per field — null fields fall through to global theme
- `Widget::set_token_override(std::unique_ptr<TokenOverride>)` for per-widget customization
- Use case: tier-branded sidebar items (free=green, pro=blue, ultra=purple, vps=cyan)
- Resolved via `theme::resolve(token_override_.get())` instead of `theme::colors()`

## 8. Real-time channel

For high-frequency producers (audio at 100 Hz, video at 30-60 fps, sensor feeds at 1 kHz):

`RealtimeSource<T>`:
- `publish(T value)` — atomic write + bump `generation()` counter
- No allocation on publish path
- No signal emit (signals are not lock-free)

`LatestValue<T>`: read-side accessor, returns the most recent published value.

`RealtimeRingBuffer<T>`: read-side ring of last N values (for waveform / scope widgets).

`RealtimeCanvas::bind_source<T>(source)`:
- Tick every frame, compare `source.generation()` against last seen
- If changed → mark `Paint` dirty
- Tick always returns true while bound, keeping the animation timer active

Producer can be on any thread. Consumer (the canvas paint) is always on the UI thread. Atomics guarantee value visibility.

## 9. Application loop & threading

`Application::run()` starts the Win32 message pump:

```
while (GetMessage(&msg)) {
    if (try_invoke_shortcut(msg)) continue;     // Ctrl+B etc
    TranslateMessage(&msg);
    DispatchMessageW(&msg);                     // → WndProc → EventDispatcher
}
```

`WM_PAINT` triggers tree walk + `BeginDraw / EndDraw`.
`WM_SIZE` emits `Window::on_resized`.
`WM_KEYDOWN/CHAR/MOUSEMOVE/...` → `EventDispatcher`.
`WM_APP+1` → deferred repaint.
`WM_APP+2` → drain `pending_callbacks_`.

`Application::post(callback)`: thread-safe — push to `pending_callbacks_` under mutex, `PostMessageW(WM_APP+2)` to wake the loop. UI thread drains in next pump iteration.

`Application::run_async(work, completion)`:
- Spawn `std::thread`, increment `in_flight_workers_`
- Worker calls `work()` — typically blocking HTTP / disk I/O
- Worker calls `post([completion, result] { completion(result); })`
- Worker decrements `in_flight_workers_`, signals condition variable
- `~Application()` waits for `in_flight_workers_ == 0` before returning

This eliminates the UAF window between worker completion and Application destruction.

## 10. Platform abstraction

Currently:
- All `runtime/object`, `runtime/property`, `runtime/event`, `runtime/layout`, `runtime/render`, `runtime/theme`, `widgets/*` is platform-neutral and compiles on Linux GCC/Clang.
- `runtime/app/src/application.cpp` is Win32-only via `#if defined(_WIN32)`. Non-Windows builds get an `Application::run() { return 0; }` stub.
- `platform/win32/src/media/` is Windows-only (Media Foundation + WASAPI).

To port to a new platform: implement an `INativeBackend` interface (window create/destroy, message pump, post wakeup, paint replay). See [`platform/PORTING.md`](../platform/PORTING.md) for the recommended interface and per-platform work estimates.

## 11. Key design decisions

### Absolute coordinates by default

`Element::set_frame` doesn't propagate to children. `Panel` doesn't auto-arrange.

**Why:** Simple paint path (just read `widget.frame()` and draw absolute), and most real layouts are flex-driven or one-shot (page mounted at known offset). Container widgets (`FlexBox`, `ListView`) arrange children explicitly. For "I just want to translate this whole subtree" use `Element::shift_subtree(dx, dy)`.

### `hui::` internal vs `jtui::` public

All core code is in `hui::` (a historical codename = "hybrid UI"). The public façade re-exports to `jtui::`. Host code only uses `jtui::` and one include.

**Why:** Lets us refactor `hui::` internals (split files, rename classes, change inheritance) without breaking downstream apps. The `jtui::` symbol set is the API contract.

### DrawCommand IR between paint and renderer

`paint(PaintContext&)` produces a list of `DrawCommand`. The renderer consumes it.

**Why:** Backend swap (Skia / WebGPU / software) doesn't touch widget code. Also lets us introduce damage tracking, command sorting, occlusion culling, batching — all without widgets caring.

### Deferred work via `post`, not direct execution

Inside an event handler, you might want to destroy the current widget tree and replace it with a new one. Doing that directly is UAF (the dispatcher is still walking the old path).

`Application::post(rebuild)` defers the work to after the current message returns. It's used for: theme switch, locale switch, login/logout transitions, window resize handling.

### `RealtimeSource` separated from `Property`

Properties trigger `Signal::emit` synchronously, which walks all subscribers. At 60 Hz × 4 audio channels, that's 240 callbacks/sec — measurable.

`RealtimeSource` does no callbacks. Producer just bumps a generation counter. Consumer polls in its tick. Allocation-free, lock-free, ideal for audio meter / video frame / sensor stream.

### Win32-first, multi-platform via clean abstraction

We picked one platform and shipped a real product on it. Multi-platform comes via the documented `INativeBackend` interface in [`platform/PORTING.md`](../platform/PORTING.md), not as a "everything works everywhere v1.0" promise that nothing actually delivers.

---

For older detailed notes:
- [`docs/architecture/spec_vs_code_gap.md`](architecture/spec_vs_code_gap.md) — early spec vs implemented code diff
- [`docs/architecture/jtui_v1_first_components.md`](architecture/jtui_v1_first_components.md) — first 8 widgets implementation log
- [`docs/architecture/roadmap_v2.md`](architecture/roadmap_v2.md) — what comes after v1.0
