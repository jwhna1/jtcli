#pragma once

#include "hui/foundation/geometry.hpp"
#include "hui/object/dirty_flags.hpp"
#include "hui/object/node.hpp"

namespace hui {

class Element : public Node {
public:
    [[nodiscard]] std::string_view type_name() const noexcept override {
        return "Element";
    }

    [[nodiscard]] const RectF& frame() const noexcept {
        return frame_;
    }

    // 渲染覆盖区。默认等于 frame() —— 大多数 widget 只在自己 frame 内
    // 画。少数 widget(Dropdown 下拉 panel、Popover、ContextMenu 等)
    // open 状态下会画到 frame 之外的"浮层区域",需要 override 返回 union
    // (frame, popup_rect),让 dirty_bounds_widget_tree 把浮层区一并算进
    // invalidate 范围 —— 否则 mark_dirty 后只刷新 trigger 矩形,popup
    // 区域在 back buffer 已经画好但屏幕未 invalidate,要等下次别的事件
    // 触发整窗 repaint 才能可见(表现为"点击下拉过很久才弹出菜单")。
    //
    // hit_test 是另一回事 — 用 hit_test() 自己 override,跟 paint bounds
    // 不必绑死;但 dirty bounds 必须 ≥ 真实绘制范围。
    [[nodiscard]] virtual RectF effective_paint_bounds() const noexcept {
        return frame_;
    }

    void set_frame(RectF frame) noexcept {
        if (frame_.x == frame.x && frame_.y == frame.y && frame_.width == frame.width &&
            frame_.height == frame.height) {
            return;
        }

        frame_ = frame;
        mark_dirty(DirtyFlags::Layout | DirtyFlags::Paint);
    }

    [[nodiscard]] bool visible() const noexcept {
        return visible_;
    }

    void set_visible(bool visible) noexcept {
        if (visible_ == visible) {
            return;
        }

        visible_ = visible;
        mark_dirty(DirtyFlags::Layout | DirtyFlags::Paint);
    }

    [[nodiscard]] DirtyFlags dirty_flags() const noexcept {
        return dirty_flags_;
    }

    // 子树（不含自己）累积的 dirty 摘要。整树扫描靠它剪枝：subtree_dirty_flags()
    // 和 dirty_flags() 都不含目标 flag 时，整个 subtree 可以跳过递归。
    [[nodiscard]] DirtyFlags subtree_dirty_flags() const noexcept {
        return subtree_dirty_;
    }

    void clear_dirty(DirtyFlags flags = DirtyFlags::All) noexcept {
        dirty_flags_ = dirty_flags_ & ~flags;
    }

    // 仅供"已经递归清完所有子"的代码使用（典型：renderer 一帧结束从 root 整树清）。
    // 如果只清自己 subtree_dirty 而子里仍有 dirty，下次 propagate 的早停判定会错。
    void clear_subtree_dirty(DirtyFlags flags = DirtyFlags::All) noexcept {
        subtree_dirty_ = subtree_dirty_ & ~flags;
    }

    // 外部（主题切换、host 应用逻辑）请求重绘。mark_dirty 是子类侵入式接口，
    // invalidate 是对外稳定入口。
    void invalidate(DirtyFlags flags = DirtyFlags::Paint) noexcept {
        mark_dirty(flags);
    }

    // 把整棵子树(含 self)的 frame 平移 (dx, dy)。jtUI Element 用绝对坐标 + Panel
    // 不自动 arrange children,host 把一个 page 的 root 在父坐标系里"位移"时若直
    // 接 set_frame 只会改自己,children 还停在原处 → 视觉错位(典型场景:caption
    // bar 之下塞 dashboard,dashboard 内部 widget 用 (0..body) 算的绝对 frame)。
    //
    // 本 API 把 (dx, dy) 累加到 self.frame 和递归到所有 Element 子的 frame,保持
    // 子之间相对位置不变。常见用法:host build_root 后整体 shift 到目标位置。
    void shift_subtree(float dx, float dy) noexcept {
        if (dx == 0.0F && dy == 0.0F) return;
        set_frame(RectF{frame_.x + dx, frame_.y + dy, frame_.width, frame_.height});
        for (const auto& child : children()) {
            if (auto* e = dynamic_cast<Element*>(child.get())) {
                e->shift_subtree(dx, dy);
            }
        }
    }

protected:
    void mark_dirty(DirtyFlags flags) noexcept {
        if (flags == DirtyFlags::None) {
            return;
        }
        dirty_flags_ |= flags;
        propagate_subtree_dirty(parent(), flags);
    }

    void on_child_added(Node& child) override {
        auto* elem = dynamic_cast<Element*>(&child);
        if (elem == nullptr) {
            return;
        }
        // 新挂上的子默认带 Structure dirty（Element 字段初始值），需要把 dirty 摘要
        // 冒到自身（含自己的 subtree_dirty_）。propagate 从 this 起步会先设到 this->subtree_dirty_。
        const DirtyFlags subtree = elem->dirty_flags_ | elem->subtree_dirty_;
        if (subtree == DirtyFlags::None) {
            return;
        }
        propagate_subtree_dirty(this, subtree);
    }

private:
    static void propagate_subtree_dirty(Node* node, DirtyFlags flags) noexcept {
        while (node != nullptr) {
            auto* element = dynamic_cast<Element*>(node);
            if (element != nullptr) {
                const DirtyFlags before = element->subtree_dirty_;
                element->subtree_dirty_ |= flags;
                if (before == element->subtree_dirty_) {
                    // 该祖先（及更上层）已经包含了我们要冒的全部 flag，早停。
                    return;
                }
            }
            node = node->parent();
        }
    }

    RectF frame_ {};
    bool visible_ {true};
    DirtyFlags dirty_flags_ {DirtyFlags::Structure};
    DirtyFlags subtree_dirty_ {DirtyFlags::None};
};

}  // namespace hui
