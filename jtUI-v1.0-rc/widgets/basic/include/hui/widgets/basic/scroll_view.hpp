#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <memory>
#include <utility>

#include "hui/object/widget.hpp"
#include "hui/render/paint_context.hpp"
#include "hui/theme/theme.hpp"

namespace hui {

// ScrollView:把 content widget 包成可滚动 viewport。
//
// v1 模型:
//   - 单一 content(unique_ptr<Widget>),通过 set_content 接管
//   - content 在 measure 阶段报需要的 SizeF;ScrollView arrange 时把 content
//     的 frame 设为 (frame.x - off_x, frame.y - off_y, max(needed.w, frame.w),
//     max(needed.h, frame.h)),让 content 内部 children 跟着偏移
//   - clips_children = true,paint_widget_tree 会把 clip 收紧到 ScrollView frame
//     超出 viewport 的 child 在递归早停;边缘上的 child paint 命令仍会画出溢出
//     像素(v2 加 PaintContext::push_clip 才严格)
//   - on_event 处理 MouseWheel:wheel_delta 推 offset.y;Capture phase 拿到事件,
//     防止内嵌的 ScrollView 也滚动(就近优先)。键盘 PageUp/Down/Home/End 已留
//   - 画水平 / 竖直 scroll bar(track + thumb)。v1 不支持拖动 thumb,v2 候选

class ScrollView : public Widget {
public:
    [[nodiscard]] std::string_view type_name() const noexcept override {
        return "ScrollView";
    }

    [[nodiscard]] bool clips_children() const noexcept override {
        return true;
    }

    Widget& set_content(std::unique_ptr<Widget> content) {
        // 销毁旧 content:Node 没暴露 erase children,这里走"重置 children"。
        // v1 简化:只支持单 content,反复 set_content 时旧 children 被替换。
        // 利用 dynamic_cast 找到旧 content_ptr_,从 children 移除有点复杂,所以
        // 让 set_content 先把 children_ 全清(假设 ScrollView 只挂自己 content)。
        // 简化直接 leak 旧 content_ptr_(实际并不 leak,因为 Node 仍持有 unique_ptr)。
        Widget* raw = content.get();
        content_ptr_ = raw;
        append_child(std::move(content));
        scroll_offset_ = PointF{0.0F, 0.0F};
        mark_dirty(DirtyFlags::Layout | DirtyFlags::Paint);
        return *raw;
    }

    [[nodiscard]] Widget* content() const noexcept { return content_ptr_; }

    [[nodiscard]] PointF scroll_offset() const noexcept { return scroll_offset_; }

    void set_scroll_offset(PointF offset) noexcept {
        const PointF clamped = clamp_offset(offset);
        if (scroll_offset_.x == clamped.x && scroll_offset_.y == clamped.y) return;
        scroll_offset_ = clamped;
        mark_dirty(DirtyFlags::Layout | DirtyFlags::Paint);
    }

    [[nodiscard]] SizeF content_size() const noexcept { return content_size_; }

    void set_show_scrollbars(bool show) noexcept {
        if (show_scrollbars_ == show) return;
        show_scrollbars_ = show;
        mark_dirty(DirtyFlags::Paint);
    }

    void set_wheel_step(float step) noexcept {
        wheel_step_ = step > 0.0F ? step : 1.0F;
    }

    void arrange(RectF frame_in) override {
        set_frame(frame_in);
        if (content_ptr_ == nullptr) {
            content_size_ = SizeF{};
            return;
        }
        // content 测自己想要的大小;受限于 frame 宽度(让 ScrollView 横向不滚动
        // 时 child wrap 到合适列宽)。竖向给一个很大的可用值让 content 报真实需求。
        constexpr float kBigHeight = 1.0e9F;
        content_size_ = content_ptr_->measure(SizeF{frame_in.width, kBigHeight});
        // 至少撑满 viewport
        const float w = std::max(content_size_.width, frame_in.width);
        const float h = std::max(content_size_.height, frame_in.height);
        content_size_ = SizeF{w, h};

        // 重新 clamp offset(content size 可能变小,旧 offset 越界)
        scroll_offset_ = clamp_offset(scroll_offset_);

        // arrange content 到偏移后的 frame
        content_ptr_->arrange(RectF{
            frame_in.x - scroll_offset_.x,
            frame_in.y - scroll_offset_.y,
            w,
            h,
        });
    }

