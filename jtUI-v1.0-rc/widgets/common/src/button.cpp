#include "hui/widgets/common/button.hpp"

#include <algorithm>
#include <cmath>

// jtUI Button 实现
// 维护：jtai 团队（曾能混 <jwhna1@gmail.com>）

namespace hui {

namespace {

struct SizeSpec {
    float font_size;
    float padding_x;
    float icon_gap;
    float radius;
};

SizeSpec spec_for(ButtonSize size) noexcept {
    switch (size) {
    case ButtonSize::Small:  return SizeSpec{12.0F, 10.0F, 6.0F, theme::radius().sm};
    case ButtonSize::Medium: return SizeSpec{13.0F, 14.0F, 8.0F, theme::radius().sm};
    case ButtonSize::Large:  return SizeSpec{15.0F, 20.0F, 10.0F, theme::radius().md};
    }
    return SizeSpec{13.0F, 14.0F, 8.0F, theme::radius().sm};
}

struct Palette {
    Color background;
    Color background_hover;
    Color background_pressed;
    Color border;
    Color border_hover;
    Color foreground;
};

Palette palette_for(ButtonVariant variant, theme::Tone tone, bool enabled) noexcept {
    const auto& c = theme::colors();
    const Color tone_color = theme::color_for(tone);
    const Color tone_hover = theme::hover_color_for(tone);
    const Color transparent = Color::from_rgba8(0U, 0U, 0U, 0U);

    if (!enabled) {
        // 通用禁用色：填色型灰底白字，其余型灰底灰字
        if (variant == ButtonVariant::Filled) {
            return Palette{c.bg_raised, c.bg_raised, c.bg_raised,
                           c.border, c.border, c.text_disabled};
        }
        return Palette{transparent, transparent, transparent,
                       c.border, c.border, c.text_disabled};
    }

    switch (variant) {
    case ButtonVariant::Filled:
        return Palette{tone_color, tone_hover, tone_color,
                       tone_color, tone_hover,
                       // Warning（黄）底在 light 下白字对比差，统一给 accent_fg 即白
                       c.accent_fg};
    case ButtonVariant::Outlined:
        return Palette{transparent, c.accent_soft, c.accent_soft,
                       tone_color, tone_hover, tone_color};
    case ButtonVariant::Ghost:
        return Palette{transparent, c.field_bg_hover, c.field_bg_active,
                       transparent, transparent, tone_color};
    case ButtonVariant::Text:
        return Palette{transparent, transparent, transparent,
                       transparent, transparent, tone_color};
    }
    return Palette{tone_color, tone_hover, tone_color,
                   tone_color, tone_hover, c.accent_fg};
}

}  // namespace

void Button::set_text(std::string text) {
    text_ = std::move(text);
    mark_dirty(DirtyFlags::Paint);
}

void Button::set_variant(ButtonVariant variant) noexcept {
    if (variant_ == variant) return;
    variant_ = variant;
    mark_dirty(DirtyFlags::Paint);
}

void Button::set_size(ButtonSize size) noexcept {
    if (size_ == size) return;
    size_ = size;
    mark_dirty(DirtyFlags::Paint);
}

void Button::set_tone(theme::Tone tone) noexcept {
    if (tone_ == tone) return;
    tone_ = tone;
    mark_dirty(DirtyFlags::Paint);
}

void Button::set_leading_icon(std::string icon) {
    leading_icon_ = std::move(icon);
    mark_dirty(DirtyFlags::Paint);
}

void Button::set_trailing_icon(std::string icon) {
    trailing_icon_ = std::move(icon);
    mark_dirty(DirtyFlags::Paint);
}

void Button::click() {
    clicked_.emit();
    command_.execute();
}

void Button::on_click(PointF) {
    if (enabled()) {
        click();
    }
}

bool Button::tick(float delta) {
    const float target = pressed() ? 1.0F : 0.0F;
    if (press_progress_ == target) {
        return false;
    }
    // 比 Switch 快一点（~80ms），press/release 是即时反馈，滑 150ms 会感觉粘手。
    constexpr float rate = 32.0F;
    const float step = (target - press_progress_) * std::clamp(delta * rate, 0.0F, 1.0F);
    float next = press_progress_ + step;
    if (std::abs(next - target) < 0.01F) {
        next = target;
    }
    press_progress_ = next;
    mark_dirty(DirtyFlags::Paint);
    return press_progress_ != target;
}

void Button::paint(PaintContext& context) const {
    animation_primed_ = true;

    const SizeSpec sz = spec_for(size_);
    const Palette pal = palette_for(variant_, tone_, enabled());
    const float t = enabled() ? std::clamp(press_progress_, 0.0F, 1.0F) : 0.0F;

    // base → pressed 线性插值复用原来的动画逻辑。
    const Color base = hovered() ? pal.background_hover : pal.background;
    const Color background{
        base.r + (pal.background_pressed.r - base.r) * t,
        base.g + (pal.background_pressed.g - base.g) * t,
        base.b + (pal.background_pressed.b - base.b) * t,
        base.a + (pal.background_pressed.a - base.a) * t,
    };
    const Color border = hovered() ? pal.border_hover : pal.border;

    if (background.a > 0.0F) {
        context.fill_rounded_rect(frame(), background, sz.radius);
    }
    if (border.a > 0.0F && variant_ != ButtonVariant::Filled) {
        context.stroke_rounded_rect(frame(), border, sz.radius, 1.0F);
    } else if (variant_ == ButtonVariant::Filled && background.a > 0.0F) {
        // 填色按钮加一圈极细的同色描边，视觉上更锐利
        context.stroke_rounded_rect(frame(), border, sz.radius, 1.0F);
    }

    // 内容排版：leading icon + text + trailing icon，整体居中。
    // PaintContext 当前没有 text measurement API，所以按"字符近似宽度"估一个
    // 粗略位置；等 PaintContext 补 measure_text 后精修。
    const bool has_leading = !leading_icon_.empty();
    const bool has_trailing = !trailing_icon_.empty();

    const float icon_col_w = sz.font_size + 4.0F;
    if (has_leading) {
        context.draw_text(
            RectF{frame().x + sz.padding_x, frame().y, icon_col_w, frame().height},
            leading_icon_, pal.foreground, TextAlignment::Center, sz.font_size, true);
    }
    if (has_trailing) {
        context.draw_text(
            RectF{frame().x + frame().width - sz.padding_x - icon_col_w, frame().y,
                   icon_col_w, frame().height},
            trailing_icon_, pal.foreground, TextAlignment::Center, sz.font_size, true);
    }

    // 文本占剩余中间区域
    const float text_left = frame().x + sz.padding_x + (has_leading ? icon_col_w + sz.icon_gap : 0.0F);
    const float text_right = frame().x + frame().width - sz.padding_x
                           - (has_trailing ? icon_col_w + sz.icon_gap : 0.0F);
    const RectF text_rect{text_left, frame().y, text_right - text_left, frame().height};
    context.draw_text(text_rect, text_, pal.foreground, TextAlignment::Center, sz.font_size, true);
}

} // namespace hui
