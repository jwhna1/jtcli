#pragma once

#include "hui/foundation/color.hpp"
#include "hui/object/widget.hpp"
#include "hui/render/paint_context.hpp"
#include "hui/theme/theme.hpp"

namespace hui {

// Panel 背景来自 theme.bg_surface。要做整窗背景、卡片、二级面板的时候
// 用不同的 Role 区分层级。
//
// 坐标模型:Panel 不参与布局调度 — children 用 *绝对* 坐标(set_frame 传整窗
// 坐标系下的 RectF)而不是相对父 panel。Panel::set_frame 只改自己的 frame,
// 不会自动平移 children。要把整棵 subtree 移到新位置,用 Element::shift_subtree
// (dx, dy)。这是有意识的设计 — 简化 paint(D2D 直接拿绝对坐标),允许任意
// 自由定位;代价是手动 shift。需要"父 frame 改 → 子自动跟着"的语义请用
// FlexBox / GridBox / ListView 等真容器(它们重写了 arrange 主动 set 子 frame)。
enum class PanelRole {
    Base,        // 根面板，铺整窗 → theme.bg_base
    Surface,     // 一级面板 → theme.bg_surface
    SurfaceAlt,  // 二级面板 / 卡片区 → theme.bg_surface_alt
    Raised,      // 卡片 / dialog 背景 → theme.bg_raised
};

class Panel : public Widget {
public:
    [[nodiscard]] std::string_view type_name() const noexcept override {
        return "Panel";
    }

    void set_role(PanelRole role) noexcept {
        if (role_ == role) {
            return;
        }
        role_ = role;
        mark_dirty(DirtyFlags::Paint);
    }

    [[nodiscard]] PanelRole role() const noexcept {
        return role_;
    }

    void paint(PaintContext& context) const override {
        context.fill_rect(frame(), resolve_background());
    }

private:
    [[nodiscard]] Color resolve_background() const noexcept {
        const auto& c = theme::colors();
        switch (role_) {
        case PanelRole::Base:       return c.bg_base;
        case PanelRole::Surface:    return c.bg_surface;
        case PanelRole::SurfaceAlt: return c.bg_surface_alt;
        case PanelRole::Raised:     return c.bg_raised;
        }
        return c.bg_surface;
    }

    PanelRole role_ {PanelRole::Base};
};

}  // namespace hui
