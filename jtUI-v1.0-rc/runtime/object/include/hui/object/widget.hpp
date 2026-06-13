#pragma once

#include <cstdint>

#include "hui/foundation/geometry.hpp"
#include "hui/object/element.hpp"
#include "hui/object/event.hpp"

namespace hui {

class PaintContext;

enum class WindowAction : std::uint8_t {
    None,
    DragMove,
    Minimize,
    ToggleMaximize,
    Close,
};

class Widget : public Element {
  public:
    virtual ~Widget() override = default;

    [[nodiscard]] std::string_view type_name() const noexcept override {
        return "Widget";
    }

    [[nodiscard]] bool enabled() const noexcept {
        return enabled_;
    }

    void set_enabled(bool enabled) noexcept {
        if (enabled_ == enabled) {
            return;
        }

        enabled_ = enabled;
        mark_dirty(DirtyFlags::Paint);
    }

    [[nodiscard]] bool focused() const noexcept {
        return focused_;
    }

    void set_focused(bool focused) noexcept {
        if (focused_ == focused) {
            return;
        }

        focused_ = focused;
        mark_dirty(DirtyFlags::Paint);
    }

    [[nodiscard]] bool hovered() const noexcept {
        return hovered_;
    }

    void set_hovered(bool hovered) noexcept {
        if (hovered_ == hovered) {
            return;
        }

        hovered_ = hovered;
        mark_dirty(DirtyFlags::Paint);
    }

    [[nodiscard]] bool pressed() const noexcept {
        return pressed_;
    }

    // paint() 是否读 pressed()。默认 false：大多数组件（Switch / Tabs / Checkbox
    // / Gauge / MetricCard / TextInput…）按下时视觉不变，按下去多走一遍 paint
    // 纯属浪费，点击响应会慢一拍。Button 之类会覆写为 true。
    [[nodiscard]] virtual bool paint_reacts_to_pressed() const noexcept {
        return false;
    }

    void set_pressed(bool pressed) noexcept {
        if (pressed_ == pressed) {
            return;
        }

        pressed_ = pressed;
        if (paint_reacts_to_pressed()) {
            mark_dirty(DirtyFlags::Paint);
        }
    }

    [[nodiscard]] virtual bool hit_test(PointF point) const noexcept {
        return visible() && frame().contains(point);
    }

    // IME 候选窗口跟随位置 — 输入法在 WM_IME_STARTCOMPOSITION 时调
    // ImmSetCompositionWindow 用这个值定位候选窗。返回值是 widget 自己
    // 客户区(window logical) 坐标,application 层会做 dpi_scale。默认
    // 返回 widget frame 左下角(够大多数 widget 用),文本编辑类 widget
    // (TextInput / EditorView) 应当 override 返回真实光标位置。
    [[nodiscard]] virtual PointF ime_caret_position() const {
        const auto f = frame();
        return PointF{f.x, f.y + f.height};
    }

    // 容器是否对子树做"绘制裁切"。true 时 paint_widget_tree 把 clip 与自己 frame
    // 取交集再传给 children,让超出自己边界的 child paint 命令被跳过(整个 child
    // 不在 viewport 内时直接 skip;部分超出时 child 仍 paint 整体,边缘像素可能
    // 溢出 — v1 接受,v2 加 PaintContext::push_clip 才严格)。ScrollView 用。
    [[nodiscard]] virtual bool clips_children() const noexcept {
        return false;
    }

    virtual void on_mouse_move(PointF) {}

    virtual void on_mouse_leave() {}

    virtual void on_press_changed(PointF, bool) {}

    virtual void on_click(PointF) {}

    [[nodiscard]] virtual bool accepts_focus() const noexcept {
        return false;
    }

    // VK_TAB 默认归 application 做焦点循环(advance_focus)。少数 widget
    // 需要把 Tab 当字符消费 —— 终端 (shell tab 补全) / 编辑器 (插入
    // 缩进) / IDE 风格的多行 TextArea。这些 widget override 返回 true,
    // application 的 WM_KEYDOWN 处理在 focused widget 是它们的时候
    // 不再 advance_focus,而是把 VK_TAB 走 dispatch_key_down 派发给
    // widget 自己处理。
    //
    // 注意:只有 focused widget 的 wants_tab 被 query —— 非 focused
    // widget 即便 returns true 也不影响 Tab 行为。设计上这跟 IME 的
    // text_input 路径同源:Tab 字符化是 widget-local 的语义选择。
    [[nodiscard]] virtual bool wants_tab() const noexcept {
        return false;
    }

