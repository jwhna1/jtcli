#pragma once

#include <string>
#include <utility>

#include "hui/foundation/color.hpp"
#include "hui/object/widget.hpp"
#include "hui/property/command.hpp"
#include "hui/property/signal.hpp"
#include "hui/render/paint_context.hpp"
#include "hui/theme/theme.hpp"

// jtUI Button
// 维护：jtai 团队（曾能混 <jwhna1@gmail.com>）

namespace hui {

enum class ButtonVariant {
    Filled,    // 实心填色（主色按钮，图中主绿按钮）
    Outlined,  // 边框 + 透明底
    Ghost,     // 无边无底，hover 才出底色
    Text,      // 纯文本链接型（无边无底，hover 换色）
};

enum class ButtonSize {
    Small,     // 28px 高，字号 12，内边距 10
    Medium,    // 36px 高，字号 13，内边距 14（默认）
    Large,     // 44px 高，字号 15，内边距 20
};

class Button : public Widget {
  public:
    Button() = default;

    explicit Button(std::string text) : text_(std::move(text)) {}

    [[nodiscard]] std::string_view type_name() const noexcept override {
        return "Button";
    }

    [[nodiscard]] const std::string& text() const noexcept {
        return text_;
    }

    void set_text(std::string text);

    void set_command(Command command) {
        command_ = std::move(command);
    }

    void set_variant(ButtonVariant variant) noexcept;
    void set_size(ButtonSize size) noexcept;
    void set_tone(theme::Tone tone) noexcept;

    // 图标槽：左右各一。当前 PaintContext 只能画文本和几何体，
    // 所以图标用 utf8 字符串（可以是符号字符、emoji、或 icon font 码点）。
    // v2 接 icon font 后接口不变，只是字体切换。
    void set_leading_icon(std::string icon);
    void set_trailing_icon(std::string icon);

    [[nodiscard]] Signal<>& on_clicked() noexcept {
        return clicked_;
    }

    void click();

    void on_click(PointF) override;

    [[nodiscard]] bool paint_reacts_to_pressed() const noexcept override {
        return true;
    }

    bool tick(float delta) override;

    void paint(PaintContext& context) const override;

  private:
    std::string text_{"Button"};
    std::string leading_icon_{};
    std::string trailing_icon_{};
    Signal<> clicked_{};
    Command command_{};
    ButtonVariant variant_{ButtonVariant::Filled};
    ButtonSize size_{ButtonSize::Medium};
    theme::Tone tone_{theme::Tone::Accent};
    // 0 = 松开, 1 = 按到底。tick 指数衰减到 pressed() ? 1 : 0。
    float press_progress_{0.0F};
    mutable bool animation_primed_{false};
};

} // namespace hui
