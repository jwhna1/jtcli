#pragma once

#include <cstdio>
#include <memory>
#include <mutex>
#include <string>

#include "app/i18n.hpp"
#include "app/transfer_state.hpp"
#include "jtui/jtui.hpp"

namespace jtcli {

// Bottom-right floating progress chip for the current SFTP transfer.
// Polls TransferState atomic counters in tick(), repaints when
// transferred / status / total changes. After the transfer flips to
// Done / Failed the chip auto-clears 2.5 s later (or immediately on
// click) — the user just sees the file appear in the listing.
class TransferOverlay : public jtui::Widget {
public:
    TransferOverlay(float window_w, float window_h)
        : window_w_{window_w}, window_h_{window_h} {}

    [[nodiscard]] std::string_view type_name() const noexcept override {
        return "TransferOverlay";
    }

    bool tick(float delta) override {
        auto h = TransferState::current();
        if (!h) return true;

        const auto status = h->status.load(std::memory_order_acquire);
        const auto done = h->transferred.load(std::memory_order_relaxed);
        const auto total = h->total_bytes.load(std::memory_order_relaxed);
        // BatchUpload 切到下一个 item 时 idx 会变 — paint 要重画 header
        // "leaf (3/12)";单文件 Kind 这俩值始终 0,不影响。
        const auto cur_idx = h->batch_current_idx.load(std::memory_order_relaxed);
        const auto batch_tot = h->batch_total.load(std::memory_order_relaxed);

        if (status != last_status_ || done != last_done_
            || total != last_total_ || cur_idx != last_cur_idx_
            || batch_tot != last_batch_total_) {
            last_status_ = status;
            last_done_ = done;
            last_total_ = total;
            last_cur_idx_ = cur_idx;
            last_batch_total_ = batch_tot;
            mark_dirty(jtui::DirtyFlags::Paint);
        }

        // Auto-dismiss completed/failed transfers after a short delay so
        // the chip doesn't linger forever. User can click to dismiss
        // immediately.
        if (status != TransferHandle::Status::Running) {
            time_in_terminal_ += delta;
            if (time_in_terminal_ > kAutoDismissSeconds) {
                TransferState::clear();
            }
        }
        return true;
    }

    void on_click(jtui::PointF p) override {
        if (chip_rect_().contains(p)) {
            TransferState::clear();
        }
    }