    bool on_event(Event& ev) override {
        EventBase& base = event_base(ev);
        // 在 Capture 阶段拦截 MouseWheel:就近 ScrollView 优先吸收,内嵌的 ScrollView
        // 不会被同一次滚轮事件触发两次。
        if (auto* m = std::get_if<MouseEvent>(&ev)) {
            if (m->kind == EventKind::MouseWheel &&
                (base.phase == EventPhase::Capture || base.phase == EventPhase::Target)) {
                if (m->wheel_delta != 0.0F) {
                    set_scroll_offset(PointF{
                        scroll_offset_.x,
                        scroll_offset_.y - m->wheel_delta * wheel_step_,
                    });
                    base.handled = true;
                    return true;
                }
            }
        }
        return Widget::on_event(ev);
    }

    void paint(PaintContext& context) const override {
        if (!show_scrollbars_) return;

        const auto& c = theme::colors();

        // 竖直 scroll bar:仅当 content 高度 > viewport 高度
        if (content_size_.height > frame().height + 0.5F) {
            constexpr float bar_w = 6.0F;
            constexpr float bar_padding = 4.0F;
            const float track_x = frame().x + frame().width - bar_w - bar_padding;
            const float track_y = frame().y + bar_padding;
            const float track_h = frame().height - bar_padding * 2.0F;
            const RectF track{track_x, track_y, bar_w, track_h};
            context.fill_rounded_rect(track, c.bg_raised, bar_w * 0.5F);

            // thumb:viewport / content 比例,按 offset 决定位置
            const float ratio = frame().height / content_size_.height;
            const float thumb_h = std::max(track_h * ratio, 24.0F);
            const float scroll_range = content_size_.height - frame().height;
            const float scroll_t = scroll_range > 0.0F
                                   ? scroll_offset_.y / scroll_range
                                   : 0.0F;
            const float thumb_y = track_y + (track_h - thumb_h) * scroll_t;
            const RectF thumb{track_x, thumb_y, bar_w, thumb_h};
            context.fill_rounded_rect(thumb, c.border_strong, bar_w * 0.5F);
        }

        // 水平 scroll bar:仅当 content 宽度 > viewport 宽度
        if (content_size_.width > frame().width + 0.5F) {
            constexpr float bar_h = 6.0F;
            constexpr float bar_padding = 4.0F;
            const float track_x = frame().x + bar_padding;
            const float track_y = frame().y + frame().height - bar_h - bar_padding;
            const float track_w = frame().width - bar_padding * 2.0F;
            const RectF track{track_x, track_y, track_w, bar_h};
            context.fill_rounded_rect(track, c.bg_raised, bar_h * 0.5F);

            const float ratio = frame().width / content_size_.width;
            const float thumb_w = std::max(track_w * ratio, 24.0F);
            const float scroll_range = content_size_.width - frame().width;
            const float scroll_t = scroll_range > 0.0F
                                   ? scroll_offset_.x / scroll_range
                                   : 0.0F;
            const float thumb_x = track_x + (track_w - thumb_w) * scroll_t;
            const RectF thumb{thumb_x, track_y, thumb_w, bar_h};
            context.fill_rounded_rect(thumb, c.border_strong, bar_h * 0.5F);
        }
    }

private:
    [[nodiscard]] PointF clamp_offset(PointF off) const noexcept {
        const float max_x = std::max(content_size_.width - frame().width, 0.0F);
        const float max_y = std::max(content_size_.height - frame().height, 0.0F);
        return PointF{
            std::clamp(off.x, 0.0F, max_x),
            std::clamp(off.y, 0.0F, max_y),
        };
    }

    Widget* content_ptr_{nullptr};
    PointF scroll_offset_{0.0F, 0.0F};
    SizeF content_size_{0.0F, 0.0F};
    bool show_scrollbars_{true};
    float wheel_step_{40.0F};  // 一次滚轮转动 40px(典型 wheel_delta = 1.0)
};

}  // namespace hui
