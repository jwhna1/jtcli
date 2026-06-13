#pragma once

#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <utility>

#include "app/session.hpp"
#include "jtui/jtui.hpp"

namespace jtcli {

// Sidebar single-line info readout: bound to the active Session's
// RemoteMonitor. tick() polls the monitor's generation; mark_dirty fires
// only when a fresh sample arrived. Same self-invalidation discipline as
// MetricRow — never goes through Window::set_content.
//
// The widget paints `<label>  <value>` as one row of caption-style text.
// `value` is derived from RemoteSnapshot per `Field`, with a "-" fallback
// when the snapshot is invalid OR the session pointer is null (empty
// new-tab landing).
class InfoRow : public jtui::Widget {
public:
    enum class Field {
        Ip,
        Uptime,
        LoadAvg,
        DiskMount,
        DiskSize,
        NetUp,
        NetDown,
    };

    InfoRow(std::shared_ptr<Session> session,
            std::string label, Field field,
            jtui::TextAlignment align = jtui::TextAlignment::Leading)
        : session_{std::move(session)},
          label_{std::move(label)},
          field_{field},
          align_{align} {}

    [[nodiscard]] std::string_view type_name() const noexcept override {
        return "InfoRow";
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
        const std::string text = label_ + "  " + format_value(s);
        ctx.draw_text(frame(), text, c.text_secondary,
                      align_, 13.0F, false);
    }

private:
    [[nodiscard]] std::string format_value(const RemoteSnapshot& s) const {
        // IP 字段独立路径:不依赖 RemoteMonitor。优先显示用户连接进去的
        // conn.host — 远端多网卡时 hostname -I 第一个 token 不稳定(双
        // 网段 .6.x + .194.x 的机器会显示"另一个网卡"的 IP,误导)。
        // conn.host 才是"我连的这台机器是哪个地址"的语义答案。
        if (field_ == Field::Ip) {
            if (session_ != nullptr && !session_->connected_host().empty()) {
                return session_->connected_host();
            }
            if (!s.valid) return "-";
            return s.ip.empty() ? "-" : s.ip;
        }
        if (!s.valid) return "-";
        switch (field_) {
        case Field::Ip:
            return "-";  // 不可达,上面已处理
        case Field::Uptime:
            return (s.uptime_secs == 0) ? std::string{"-"}
                                         : format_uptime(s.uptime_secs);
        case Field::LoadAvg: {
            char buf[16];
            std::snprintf(buf, sizeof(buf), "%.2f", s.load_1min);
            return buf;
        }
        case Field::DiskMount:
            return "/";
        case Field::DiskSize:
            if (s.disk_total_kib == 0) return "-";
            return format_kib(s.disk_total_kib - s.disk_used_kib)
                   + "/" + format_kib(s.disk_total_kib);
        case Field::NetUp:
            return format_rate(s.net_tx_bps);
        case Field::NetDown:
            return format_rate(s.net_rx_bps);
        }
        return "-";
    }

    static std::string format_uptime(std::uint64_t secs) {
        const std::uint64_t days  = secs / 86400ULL;
        const std::uint64_t hours = (secs % 86400ULL) / 3600ULL;
        const std::uint64_t mins  = (secs % 3600ULL) / 60ULL;
        const std::uint64_t s     = secs % 60ULL;
        char buf[32];
        if (days > 0) {
            std::snprintf(buf, sizeof(buf), "%llud %02llu:%02llu",
                          static_cast<unsigned long long>(days),
                          static_cast<unsigned long long>(hours),
                          static_cast<unsigned long long>(mins));
        } else {
            std::snprintf(buf, sizeof(buf), "%02llu:%02llu:%02llu",
                          static_cast<unsigned long long>(hours),
                          static_cast<unsigned long long>(mins),
                          static_cast<unsigned long long>(s));
        }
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

    static std::string format_rate(float bps) {
        char buf[32];
        if (bps >= 1024.0F * 1024.0F) {
            std::snprintf(buf, sizeof(buf), "%.1f MB/s",
                          static_cast<double>(bps) / (1024.0 * 1024.0));
        } else if (bps >= 1024.0F) {
            std::snprintf(buf, sizeof(buf), "%.0f KB/s",
                          static_cast<double>(bps) / 1024.0);
        } else {
            std::snprintf(buf, sizeof(buf), "%.0f B/s",
                          static_cast<double>(bps));
        }
        return buf;
    }

    std::shared_ptr<Session> session_;
    std::string label_;
    Field field_;
    jtui::TextAlignment align_;
    mutable std::uint64_t last_gen_{0};
};

}  // namespace jtcli
