#pragma once

#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <utility>

#include "app/session.hpp"
#include "jtui/jtui.hpp"

namespace jtcli {

enum class MetricField {
    Cpu,
    Memory,
    Swap,
};

// Sidebar metric row: label on top, themed progress bar below. Bound to
// the active session's RemoteMonitor at construction time. When the
// pointer is null (active tab is an empty new-tab landing) the row paints
// the label with "-" and an empty bar — same well-known dim state the
// pre-connection sidebar shows.
class MetricRow : public jtui::Widget {
public:
    MetricRow(std::shared_ptr<Session> session,
              std::string label, MetricField field, jtui::theme::Tone tone)
        : session_{std::move(session)},
          label_{std::move(label)},
          field_{field},
          tone_{tone} {}

    [[nodiscard]] std::string_view type_name() const noexcept override {
        return "MetricRow";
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

        std::string label = format_label(s);
        ctx.draw_text(
            jtui::RectF{f.x, f.y, f.width, 18.0F},
            label, c.text_secondary,
            jtui::TextAlignment::Leading, 13.0F, true);

        constexpr float kThickness = 8.0F;
        const float bar_y = f.y + 18.0F +
                             (f.height - 18.0F - kThickness) * 0.5F;
        const jtui::RectF track{f.x, bar_y, f.width, kThickness};
        ctx.fill_rounded_rect(track, c.track, kThickness * 0.5F);

        if (s.valid) {
            const float pct = current_percent(s);
            const float filled_w = f.width * (pct / 100.0F);
            if (filled_w > 0.5F) {
                const jtui::RectF filled{
                    track.x, track.y, filled_w, track.height};
                ctx.fill_rounded_rect(
                    filled, jtui::theme::color_for(tone_),
                    kThickness * 0.5F);
            }
        }
    }

private:
    [[nodiscard]] float current_percent(const RemoteSnapshot& s) const noexcept {
        switch (field_) {
        case MetricField::Cpu:    return s.cpu_percent;
        case MetricField::Memory: return s.memory_percent;
        case MetricField::Swap:   return s.swap_percent;
        }
        return 0.0F;
    }

    [[nodiscard]] std::string format_label(const RemoteSnapshot& s) const {
        if (!s.valid) {
            return label_ + "  -";
        }
        char buf[96];
        if (field_ == MetricField::Cpu) {
            // CPU has no absolute unit, so percentage is the natural readout.
            std::snprintf(buf, sizeof(buf), "%s  %.0f%%",
                          label_.c_str(), s.cpu_percent);
            return buf;
        }
        // Memory / Swap: show real bytes used/total — the bar already
        // visualises the percentage, so the text doesn't need to repeat it.
        const std::uint64_t used = (field_ == MetricField::Memory)
                                       ? s.mem_used_kib : s.swap_used_kib;
        const std::uint64_t total = (field_ == MetricField::Memory)
                                        ? s.mem_total_kib : s.swap_total_kib;
        if (total == 0) {
            std::snprintf(buf, sizeof(buf), "%s  -", label_.c_str());
            return buf;
        }
        std::snprintf(buf, sizeof(buf), "%s  %s/%s",
                      label_.c_str(),
                      format_kib(used).c_str(),
                      format_kib(total).c_str());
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
