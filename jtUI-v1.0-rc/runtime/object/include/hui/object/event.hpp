#pragma once

#include <cstdint>
#include <string>
#include <variant>
#include <vector>

#include "hui/foundation/geometry.hpp"

// jtUI event 数据定义
// 维护：jtai 团队（曾能混 <jwhna1@gmail.com>），创建于 2026-04-24
//
// 这份头放在 hui::object 层（而不是 hui::event），是因为 Widget::on_event(Event&)
// 需要它，而 hui::event 又依赖 hui::object（EventDispatcher 摸 Widget），形成循环。
// 把纯数据类型下沉一层即可。EventDispatcher 仍在 hui::event。
// `runtime/event/include/hui/event/events.hpp` 保留为转发头以兼容旧 include。

namespace hui {

enum class EventPhase : std::uint8_t {
    Capture,
    Target,
    Bubble,
};

enum class EventKind : std::uint8_t {
    MouseMove,
    MouseEnter,
    MouseLeave,
    MouseDown,
    MouseUp,
    MouseClick,
    MouseWheel,
    KeyDown,
    KeyUp,
    TextInput,
    FocusIn,
    FocusOut,
    // 系统拖放(桌面/资源管理器 → jtUI 窗口)。Win32 路径走 WM_DROPFILES
    // 直传文件路径列表;P2 期切 IDropTarget 时仅替换 host 端 Win32 hook,
    // 本数据结构不变。
    DropFiles,
};

enum class MouseButton : std::uint8_t {
    Left,
    Right,
    Middle,
};

// 旧版本兼容别名（已存在的 EventType 枚举）
enum class EventType : std::uint8_t {
    MouseMove = static_cast<std::uint8_t>(EventKind::MouseMove),
    MouseDown = static_cast<std::uint8_t>(EventKind::MouseDown),
    MouseUp = static_cast<std::uint8_t>(EventKind::MouseUp),
    KeyDown = static_cast<std::uint8_t>(EventKind::KeyDown),
    KeyUp = static_cast<std::uint8_t>(EventKind::KeyUp),
};

// 所有事件的公共部分。phase + handled 是分发链共用语义。
struct EventBase {
    EventPhase phase{EventPhase::Target};
    bool handled{false};

    void accept() noexcept {
        handled = true;
    }
};

struct MouseEvent : EventBase {
    EventKind kind{EventKind::MouseMove};
    EventType type{EventType::MouseMove};
    PointF position{};
    MouseButton button{MouseButton::Left};
    bool pressed{false};
    float wheel_delta{0.0F};
};

struct KeyEvent : EventBase {
    EventKind kind{EventKind::KeyDown};
    EventType type{EventType::KeyDown};
    std::int32_t key_code{0};
    bool repeat{false};
    // 修饰键状态。Shift 让 TextInput 等组件做"扩展选区"等行为；ctrl / alt 留给后续
    // gesture / shortcut / IME。WM_KEYDOWN 路径在 application.cpp 抓 GetKeyState 填进来。
    bool shift{false};
    bool ctrl{false};
    bool alt{false};
};

struct TextInputEvent : EventBase {
    char32_t code_point{0};
};

struct FocusEvent : EventBase {
    EventKind kind{EventKind::FocusIn};
};

// 系统拖放落到窗口时,host 把文件路径列表(UTF-8)+ 落点位置(窗口客户坐标)
// 打包成 DropFilesEvent 派发。落点用来 hit-test 找到承接 widget(跟鼠标
// 一样的 build_path),paths_utf8 是绝对路径,文件和文件夹混合;widget 自
// 行决定是否 std::filesystem::recursive_directory_iterator 展开目录。
struct DropFilesEvent : EventBase {
    EventKind kind{EventKind::DropFiles};
    PointF position{};
    std::vector<std::string> paths_utf8{};
};

using Event = std::variant<MouseEvent, KeyEvent, TextInputEvent, FocusEvent,
                            DropFilesEvent>;

// 任何 Event 子类型 → 公共 EventBase 引用。dispatch 阶段读写 phase/handled 用。
[[nodiscard]] inline EventBase& event_base(Event& ev) noexcept {
    return std::visit([](auto& e) -> EventBase& { return e; }, ev);
}

[[nodiscard]] inline const EventBase& event_base(const Event& ev) noexcept {
    return std::visit([](const auto& e) -> const EventBase& { return e; }, ev);
}

}  // namespace hui
