#pragma once

#include <cmath>
#include <cstdio>
#include <memory>
#include <string>
#include <utility>

#include "app/session.hpp"
#include "app/widgets/metric_row.hpp"  // MetricField enum
#include "jtui/jtui.hpp"

namespace jtcli {

// Circular gauge dial widget for sidebar metrics. Draws a 270-degree arc
// (speedometer style) with:
//   - Background track arc (muted)
//   - Filled value arc (tone colour)
//   - Percentage text centred inside the arc
//   - Label text below
//   - Sub-label (e.g. "2.1G/7.8G") below the percentage
//
// Uses polyline segments (jtUI has no native arc API). Generation-polled in
// tick(), same pattern as MetricRow / InfoRow — no window rebuild needed.
class GaugeDial : public jtui::Widget {
public:
    GaugeDial(std::shared_ptr<Session> session,
              std::string label, MetricField field, jtui::theme::Tone tone)
        : session_{std::move(session)},
          label_{std::move(label)},
          field_{field},
          tone_{tone} {}

    [[nodiscard]] std::string_view type_name() const noexcept override {
        return "GaugeDial";
    }

    bool tick(float /*delta*/) override {
        if (session_ == nullptr) return true;
        const auto g = session_->monitor().generation();
        if (g != last_gen_) {
            last_gen_ = g;
            mark_dirty(jtui::DirtyFlags::Paint);
        }
        return true;
    }

    void paint(jtui::PaintContext& ctx) const override {
        const auto& c = jtui::theme::colors();
        const RemoteSnapshot s = (session_ != nullptr)
                                    ? session_->monitor().snapshot()
                                    : RemoteSnapshot{};
        const jtui::RectF f = frame();

        const float pct = s.valid ? current_percent(s) : 0.0F;

        // Arc parameters: 270-degree sweep from 225 to -45 (math angles).
        // In screen coords: center of arc at (cx, cy), radius r.
        const float cx = f.x + f.width * 0.5F;
        const float r  = std::min(f.width, f.height - 40.0F) * 0.48F;
        const float cy = f.y + 10.0F + r;

        const float arc_width = 7.0F;
        constexpr int kSegments = 30;
        constexpr float kSweepDeg = 270.0F;
        constexpr float kStartDeg = 225.0F;
        constexpr float kDegToRad = 3.14159265F / 180.0F;

        // Draw background track arc.
        const auto arc_point = [&](float deg) -> jtui::PointF {
            const float rad = deg * kDegToRad;
            return {cx + r * std::cos(rad), cy - r * std::sin(rad)};
        };

        const jtui::Color track_color = c.border;
        for (int i = 0; i < kSegments; ++i) {
            const float t0 = static_cast<float>(i) / kSegments;
            const float t1 = static_cast<float>(i + 1) / kSegments;
            const float a0 = kStartDeg - t0 * kSweepDeg;
            const float a1 = kStartDeg - t1 * kSweepDeg;
            ctx.line(arc_point(a0), arc_point(a1), track_color, arc_width);
        }

        // Draw filled value arc.
        if (s.valid && pct > 0.0F) {
            const jtui::Color fill = jtui::theme::color_for(tone_);
            const float fill_frac = std::min(pct / 100.0F, 1.0F);
            const int fill_segs = std::max(1, static_cast<int>(
                fill_frac * kSegments));
            for (int i = 0; i < fill_segs; ++i) {
                const float t0 = static_cast<float>(i) / kSegments;
                const float t1 = std::min(
                    static_cast<float>(i + 1) / kSegments, fill_frac);
                const float a0 = kStartDeg - t0 * kSweepDeg;
                const float a1 = kStartDeg - t1 * kSweepDeg;
                ctx.line(arc_point(a0), arc_point(a1), fill, arc_width);
            }
        }

        // Percentage text centred in the arc.
        {
            char buf[16];
            if (s.valid) {
                std::snprintf(buf, sizeof(buf), "%.0f%%", pct);
            } else {
                std::snprintf(buf, sizeof(buf), "-");
            }
            ctx.draw_text(
                jtui::RectF{cx - 40.0F, cy - 14.0F, 80.0F, 22.0F},
                buf, c.text_primary,
                jtui::TextAlignment::Center, 18.0F, true);
        }

        // Sub-label: actual used/total for memory, or just the label for CPU.
        {
            const std::string sub = format_sub_(s);
            if (!sub.empty()) {
                ctx.draw_text(
                    jtui::RectF{cx - 50.0F, cy + 8.0F, 100.0F, 14.0F},
                    sub, c.text_muted,
                    jtui::TextAlignment::Center, 11.0F);
            }
        }

        // Label below the arc.
        ctx.draw_text(
            jtui::RectF{f.x, f.y + f.height - 18.0F, f.width, 16.0F},
            label_, c.text_secondary,
            jtui::TextAlignment::Center, 13.0F);
    }

private:
    [[nodiscard]] float current_percent(const RemoteSnapshot& s) const noexcept {
        switch (field_) {
        case MetricField::Cpu:    return s.cpu_percent;
        case MetricField::Memory: return s.memory_percent;
        default:                  return 0.0F;
        }
    }

    [[nodiscard]] std::string format_sub_(const RemoteSnapshot& s) const {
        if (!s.valid) return {};
        if (field_ == MetricField::Cpu) return {};
        const std::uint64_t used = s.mem_used_kib;
        const std::uint64_t total = s.mem_total_kib;
        if (total == 0) return {};
        char buf[64];
        std::snprintf(buf, sizeof(buf), "%s / %s",
                      format_kib(used).c_str(), format_kib(total).c_str());
        return buf;
    }

    static std::string format_kib(std::uint64_t kib) {
        char buf[32];
        if (kib >= 1024ULL * 1024ULL) {
            std::snprintf(buf, sizeof(buf), "%.1fG",
                          static_cast<double>(kib) / (1024.0 * 1024.0));
        } else if (kib >= 1024ULL) {
            std::snprintf(buf, sizeof(buf), "%.0fM",
                          static_cast<double>(kib) / 1024.0);
        } else {
            std::snprintf(buf, sizeof(buf), "%lluK",
                          static_cast<unsigned long long>(kib));
        }
        return buf;
    }

    std::shared_ptr<Session> session_;
    std::string label_;
    MetricField field_;
    jtui::theme::Tone tone_;
    mutable std::uint64_t last_gen_{0};
};

}  // namespace jtcli
