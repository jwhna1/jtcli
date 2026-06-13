# QUICKSTART — Hello jtUI to a real dashboard

> 从 Hello world 到第一个有数据的仪表盘 / From hello world to a data-driven dashboard.

## 1. 30-second hello world

```cpp
// main.cpp
#include "jtui/jtui.hpp"

int main() {
    jtui::Application app;
    jtui::Window& win = app.create_window({.title = "Hello jtUI", .size = {640, 400}});

    auto root = std::make_unique<jtui::Panel>();
    root->set_role(jtui::PanelRole::Base);
    root->set_frame({0, 0, 640, 400});

    auto greeting = std::make_unique<jtui::Text>("Hello, jtUI!");
    greeting->set_preset(jtui::TextStylePreset::Display);
    greeting->set_alignment(jtui::TextAlignment::Center);
    greeting->set_frame({0, 180, 640, 50});
    root->append_child(std::move(greeting));

    win.set_content(std::move(root));
    return app.run();
}
```

```cmake
# CMakeLists.txt
cmake_minimum_required(VERSION 3.25)
project(hello_jtui LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 20)

set(HUI_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(HUI_BUILD_TESTS    OFF CACHE BOOL "" FORCE)
add_subdirectory(jtUI-v1.0-rc EXCLUDE_FROM_ALL)

add_executable(hello main.cpp)
target_link_libraries(hello PRIVATE jtui::api)
if(WIN32)
    set_target_properties(hello PROPERTIES WIN32_EXECUTABLE TRUE)
    target_compile_options(hello PRIVATE -municode)
    target_link_options(hello PRIVATE -municode)
endif()
```

Build & run on Windows:

```powershell
cmake -S . -B build -G Ninja
cmake --build build
.\build\hello.exe
```

## 2. Reactive button — `Property` + `Command`

```cpp
auto count = std::make_shared<jtui::Property<int>>(0);

auto label = std::make_unique<jtui::Text>("0");
auto* label_ptr = label.get();
count->changed().connect([label_ptr](int v) {
    label_ptr->set_content(std::to_string(v));
});

auto button = std::make_unique<jtui::Button>("Increment");
button->set_command(jtui::Command([count] { count->set(count->get() + 1); }));
```

`Property<T>::changed()` returns a `Signal<T>`. `Signal::connect(callback) → ConnectionId`. Save the id and call `disconnect(id)` in your widget destructor — otherwise an emit after the widget dies will UAF.

## 3. List view backed by a model

```cpp
struct Todo { std::string title; bool done; };

jtui::VectorListModel<Todo> model;
model.replace_all({{"Wire login", true}, {"Build dashboard", false}});

auto list = std::make_unique<jtui::ListView>();
list->set_item_height(48.0F);
list->set_item_spacing(4.0F);
list->set_frame({20, 20, 600, 360});
list->set_item_template([&model](std::size_t i) -> std::unique_ptr<jtui::Widget> {
    auto row = std::make_unique<jtui::Panel>();
    row->set_role(jtui::PanelRole::Raised);
    auto label = std::make_unique<jtui::Text>(model.at(i).title);
    label->set_frame({12, 12, 580, 24});
    row->append_child(std::move(label));
    return row;
});
list->set_model(&model);

// Critical: jtUI ListView::arrange isn't auto-called. After set_model, call:
list->arrange({20, 20, 600, 360});
```

`VectorListModel<T>` emits `changed()` when `replace_all / push_back / erase` is called. The ListView observes and re-creates child widgets.

## 4. Theme switching

```cpp
// Switch to light mode at runtime — every widget that calls
// jtui::theme::colors() in paint() picks up the new tokens on next frame.
jtui::theme::Theme::set(jtui::theme::ThemeMode::Light);

// Per-widget color overrides (e.g. tier-branded buttons):
auto override_ptr = std::make_unique<jtui::theme::TokenOverride>();
override_ptr->accent = jtui::Color::from_hex("#9333EA");  // purple "ultra" tier
button->set_token_override(std::move(override_ptr));
```

## 5. Background HTTP work

Don't `std::thread().detach()` directly — use `Application::run_async`:

```cpp
struct LoginResult { bool ok; std::string error; std::string token; };

app.run_async(
    // worker thread: HTTP / disk I/O
    [url, account, password]() -> LoginResult {
        WinHttpClient client(url);
        auto resp = client.login(account, password);
        return {resp.ok, resp.message, resp.token};
    },
    // back on UI thread: update Property
    [self](LoginResult r) {
        self->busy.set(false);
        if (!r.ok) self->last_error.set(r.error);
        else self->token.set(r.token);
    }
);
```

The Application destructor waits for in-flight workers to finish, so worker threads can safely access `*this` and any host objects with the same lifetime as Application.

## 6. Real-time canvas — 60 Hz audio meter

```cpp
jtui::RealtimeSource<float> level_source;

// Producer (audio callback thread, ~100 Hz):
audio_callback = [&level_source](float rms) { level_source.publish(rms); };

// Consumer (paint thread):
auto canvas = std::make_unique<jtui::RealtimeCanvas>();
canvas->set_frame({20, 20, 200, 30});
canvas->bind_source<float>(&level_source);
canvas->set_draw_callback([](jtui::PaintContext& ctx) {
    // closure captures canvas raw pointer to lazy-read frame after shifts
    // and lazy-read latest source value via canvas->latest<float>()
});
```

`bind_source` makes the canvas tick every frame and check the source's atomic `generation()`. When generation changes, paint dirty is set. No allocations on the publish path.

## 7. Frameless window with custom title bar

```cpp
jtui::WindowOptions opts;
opts.title = "My App";
opts.frameless = true;     // no system chrome
opts.resizable = true;     // still allow drag-resize via WM_NCHITTEST
opts.size = {1280, 800};
jtui::Window& win = app.create_window(opts);

// Inside your widget tree, return WindowAction::DragMove from window_action_at()
// to mark a region as the draggable caption; WindowAction::Minimize / ToggleMaximize
// / Close for caption buttons. Window resize edges are auto-detected.
```

See LongClaw client (`/home/jz/longclaw_jtui/src/components/shell/CustomTitleBar.cpp`) for a complete real-world example with mascot, sidebar toggle, theme/locale pills, and three caption buttons.

## 8. Where to go next

- Browse `examples/gallery/` source for a 6-section reference app
- Read [`docs/ARCHITECTURE.md`](ARCHITECTURE.md) for layer-by-layer design
- Look at `/home/jz/longclaw_jtui/` for a production-grade consumer
- Look at `api/include/jtui/jtui.hpp` for the full type list