    virtual bool on_text_input(char) {
        return false;
    }

    virtual bool on_key_down(std::int32_t) {
        return false;
    }

    // 系统拖放文件 / 文件夹落到本 widget 时调。paths 是 UTF-8 绝对路径,
    // position 是窗口客户坐标。返回 true 表示消费(stop bubble)。默认
    // 不消费 — 大多数 widget 不接受拖入,只有 FileBrowser 之类的会 override。
    virtual bool on_drop_files(const std::vector<std::string>& /*paths*/,
                                PointF /*position*/) {
        return false;
    }

    // 统一事件入口。EventDispatcher 在 capture/target/bubble 三个 phase 调到这里。
    // 默认实现：
    //   - capture / bubble 两个 phase 不做任何副作用、不消费事件 —— 想拦截事件
    //     的祖先 widget 自己 override 后判断 phase 并 set base.handled = true；
    //   - target phase 把事件按 EventKind 路由到旧的 on_xxx 虚函数，让现有 15+
    //     widget 不改一行就能享受新 dispatch 链；
    //   - on_text_input / on_key_down 的返回值表示是否消费，会被同步到 ev.handled。
    // override 后想保留默认 fan-out 行为，调 `Widget::on_event(ev)` 即可。
    virtual bool on_event(Event& ev) {
        EventBase& base = event_base(ev);
        if (base.phase != EventPhase::Target) {
            return false;
        }

        if (auto* mouse = std::get_if<MouseEvent>(&ev)) {
            switch (mouse->kind) {
            case EventKind::MouseMove:
                on_mouse_move(mouse->position);
                return false;
            case EventKind::MouseLeave:
                on_mouse_leave();
                return false;
            case EventKind::MouseDown:
                on_press_changed(mouse->position, true);
                return false;
            case EventKind::MouseUp:
                on_press_changed(mouse->position, false);
                return false;
            case EventKind::MouseClick:
                on_click(mouse->position);
                return false;
            default:
                return false;
            }
        }
        if (auto* key = std::get_if<KeyEvent>(&ev)) {
            if (key->kind == EventKind::KeyDown) {
                const bool consumed = on_key_down(key->key_code);
                if (consumed) {
                    base.handled = true;
                }
                return consumed;
            }
            return false;
        }
        if (auto* drop = std::get_if<DropFilesEvent>(&ev)) {
            const bool consumed = on_drop_files(drop->paths_utf8, drop->position);
            if (consumed) {
                base.handled = true;
            }
            return consumed;
        }
        if (auto* text = std::get_if<TextInputEvent>(&ev)) {
            // 旧 on_text_input 接口是 char。Code point 超出 ASCII 暂不分发到旧虚函数，
            // 等后续 IME / wide-char 通道补上来再扩。
            if (text->code_point <= 0xFFU) {
                const bool consumed = on_text_input(static_cast<char>(text->code_point));
                if (consumed) {
                    base.handled = true;
                }
                return consumed;
            }
            return false;
        }
        return false;
    }

    [[nodiscard]] virtual WindowAction window_action_at(PointF) const noexcept {
        return WindowAction::None;
    }

    virtual void paint(PaintContext&) const {}

    [[nodiscard]] virtual bool tick(float) {
        return false;
    }

    // measure / arrange 两遍布局。容器（FlexBox 等）重写。
    // 默认实现把 widget 当作叶子：measure 返回当前 frame 的 size 作为首选尺寸，
    // arrange 则将自己的 frame 设为父给定 frame，不递归 children。
    [[nodiscard]] virtual SizeF measure(SizeF /*available*/) const {
        return SizeF{frame().width, frame().height};
    }

    virtual void arrange(RectF frame_in) {
        set_frame(frame_in);
    }

  private:
    bool enabled_{true};
    bool focused_{false};
    bool hovered_{false};
    bool pressed_{false};
};

} // namespace hui
