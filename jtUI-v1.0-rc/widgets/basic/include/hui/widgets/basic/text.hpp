#pragma once

#include <string>
#include <utility>

#include "hui/foundation/color.hpp"
#include "hui/object/widget.hpp"
#include "hui/render/paint_context.hpp"
#include "hui/theme/theme.hpp"

namespace hui {

// 文本语义角色。paint 时按 role 去 theme 查颜色；需要 accent 色（成功绿）时用 Accent。
enum class TextRole {
    Primary,    // 正文、标题 → text_primary
    Secondary,  // 副文本 → text_secondary
    Muted,      // 说明 / helper → text_muted
    Disabled,   // 禁用态 → text_disabled
    Inverse,    // 盖在 accent 上的白字 → text_inverse
    Accent,     // 强调色文字 → accent
    Danger,     // 报错 / 危险文字 → danger
    Warning,    // 警示 → warning
    Info,       // 提示 → info
};

// 常用字号的语义 preset，避免业务代码到处写 14.0F / 19.0F 魔数。
// 运行时会查 theme.typography 对应阶梯。
enum class TextStylePreset {
    Display,
    Title,
    Heading,
    Subtitle,
    Body,
    Label,
    Caption,
};

class Text : public Widget {
public:
    Text() = default;

    explicit Text(std::string content)
        : content_(std::move(content)) {
    }

    [[nodiscard]] std::string_view type_name() const noexcept override {
        return "Text";
    }

    [[nodiscard]] const std::string& content() const noexcept {
        return content_;
    }

    void set_content(std::string content) {
        content_ = std::move(content);
        mark_dirty(DirtyFlags::Paint);
    }

    void set_role(TextRole role) noexcept {
        if (role_ == role) {
            return;
        }
        role_ = role;
        mark_dirty(DirtyFlags::Paint);
    }

    [[nodiscard]] TextRole role() const noexcept {
        return role_;
    }

    // 显式指定字号（单位 px）。不调则使用 preset。
    void set_font_size(float font_size) noexcept {
        font_size_override_ = font_size;
        mark_dirty(DirtyFlags::Paint);
    }

    void set_bold(bool bold) noexcept {
        bold_override_ = bold;
        explicit_bold_ = true;
        mark_dirty(DirtyFlags::Paint);
    }

    // 按 theme.typography 阶梯拿字号 + 字重。
    void set_preset(TextStylePreset preset) noexcept {
        preset_ = preset;
        mark_dirty(DirtyFlags::Paint);
    }

    void set_alignment(TextAlignment alignment) noexcept {
        alignment_ = alignment;
        mark_dirty(DirtyFlags::Paint);
    }

    void paint(PaintContext& context) const override {
        const theme::TextStyle style = resolve_style();
        const float size = font_size_override_ > 0.0F ? font_size_override_ : style.size;
        const bool bold = explicit_bold_ ? bold_override_
                                         : static_cast<int>(style.weight) >= 600;
        context.draw_text(frame(), content_, resolve_color(), alignment_, size, bold);
    }

private:
    [[nodiscard]] Color resolve_color() const noexcept {
        const auto& c = theme::colors();
        switch (role_) {
        case TextRole::Primary:   return c.text_primary;
        case TextRole::Secondary: return c.text_secondary;
        case TextRole::Muted:     return c.text_muted;
        case TextRole::Disabled:  return c.text_disabled;
        case TextRole::Inverse:   return c.text_inverse;
        case TextRole::Accent:    return c.accent;
        case TextRole::Danger:    return c.danger;
        case TextRole::Warning:   return c.warning;
        case TextRole::Info:      return c.info;
        }
        return c.text_primary;
    }

    [[nodiscard]] const theme::TextStyle& resolve_style() const noexcept {
        const auto& t = theme::typography();
        switch (preset_) {
        case TextStylePreset::Display:  return t.display;
        case TextStylePreset::Title:    return t.title;
        case TextStylePreset::Heading:  return t.heading;
        case TextStylePreset::Subtitle: return t.subtitle;
        case TextStylePreset::Body:     return t.body;
        case TextStylePreset::Label:    return t.label;
        case TextStylePreset::Caption:  return t.caption;
        }
        return t.body;
    }

    std::string content_ {};
    TextRole role_ {TextRole::Primary};
    TextStylePreset preset_ {TextStylePreset::Body};
    float font_size_override_ {0.0F};  // 0 = 走 preset
    bool bold_override_ {false};
    bool explicit_bold_ {false};
    TextAlignment alignment_ {TextAlignment::Leading};
};

}  // namespace hui
