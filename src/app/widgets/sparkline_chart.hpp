#pragma once

#include <algorithm>
#include <cstdio>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "app/i18n.hpp"
#include "app/session.hpp"
#include "jtui/jtui.hpp"

namespace jtcli {

// 三条迷你折线 (CPU / 内存 / 网速) 共享一个时间轴。从 RemoteMonitor 的
// snapshot_history() 拉数据,绘制最近 N 帧的趋势。每条线独立 y-scale:
//   - CPU / Memory:y 轴归一化到 0..100 (百分比)
//   - Net:y 轴归一化到 max(rx, tx) 的本批次最大值,自适应 (kbps 量级到
//     MB/s 都自然 fit)
//
// 走 generation tick polling (同 MetricRow / InfoRow 模式),不触发整窗
// rebuild。session 为 nullptr 时画占位空线。
class SparklineChart : public jtui::Widget {
public:
    explicit SparklineChart(std::shared_ptr<Session> session)
        : session_{std::move(session)} {}

    [[nodiscard]] std::string_view type_name() const noexcept override {
        return "SparklineChart";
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
        const jtui::RectF f = frame();

        // 整面板背景 + 圆角 + 1px 边线。
        ctx.fill_rounded_rect(f, c.bg_surface_alt, 6.0F);
        ctx.stroke_rounded_rect(f, c.border, 6.0F, 1.0F);

        if (session_ == nullptr) return;
        const std::vector<RemoteSnapshot> hist =
            session_->monitor().snapshot_history();
        if (hist.empty()) {
            // 空状态:画 "—" 占位提示。
            ctx.draw_text(
                jtui::RectF{f.x, f.y + f.height * 0.5F - 8.0F, f.width, 16.0F},
                tr("chart.empty"), c.text_muted,
                jtui::TextAlignment::Center, 12.5F);
            return;
        }

        // 三个等高 row,各自独立绘制 (避免不同量级 series 互相挤压)。
        const float pad_x = 10.0F;
        const float pad_top = 6.0F;
        const float pad_bot = 6.0F;
        const float row_h = (f.height - pad_top - pad_bot) / 3.0F;

        // CPU row。
        paint_one_(ctx, c,
                   jtui::RectF{f.x + pad_x, f.y + pad_top,
                                f.width - 2.0F * pad_x, row_h - 2.0F},
                   hist, /*field=*/Field::Cpu,
                   tr("chart.cpu"),
                   jtui::theme::color_for(jtui::theme::Tone::Accent));

        // Memory row。
        paint_one_(ctx, c,
                   jtui::RectF{f.x + pad_x, f.y + pad_top + row_h,
                                f.width - 2.0F * pad_x, row_h - 2.0F},
                   hist, /*field=*/Field::Memory,
                   tr("chart.memory"),
                   jtui::theme::color_for(jtui::theme::Tone::Warning));

        // Net row (rx + tx 双线)。
        paint_one_(ctx, c,
                   jtui::RectF{f.x + pad_x, f.y + pad_top + 2.0F * row_h,
                                f.width - 2.0F * pad_x, row_h - 2.0F},
                   hist, /*field=*/Field::Net,
                   tr("chart.net"),
                   jtui::theme::color_for(jtui::theme::Tone::Info));
    }

private:
    enum class Field { Cpu, Memory, Net };

    void paint_one_(jtui::PaintContext& ctx,
                     const jtui::theme::SemanticColor& c,
                     jtui::RectF row,
                     const std::vector<RemoteSnapshot>& hist,
                     Field field,
                     const std::string& label,
                     jtui::Color line_color) const {
        // Label + 当前值。
        const RemoteSnapshot& last = hist.back();
        std::string head_text = label + "  " + format_current_(field, last);
        ctx.draw_text(
            jtui::RectF{row.x, row.y, row.width * 0.5F, 12.0F},
            head_text, c.text_secondary,
            jtui::TextAlignment::Leading, 11.5F);

        // 数据区:label 之下的剩余空间。
        const float chart_y = row.y + 14.0F;
        const float chart_h = row.height - 14.0F;
        if (chart_h <= 4.0F) return;

        // 计算 y_max。CPU / Memory:固定 100。Net:本批次双线 max,加 1
        // 防 0 div,floor 到 1KB/s 让低速也有可见波动。
        float y_max = 100.0F;
        if (field == Field::Net) {
            y_max = 1024.0F;  // 1KB/s 起跳,小于这个量级看不到趋势
            for (const auto& s : hist) {
                y_max = std::max(y_max, s.net_rx_bps);
                y_max = std::max(y_max, s.net_tx_bps);
            }
        }

        // 折线绘制。每帧一个采样点,x 等距铺满 chart 宽度;y 归一化到
        // chart_h。fill_polygon 不能画开放折线,我们用 line() 串接。
        const auto plot_series = [&](auto get_value, jtui::Color color) {
            if (hist.size() < 2) return;
            const float dx = row.width / static_cast<float>(hist.size() - 1);
            for (std::size_t i = 1; i < hist.size(); ++i) {
                const float v0 = std::clamp(get_value(hist[i - 1]), 0.0F, y_max);
                const float v1 = std::clamp(get_value(hist[i    ]), 0.0F, y_max);
                const float x0 = row.x + dx * static_cast<float>(i - 1);
                const float x1 = row.x + dx * static_cast<float>(i);
                const float y0 = chart_y + chart_h * (1.0F - v0 / y_max);
                const float y1 = chart_y + chart_h * (1.0F - v1 / y_max);
                ctx.line(jtui::PointF{x0, y0}, jtui::PointF{x1, y1},
                          color, 1.5F);
            }
        };

        if (field == Field::Cpu) {
            plot_series([](const RemoteSnapshot& s) { return s.cpu_percent; },
                         line_color);
        } else if (field == Field::Memory) {
            plot_series([](const RemoteSnapshot& s) { return s.memory_percent; },
                         line_color);
        } else {
            // Net 双线 — rx 实色 / tx 半透。
            plot_series([](const RemoteSnapshot& s) { return s.net_rx_bps; },
                         line_color);
            jtui::Color tx = line_color;
            tx.a *= 0.5F;
            plot_series([](const RemoteSnapshot& s) { return s.net_tx_bps; },
                         tx);
        }
    }

    static std::string format_current_(Field field, const RemoteSnapshot& s) {
        char buf[64];
        switch (field) {
        case Field::Cpu:
            std::snprintf(buf, sizeof(buf), "%.0f%%", s.cpu_percent);
            break;
        case Field::Memory:
            std::snprintf(buf, sizeof(buf), "%.0f%%", s.memory_percent);
            break;
        case Field::Net:
            std::snprintf(buf, sizeof(buf), "%s/s↓ %s/s↑",
                          format_bps_(s.net_rx_bps).c_str(),
                          format_bps_(s.net_tx_bps).c_str());
            break;
        }
        return buf;
    }

    static std::string format_bps_(float bps) {
        char buf[24];
        if (bps >= 1024.0F * 1024.0F) {
            std::snprintf(buf, sizeof(buf), "%.1fM",
                          bps / (1024.0F * 1024.0F));
        } else if (bps >= 1024.0F) {
            std::snprintf(buf, sizeof(buf), "%.0fK", bps / 1024.0F);
        } else {
            std::snprintf(buf, sizeof(buf), "%.0fB", bps);
        }
        return buf;
    }

    std::shared_ptr<Session> session_;
    mutable std::uint64_t last_gen_{0};
};

}  // namespace jtcli