    void paint(jtui::PaintContext& ctx) const override {
        auto h = TransferState::current();
        if (!h) return;

        const auto& c = jtui::theme::colors();
        const jtui::RectF r = chip_rect_();

        // Card body.
        ctx.fill_rounded_rect(r, c.bg_raised, 8.0F);
        ctx.stroke_rounded_rect(r, c.border, 8.0F, 1.0F);

        // Header line: arrow icon + filename. BatchUpload 走"↑ leaf (idx/total)"
        // 格式,leaf 走 batch_name_mu 锁读(worker 切下一个 item 时改写);其
        // 它 Kind 保持原 display_name 显示。
        const char* icon;
        switch (h->kind) {
            case TransferHandle::Kind::Upload:
            case TransferHandle::Kind::BatchUpload:
                icon = "\xe2\x86\x91";  // ↑
                break;
            case TransferHandle::Kind::PackDownload:
                icon = "\xe2\x96\xa3";  // ▣ (打包归档示意)
                break;
            case TransferHandle::Kind::Download:
            default:
                icon = "\xe2\x86\x93";  // ↓
                break;
        }
        ctx.draw_text(
            jtui::RectF{r.x + 10.0F, r.y + 8.0F, 16.0F, 18.0F},
            icon,
            jtui::theme::color_for(jtui::theme::Tone::Accent),
            jtui::TextAlignment::Leading, 15.0F);

        std::string header_label;
        if (h->kind == TransferHandle::Kind::BatchUpload) {
            std::string cur_name;
            {
                std::lock_guard<std::mutex> lk(h->batch_name_mu);
                cur_name = h->batch_current_name;
            }
            const auto idx = h->batch_current_idx.load(std::memory_order_relaxed);
            const auto tot = h->batch_total.load(std::memory_order_relaxed);
            char buf[24];
            std::snprintf(buf, sizeof(buf), " (%zu/%zu)",
                          static_cast<std::size_t>(idx),
                          static_cast<std::size_t>(tot));
            header_label = cur_name + buf;
        } else {
            header_label = h->display_name;
        }
        ctx.draw_text(
            jtui::RectF{r.x + 30.0F, r.y + 8.0F, r.width - 40.0F, 18.0F},
            header_label,
            c.text_primary,
            jtui::TextAlignment::Leading, 13.5F, /*bold=*/true);

        // Status / progress line.
        const auto status = h->status.load(std::memory_order_relaxed);
        const auto done = h->transferred.load(std::memory_order_relaxed);
        const auto total = h->total_bytes.load(std::memory_order_relaxed);

        std::string status_line;
        if (status == TransferHandle::Status::Done) {
            // BatchUpload 完成态额外报 skipped 数(若有)— 让用户知道是否
            // 因冲突跳过了文件。
            if (h->kind == TransferHandle::Kind::BatchUpload) {
                const auto skipped =
                    h->batch_skipped.load(std::memory_order_relaxed);
                const auto tot = h->batch_total.load(std::memory_order_relaxed);
                char buf[64];
                std::snprintf(buf, sizeof(buf), " · %zu/%zu",
                              static_cast<std::size_t>(tot - skipped),
                              static_cast<std::size_t>(tot));
                status_line = tr("transfer.done") + buf;
                if (skipped > 0) {
                    status_line += tr("transfer.batch.skipped_prefix")
                                 + std::to_string(skipped)
                                 + tr("transfer.batch.skipped_suffix");
                }
            } else {
                status_line = tr("transfer.done") + " · " + format_bytes_(done);
            }
        } else if (status == TransferHandle::Status::Failed) {
            status_line = tr("transfer.failed");
        } else if (total > 0) {
            char buf[96];
            std::snprintf(buf, sizeof(buf), "%s / %s  (%d%%)",
                          format_bytes_(done).c_str(),
                          format_bytes_(total).c_str(),
                          static_cast<int>(done * 100ULL / total));
            status_line = buf;
        } else {
            status_line = format_bytes_(done);
        }

        const jtui::Color status_color =
            (status == TransferHandle::Status::Failed)
                ? jtui::theme::color_for(jtui::theme::Tone::Danger)
                : c.text_secondary;
        ctx.draw_text(
            jtui::RectF{r.x + 10.0F, r.y + 28.0F, r.width - 20.0F, 16.0F},
            status_line, status_color,
            jtui::TextAlignment::Leading, 12.5F);

        // Progress bar — only when total is known and we're still running.
        if (status == TransferHandle::Status::Running && total > 0) {
            const float track_y = r.y + r.height - 10.0F;
            const jtui::RectF track{r.x + 10.0F, track_y, r.width - 20.0F, 4.0F};
            ctx.fill_rounded_rect(track, c.track, 2.0F);
            const float frac = static_cast<float>(static_cast<double>(done)
                / static_cast<double>(total));
            const jtui::RectF fill{track.x, track.y,
                                    track.width * frac, track.height};
            ctx.fill_rounded_rect(
                fill, jtui::theme::color_for(jtui::theme::Tone::Accent), 2.0F);
        }
    }

private:
    [[nodiscard]] jtui::RectF chip_rect_() const noexcept {
        constexpr float kW = 320.0F;
        constexpr float kH = 64.0F;
        constexpr float kMargin = 16.0F;
        return jtui::RectF{window_w_ - kW - kMargin,
                            window_h_ - kH - kMargin,
                            kW, kH};
    }

    static std::string format_bytes_(std::uint64_t b) {
        char buf[32];
        if (b >= 1024ULL * 1024ULL * 1024ULL) {
            std::snprintf(buf, sizeof(buf), "%.1f GB",
                          static_cast<double>(b) / (1024.0 * 1024.0 * 1024.0));
        } else if (b >= 1024ULL * 1024ULL) {
            std::snprintf(buf, sizeof(buf), "%.1f MB",
                          static_cast<double>(b) / (1024.0 * 1024.0));
        } else if (b >= 1024ULL) {
            std::snprintf(buf, sizeof(buf), "%.0f KB",
                          static_cast<double>(b) / 1024.0);
        } else {
            std::snprintf(buf, sizeof(buf), "%llu B",
                          static_cast<unsigned long long>(b));
        }
        return buf;
    }

    static constexpr float kAutoDismissSeconds = 2.5F;

    float window_w_;
    float window_h_;

    // Cached for tick() change-detection so we don't mark_dirty every
    // frame when nothing meaningfully changed.
    mutable TransferHandle::Status last_status_ {TransferHandle::Status::Running};
    mutable std::uint64_t last_done_ {0};
    mutable std::uint64_t last_total_ {0};
    mutable std::size_t last_cur_idx_ {0};
    mutable std::size_t last_batch_total_ {0};
    float time_in_terminal_ {0.0F};
};

}  // namespace jtcli
