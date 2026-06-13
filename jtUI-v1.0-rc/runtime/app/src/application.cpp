#include "hui/app/application.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "hui/event/dispatcher.hpp"
#include "hui/render/paint_context.hpp"

#if defined(_WIN32)
#include <d2d1.h>
#include <dwmapi.h>
#include <imm.h>
#include <dwrite.h>
#include <mmsystem.h>
#include <objidl.h>
#include <ole2.h>
#include <shellapi.h>
#include <timeapi.h>
#include <windows.h>
#include <windowsx.h>
#endif

namespace hui {

struct WindowRuntimeAccess {
    static void*& native_handle(Window& window) {
        return window.native_handle_;
    }

    static std::unique_ptr<Widget>& content(Window& window) {
        return window.content_;
    }

    static void*& back_buffer_dc(Window& window) {
        return window.back_buffer_dc_;
    }

    static void*& back_buffer_bitmap(Window& window) {
        return window.back_buffer_bitmap_;
    }

    static void*& back_buffer_old_bitmap(Window& window) {
        return window.back_buffer_old_bitmap_;
    }

    static int& back_buffer_width(Window& window) {
        return window.back_buffer_width_;
    }

    static int& back_buffer_height(Window& window) {
        return window.back_buffer_height_;
    }

    static Widget*& hovered_widget(Window& window) {
        return window.hovered_widget_;
    }

    static Widget*& pressed_widget(Window& window) {
        return window.pressed_widget_;
    }

    static Widget*& focused_widget(Window& window) {
        return window.focused_widget_;
    }

    static float& dpi_scale(Window& window) {
        return window.dpi_scale_;
    }

    static bool& animation_timer_active(Window& window) {
        return window.animation_timer_active_;
    }

    static bool& deferred_repaint_pending(Window& window) {
        return window.deferred_repaint_pending_;
    }

    static PaintContext& paint_context(Window& window) {
        return window.paint_context_;
    }

    static std::int64_t& last_tick_qpc(Window& window) {
        return window.last_tick_qpc_;
    }

    static float& arranged_width(Window& window) {
        return window.arranged_width_;
    }

    static float& arranged_height(Window& window) {
        return window.arranged_height_;
    }
};

#if defined(_WIN32)
namespace {

constexpr wchar_t kWindowClassName[] = L"jtUI.Window";
constexpr UINT kAnimationTimerId = 1U;
constexpr UINT kAnimationTimerIntervalMs = 16U;
constexpr UINT kDeferredRepaintMessage = WM_APP + 1U;
constexpr UINT kPendingCallbackMessage = WM_APP + 2U;

std::wstring utf8_to_wide(const std::string& text) {
    if (text.empty()) {
        return {};
    }

    const int required = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(),
                                             static_cast<int>(text.size()), nullptr, 0);

    if (required <= 0) {
        return std::wstring(text.begin(), text.end());
    }

    std::wstring wide(static_cast<std::size_t>(required), L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()),
                        wide.data(), required);
    return wide;
}

const IID kIDWriteFactoryId{
    0xb859ee5a,
    0xd838,
    0x4b5b,
    {0xa2, 0xe8, 0x1a, 0xdc, 0x7d, 0x93, 0xdb, 0x48},
};

class DirectTextSession {
    struct TextFormatEntry {
        int font_size_key;
        bool bold;
        TextAlignment alignment;
        std::wstring font_family;  // empty == "Segoe UI" default
        IDWriteTextFormat* format;
    };

    struct BrushEntry {
        std::uint32_t color_key;
        ID2D1SolidColorBrush* brush;
    };

  public:
    DirectTextSession() {
        d2d_status_ = D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, &d2d_factory_);
        dwrite_status_ = DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, kIDWriteFactoryId,
                                             reinterpret_cast<IUnknown**>(&dwrite_factory_));
    }

    ~DirectTextSession() {
        for (const BrushEntry& entry : brushes_) {
            if (entry.brush != nullptr) {
                entry.brush->Release();
            }
        }

        for (const TextFormatEntry& entry : text_formats_) {
            if (entry.format != nullptr) {
                entry.format->Release();
            }
        }

        if (dc_render_target_ != nullptr) {
            dc_render_target_->Release();
        }

        if (dwrite_factory_ != nullptr) {
            dwrite_factory_->Release();
        }

        if (d2d_factory_ != nullptr) {
            d2d_factory_->Release();
        }
    }

    [[nodiscard]] bool ok() const noexcept {
        return SUCCEEDED(d2d_status_) && SUCCEEDED(dwrite_status_) && d2d_factory_ != nullptr &&
               dwrite_factory_ != nullptr;
    }

    [[nodiscard]] ID2D1Factory* d2d_factory() const noexcept {
        return d2d_factory_;
    }

    [[nodiscard]] IDWriteFactory* dwrite_factory() const noexcept {
        return dwrite_factory_;
    }

    [[nodiscard]] IDWriteTextFormat* text_format(float font_size, bool bold,
                                                 TextAlignment alignment,
                                                 const std::string& font_family_utf8) {
        const int font_size_key = static_cast<int>(font_size * 100.0F + 0.5F);
        // Convert UTF-8 family name to wide once. Empty => default Segoe UI.
        std::wstring family_w;
        if (!font_family_utf8.empty()) {
            const int needed = MultiByteToWideChar(
                CP_UTF8, 0, font_family_utf8.c_str(), -1, nullptr, 0);
            if (needed > 1) {
                family_w.resize(static_cast<std::size_t>(needed - 1));
                MultiByteToWideChar(CP_UTF8, 0, font_family_utf8.c_str(), -1,
                                    family_w.data(), needed);
            }
        }

        for (const TextFormatEntry& entry : text_formats_) {
            if (entry.font_size_key == font_size_key && entry.bold == bold &&
                entry.alignment == alignment && entry.font_family == family_w) {
                return entry.format;
            }
        }

        IDWriteTextFormat* format = nullptr;
        const wchar_t* family = family_w.empty() ? L"Segoe UI" : family_w.c_str();
        const HRESULT status = dwrite_factory_->CreateTextFormat(
            family, nullptr, bold ? DWRITE_FONT_WEIGHT_SEMI_BOLD : DWRITE_FONT_WEIGHT_REGULAR,
            DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
            static_cast<float>(font_size_key) / 100.0F, L"zh-cn", &format);
        if (FAILED(status) || format == nullptr) {
            return nullptr;
        }

        DWRITE_TEXT_ALIGNMENT dwrite_align = DWRITE_TEXT_ALIGNMENT_LEADING;
        if (alignment == TextAlignment::Center) dwrite_align = DWRITE_TEXT_ALIGNMENT_CENTER;
        else if (alignment == TextAlignment::Trailing) dwrite_align = DWRITE_TEXT_ALIGNMENT_TRAILING;
        format->SetTextAlignment(dwrite_align);
        format->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        format->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);

        IDWriteInlineObject* trimming_sign = nullptr;
        DWRITE_TRIMMING trimming{
            DWRITE_TRIMMING_GRANULARITY_CHARACTER,
            0,
            0,
        };
        if (SUCCEEDED(dwrite_factory_->CreateEllipsisTrimmingSign(format, &trimming_sign))) {
            format->SetTrimming(&trimming, trimming_sign);
            trimming_sign->Release();
        }

        text_formats_.push_back(TextFormatEntry{font_size_key, bold, alignment,
                                                  std::move(family_w), format});
        return format;
    }

    [[nodiscard]] ID2D1DCRenderTarget* dc_render_target(HDC hdc, const RECT& target_rect) {
        if (target_rect.right <= target_rect.left || target_rect.bottom <= target_rect.top) {
            return nullptr;
        }

        if (dc_render_target_ == nullptr) {
            D2D1_RENDER_TARGET_PROPERTIES target_properties = D2D1::RenderTargetProperties(
                D2D1_RENDER_TARGET_TYPE_DEFAULT,
                D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE), 96.0F, 96.0F,
                D2D1_RENDER_TARGET_USAGE_NONE, D2D1_FEATURE_LEVEL_DEFAULT);

            const HRESULT status =
                d2d_factory_->CreateDCRenderTarget(&target_properties, &dc_render_target_);
            if (FAILED(status) || dc_render_target_ == nullptr) {
                return nullptr;
            }
        }

        if (FAILED(dc_render_target_->BindDC(hdc, &target_rect))) {
            return nullptr;
        }

        return dc_render_target_;
    }

    [[nodiscard]] ID2D1SolidColorBrush* solid_brush(ID2D1DCRenderTarget* render_target,
                                                    Color color) {
        if (render_target == nullptr) {
            return nullptr;
        }

        const std::uint32_t key = color_key(color);
        for (const BrushEntry& entry : brushes_) {
            if (entry.color_key == key) {
                return entry.brush;
            }
        }

        ID2D1SolidColorBrush* brush = nullptr;
        const HRESULT status = render_target->CreateSolidColorBrush(
            D2D1::ColorF(color.r, color.g, color.b, color.a), &brush);
        if (FAILED(status) || brush == nullptr) {
            return nullptr;
        }

        brushes_.push_back(BrushEntry{key, brush});
        return brush;
    }

  private:
    [[nodiscard]] static std::uint8_t color_channel(float value) noexcept {
        if (value <= 0.0F) {
            return 0U;
        }

        if (value >= 1.0F) {
            return 255U;
        }

        return static_cast<std::uint8_t>(value * 255.0F + 0.5F);
    }

    [[nodiscard]] static std::uint32_t color_key(Color color) noexcept {
        return (static_cast<std::uint32_t>(color_channel(color.r)) << 24U) |
               (static_cast<std::uint32_t>(color_channel(color.g)) << 16U) |
               (static_cast<std::uint32_t>(color_channel(color.b)) << 8U) |
               static_cast<std::uint32_t>(color_channel(color.a));
    }

    HRESULT d2d_status_{E_FAIL};
    HRESULT dwrite_status_{E_FAIL};
    ID2D1Factory* d2d_factory_{nullptr};
    IDWriteFactory* dwrite_factory_{nullptr};
    ID2D1DCRenderTarget* dc_render_target_{nullptr};
    std::vector<TextFormatEntry> text_formats_{};
    std::vector<BrushEntry> brushes_{};
};

DirectTextSession& direct_text_session() {
    static DirectTextSession session;
    return session;
}

int round_to_int(float value) {
    return static_cast<int>(value >= 0.0F ? value + 0.5F : value - 0.5F);
}

float dpi_to_scale(UINT dpi) {
    return static_cast<float>(dpi == 0U ? 96U : dpi) / 96.0F;
}

float normalize_scale(float scale) {
    return scale <= 0.0F ? 1.0F : scale;
}

LONG scale_to_long(float value, float scale) {
    return static_cast<LONG>(round_to_int(value * normalize_scale(scale)));
}

bool enable_process_dpi_awareness() {
    static const bool enabled = [] {
        if (SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2) != FALSE) {
            return true;
        }

        return GetLastError() == ERROR_ACCESS_DENIED;
    }();
    return enabled;
}

float system_dpi_scale() {
    return dpi_to_scale(GetDpiForSystem());
}

float window_dpi_scale(HWND hwnd) {
    return dpi_to_scale(GetDpiForWindow(hwnd));
}

PointF device_to_logical(PointF point, float scale) {
    const float normalized = normalize_scale(scale);
    return PointF{point.x / normalized, point.y / normalized};
}

RectF scaled_rect(RectF rect, float scale) {
    const float normalized = normalize_scale(scale);
    return RectF{
        rect.x * normalized,
        rect.y * normalized,
        rect.width * normalized,
        rect.height * normalized,
    };
}

PointF scaled_point(PointF point, float scale) {
    const float normalized = normalize_scale(scale);
    return PointF{point.x * normalized, point.y * normalized};
}

DrawCommand scaled_command(const DrawCommand& command, float scale) {
    const float normalized = normalize_scale(scale);
    DrawCommand scaled = command;
    scaled.bounds = scaled_rect(command.bounds, normalized);
    scaled.stroke_thickness = command.stroke_thickness * normalized;
    scaled.corner_radius = command.corner_radius * normalized;
    scaled.font_size = command.font_size * normalized;
    scaled.end_point = scaled_point(command.end_point, normalized);
    // FillPolygon 顶点需要同步缩放,否则高 DPI 下多边形绘制位置错误。
    for (auto& pt : scaled.polygon.points) {
        pt = scaled_point(pt, normalized);
    }
    // Bezier 控制点同理。
    scaled.bezier_c1 = scaled_point(command.bezier_c1, normalized);
    scaled.bezier_c2 = scaled_point(command.bezier_c2, normalized);
    return scaled;
}

RectF offset_rect(RectF rect, PointF offset) {
    return RectF{rect.x - offset.x, rect.y - offset.y, rect.width, rect.height};
}

PointF offset_point(PointF point, PointF offset) {
    return PointF{point.x - offset.x, point.y - offset.y};
}

RectF inflated_rect(RectF rect, float amount) {
    return RectF{
        rect.x - amount,
        rect.y - amount,
        rect.width + amount * 2.0F,
        rect.height + amount * 2.0F,
    };
}

bool rects_intersect(RectF lhs, RectF rhs) {
    return !lhs.empty() && !rhs.empty() && lhs.x < rhs.x + rhs.width && lhs.x + lhs.width > rhs.x &&
           lhs.y < rhs.y + rhs.height && lhs.y + lhs.height > rhs.y;
}

// 判断 clip 是否会压到圆角矩形的 4 个圆角方块。
// 如果不压，`fill_rounded_rect(r, radius, color)` 对 clip 的视觉输出等价于
// 一个普通 `fill_rect(r, color)`，GDI 快路径就够，不用让 GDI+ 去 tessellate
// 一条 616x648 的完整 path（那是 3-8ms/次的 CPU 大坑）。
bool rounded_corners_overlap_clip(const RectF& rect, float radius, const RectF& clip) {
    if (radius <= 0.0F) {
        return false;
    }
    const float r = std::min(radius, std::min(rect.width, rect.height) * 0.5F);
    const RectF corners[4] = {
        RectF{rect.x, rect.y, r, r},
        RectF{rect.x + rect.width - r, rect.y, r, r},
        RectF{rect.x, rect.y + rect.height - r, r, r},
        RectF{rect.x + rect.width - r, rect.y + rect.height - r, r, r},
    };
    for (const RectF& corner : corners) {
        if (rects_intersect(corner, clip)) {
            return true;
        }
    }
    return false;
}

// 判断描边（无论矩形还是圆角矩形）对 clip 是否有像素贡献。
// 描边活跃带 = outer 膨胀 (thickness/2 + 1) - inner 收缩 (thickness/2 + 1)。
// clip 完全落在 inner 内部 → 描边跟 clip 不相关，整条命令可以 skip。
bool stroke_reaches_clip(const RectF& rect, float thickness, const RectF& clip) {
    const float thick = thickness <= 0.0F ? 1.0F : thickness;
    const float t = thick * 0.5F + 1.0F;
    const RectF outer{rect.x - t, rect.y - t, rect.width + 2.0F * t, rect.height + 2.0F * t};
    if (!rects_intersect(outer, clip)) {
        return false;
    }
    const float iw = std::max(0.0F, rect.width - 2.0F * t);
    const float ih = std::max(0.0F, rect.height - 2.0F * t);
    if (iw <= 0.0F || ih <= 0.0F) {
        return true;
    }
    const RectF inner{rect.x + t, rect.y + t, iw, ih};
    const bool clip_inside_inner = clip.x >= inner.x && clip.y >= inner.y &&
                                    clip.x + clip.width <= inner.x + inner.width &&
                                    clip.y + clip.height <= inner.y + inner.height;
    return !clip_inside_inner;
}

RectF intersect_rect(RectF lhs, RectF rhs) {
    const float left = std::max(lhs.x, rhs.x);
    const float top = std::max(lhs.y, rhs.y);
    const float right = std::min(lhs.x + lhs.width, rhs.x + rhs.width);
    const float bottom = std::min(lhs.y + lhs.height, rhs.y + rhs.height);
    if (right <= left || bottom <= top) {
        return RectF{};
    }
    return RectF{left, top, right - left, bottom - top};
}

RectF union_rect(RectF lhs, RectF rhs) {
    if (lhs.empty()) {
        return rhs;
    }

    if (rhs.empty()) {
        return lhs;
    }

    const float left = std::min(lhs.x, rhs.x);
    const float top = std::min(lhs.y, rhs.y);
    const float right = std::max(lhs.x + lhs.width, rhs.x + rhs.width);
    const float bottom = std::max(lhs.y + lhs.height, rhs.y + rhs.height);
    return RectF{left, top, right - left, bottom - top};
}

RectF command_bounds(const DrawCommand& command) {
    if (command.kind != DrawCommandKind::Line) {
        return inflated_rect(command.bounds, std::max(2.0F, command.stroke_thickness + 2.0F));
    }

    const float left = std::min(command.bounds.x, command.end_point.x);
    const float top = std::min(command.bounds.y, command.end_point.y);
    const float right = std::max(command.bounds.x, command.end_point.x);
    const float bottom = std::max(command.bounds.y, command.end_point.y);
    return inflated_rect(RectF{left, top, right - left, bottom - top},
                         command.stroke_thickness + 2.0F);
}

std::uint8_t color_channel_to_byte(float channel) {
    const float scaled = std::clamp(channel, 0.0F, 1.0F) * 255.0F;
    return static_cast<std::uint8_t>(scaled + 0.5F);
}

COLORREF to_colorref(const Color& color) {
    return RGB(color_channel_to_byte(color.r), color_channel_to_byte(color.g),
               color_channel_to_byte(color.b));
}

float stroke_thickness(float thickness) {
    return thickness <= 0.0F ? 1.0F : thickness;
}

RectF inset_for_stroke(const RectF& rect, float thickness) {
    const float inset = stroke_thickness(thickness) * 0.5F;
    return RectF{
        rect.x + inset,
        rect.y + inset,
        std::max(0.0F, rect.width - inset * 2.0F),
        std::max(0.0F, rect.height - inset * 2.0F),
    };
}

// 清 clip 区到指定颜色，用原生 GDI FillRect，适合 D2D 不可用时的兜底。
void fill_rect_gdi(HDC hdc, const RECT& rect, const Color& color) {
    HBRUSH brush = CreateSolidBrush(to_colorref(color));
    if (brush == nullptr) {
        return;
    }
    FillRect(hdc, &rect, brush);
    DeleteObject(brush);
}

ID2D1DCRenderTarget* create_text_render_target(HDC hdc, const RECT& target_rect) {
    DirectTextSession& session = direct_text_session();
    if (!session.ok()) {
        return nullptr;
    }

    return session.dc_render_target(hdc, target_rect);
}

void replay_paint_commands(HDC hdc, const PaintContext& context, float scale, RectF clip_rect,
                           PointF offset, const RECT& render_target_rect) {
    // 整帧统一走 Direct2D：一次 BeginDraw / 一次 EndDraw，所有 fill / stroke / rect
    // / rounded / ellipse / line / text / bitmap 全部用同一个 render target。
    //
    // 之前是 GDI+ + D2D 交错：text 用 D2D（硬件加速），其它用 GDI+（软件光栅化），
    // 每次切换都要 Flush GDI+ + BeginDraw/EndDraw D2D，一帧里这种切换十几次，光
    // state-sync 成本就吃掉几 ms。改成统一 D2D 之后：
    //   1. 零切换开销
    //   2. 所有图元硬件加速（圆角矩形 / 椭圆在 GPU 上画，比 GDI+ 的 CPU
    //      tessellation 快 5–10×）
    //   3. text 和 shape 共用同一个 brush cache，进一步省构造
    //
    // 按 AA 模式分两档：FillRect / StrokeRect 用 ALIASED（小色块像素精确锐利，
    // 这正是 palette swatch 发虚的根治方向）；rounded / ellipse / line 用
    // PER_PRIMITIVE（AA）。切换只在两档间跳，跳动次数少。
    ID2D1DCRenderTarget* target = create_text_render_target(hdc, render_target_rect);
    DirectTextSession& session = direct_text_session();
    if (target == nullptr) {
        // 没有 D2D 就什么都不画（Windows 10+ 都应该有）。
        // 继续用 GDI 把 clip 区域清成 bg，至少不会留上一帧残影。
        const RECT cr = {
            static_cast<int>(clip_rect.x),
            static_cast<int>(clip_rect.y),
            static_cast<int>(clip_rect.x + clip_rect.width),
            static_cast<int>(clip_rect.y + clip_rect.height),
        };
        fill_rect_gdi(hdc, cr, Color::from_rgba8(20U, 24U, 30U));
        return;
    }

    target->BeginDraw();

    const D2D1_RECT_F d2d_clip = D2D1::RectF(
        clip_rect.x, clip_rect.y,
        clip_rect.x + clip_rect.width, clip_rect.y + clip_rect.height);
    target->PushAxisAlignedClip(d2d_clip, D2D1_ANTIALIAS_MODE_ALIASED);
    // 默认底色兜底（root Panel 通常会覆盖掉，这里只是保险）
    target->Clear(D2D1::ColorF(0.04F, 0.04F, 0.04F, 1.0F));

    target->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);

    D2D1_ANTIALIAS_MODE current_aa = D2D1_ANTIALIAS_MODE_PER_PRIMITIVE;
    target->SetAntialiasMode(current_aa);

    auto ensure_aa = [&](D2D1_ANTIALIAS_MODE m) {
        if (current_aa != m) {
            target->SetAntialiasMode(m);
            current_aa = m;
        }
    };

    for (const DrawCommand& source_command : context.commands()) {
        DrawCommand command = scaled_command(source_command, scale);
        if (!rects_intersect(command_bounds(command), clip_rect)) {
            continue;
        }

        command.bounds = offset_rect(command.bounds, offset);
        command.end_point = offset_point(command.end_point, offset);

        const D2D1_RECT_F d2d_rect = D2D1::RectF(
            command.bounds.x, command.bounds.y,
            command.bounds.x + command.bounds.width,
            command.bounds.y + command.bounds.height);

        ID2D1SolidColorBrush* brush = session.solid_brush(target, command.color);
        if (brush == nullptr && command.kind != DrawCommandKind::DrawTexture) {
            continue;
        }

        switch (command.kind) {
        case DrawCommandKind::FillRect:
            ensure_aa(D2D1_ANTIALIAS_MODE_ALIASED);
            target->FillRectangle(d2d_rect, brush);
            break;
        case DrawCommandKind::StrokeRect: {
            if (!stroke_reaches_clip(command.bounds, command.stroke_thickness, clip_rect)) {
                break;
            }
            ensure_aa(D2D1_ANTIALIAS_MODE_ALIASED);
            const float t = stroke_thickness(command.stroke_thickness);
            const RectF r = inset_for_stroke(command.bounds, t);
            const D2D1_RECT_F sr = D2D1::RectF(r.x, r.y, r.x + r.width, r.y + r.height);
            target->DrawRectangle(sr, brush, t);
            break;
        }
        case DrawCommandKind::FillRoundedRect:
            // Clip 压不到任何圆角 → 退化为 FillRectangle + ALIASED，锐利又便宜。
            // 其它情况走 FillRoundedRectangle + PER_PRIMITIVE。
            if (command.color.a >= 0.999F &&
                !rounded_corners_overlap_clip(command.bounds, command.corner_radius, clip_rect)) {
                ensure_aa(D2D1_ANTIALIAS_MODE_ALIASED);
                target->FillRectangle(d2d_rect, brush);
            } else {
                ensure_aa(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
                const D2D1_ROUNDED_RECT rr = {d2d_rect, command.corner_radius,
                                              command.corner_radius};
                target->FillRoundedRectangle(rr, brush);
            }
            break;
        case DrawCommandKind::StrokeRoundedRect: {
            if (!stroke_reaches_clip(command.bounds, command.stroke_thickness, clip_rect)) {
                break;
            }
            ensure_aa(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
            const float t = stroke_thickness(command.stroke_thickness);
            const RectF r = inset_for_stroke(command.bounds, t);
            const D2D1_RECT_F sr = D2D1::RectF(r.x, r.y, r.x + r.width, r.y + r.height);
            const float radius_adj = std::max(0.0F, command.corner_radius - t * 0.5F);
            const D2D1_ROUNDED_RECT rr = {sr, radius_adj, radius_adj};
            target->DrawRoundedRectangle(rr, brush, t);
            break;
        }
        case DrawCommandKind::FillEllipse: {
            ensure_aa(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
            const float cx = command.bounds.x + command.bounds.width * 0.5F;
            const float cy = command.bounds.y + command.bounds.height * 0.5F;
            const D2D1_ELLIPSE e = {D2D1::Point2F(cx, cy),
                                     command.bounds.width * 0.5F,
                                     command.bounds.height * 0.5F};
            target->FillEllipse(e, brush);
            break;
        }
        case DrawCommandKind::StrokeEllipse: {
            ensure_aa(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
            const float cx = command.bounds.x + command.bounds.width * 0.5F;
            const float cy = command.bounds.y + command.bounds.height * 0.5F;
            const D2D1_ELLIPSE e = {D2D1::Point2F(cx, cy),
                                     command.bounds.width * 0.5F,
                                     command.bounds.height * 0.5F};
            target->DrawEllipse(e, brush, stroke_thickness(command.stroke_thickness));
            break;
        }
        case DrawCommandKind::Line:
            ensure_aa(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
            target->DrawLine(
                D2D1::Point2F(command.bounds.x, command.bounds.y),
                D2D1::Point2F(command.end_point.x, command.end_point.y),
                brush, stroke_thickness(command.stroke_thickness));
            break;
        case DrawCommandKind::Text: {
            IDWriteTextFormat* fmt = session.text_format(
                command.font_size, command.bold, command.text_alignment,
                command.font_family);
            if (fmt == nullptr) {
                break;
            }
            const std::wstring wide_text = utf8_to_wide(command.text);
            // CLIP 默认开 — 避免普通 label / 按钮文字溢出容器边界;
            // 终端 cell 渲染 (1 cell 宽 rect + DirectWrite fallback glyph
            // bbox 超 advance,如 ✓ ✗ 等 dingbat) 要传 command.clip=false,
            // 否则右半边像素会被砍掉显示成半个对勾。
            const D2D1_DRAW_TEXT_OPTIONS text_opts =
                command.clip ? D2D1_DRAW_TEXT_OPTIONS_CLIP : D2D1_DRAW_TEXT_OPTIONS_NONE;
            target->DrawText(
                wide_text.c_str(), static_cast<UINT32>(wide_text.size()), fmt, d2d_rect,
                brush, text_opts);
            break;
        }
        case DrawCommandKind::DrawTexture: {
            // D2D Bitmap 从 CPU 内存创建。alpha mode 看 PixelBuffer 自带的 hint:
            //   - 视频帧 (MF_RGB32):alpha 字节常为 0,要 IGNORE 否则全透明;
            //   - PNG / 装饰资源:RGB 已与 alpha 预乘,要 PREMULTIPLIED 否则
            //     透明像素的 RGB=0 直接显示成黑色(典型表现:icon 周围一圈黑)。
            const auto& buf = command.pixel_buffer;
            if (buf.empty()) {
                ensure_aa(D2D1_ANTIALIAS_MODE_ALIASED);
                ID2D1SolidColorBrush* placeholder =
                    session.solid_brush(target, Color::from_rgba8(32U, 38U, 48U));
                if (placeholder != nullptr) {
                    target->FillRectangle(d2d_rect, placeholder);
                }
                break;
            }
            const D2D1_ALPHA_MODE alpha_mode =
                buf.alpha_mode == AlphaMode::Premultiplied
                    ? D2D1_ALPHA_MODE_PREMULTIPLIED
                    : D2D1_ALPHA_MODE_IGNORE;
            D2D1_BITMAP_PROPERTIES props = D2D1::BitmapProperties(
                D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, alpha_mode));
            ID2D1Bitmap* bmp = nullptr;
            const HRESULT hr = target->CreateBitmap(
                D2D1::SizeU(static_cast<UINT32>(buf.width),
                            static_cast<UINT32>(buf.height)),
                buf.data->data(),
                static_cast<UINT32>(buf.stride),
                &props,
                &bmp);
            if (SUCCEEDED(hr) && bmp != nullptr) {
                target->DrawBitmap(bmp, d2d_rect, 1.0F,
                                   D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
                bmp->Release();
            }
            break;
        }
        case DrawCommandKind::Bezier: {
            // 三次贝塞尔曲线 stroke。D2D PathGeometry — 起点 BeginFigure,
            // AddBezier(p1,p2,p3),EndFigure(open),DrawGeometry。
            ensure_aa(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
            ID2D1PathGeometry* geom = nullptr;
            if (FAILED(session.d2d_factory()->CreatePathGeometry(&geom)) || geom == nullptr) break;
            ID2D1GeometrySink* sink = nullptr;
            if (FAILED(geom->Open(&sink)) || sink == nullptr) {
                geom->Release();
                break;
            }
            sink->BeginFigure(D2D1::Point2F(command.bounds.x, command.bounds.y),
                              D2D1_FIGURE_BEGIN_HOLLOW);
            sink->AddBezier(D2D1::BezierSegment(
                D2D1::Point2F(command.bezier_c1.x, command.bezier_c1.y),
                D2D1::Point2F(command.bezier_c2.x, command.bezier_c2.y),
                D2D1::Point2F(command.end_point.x, command.end_point.y)));
            sink->EndFigure(D2D1_FIGURE_END_OPEN);
            sink->Close();
            target->DrawGeometry(geom, brush, stroke_thickness(command.stroke_thickness));
            sink->Release();
            geom->Release();
            break;
        }
        case DrawCommandKind::FillPolygon: {
            // 任意多边形 fill。PathGeometry + AddLines + EndFigure(closed) + FillGeometry。
            const auto& pts = command.polygon.points;
            if (pts.size() < 3) break;
            ensure_aa(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
            ID2D1PathGeometry* geom = nullptr;
            if (FAILED(session.d2d_factory()->CreatePathGeometry(&geom)) || geom == nullptr) break;
            ID2D1GeometrySink* sink = nullptr;
            if (FAILED(geom->Open(&sink)) || sink == nullptr) {
                geom->Release();
                break;
            }
            sink->BeginFigure(D2D1::Point2F(pts[0].x, pts[0].y), D2D1_FIGURE_BEGIN_FILLED);
            std::vector<D2D1_POINT_2F> rest;
            rest.reserve(pts.size() - 1);
            for (std::size_t i = 1; i < pts.size(); ++i) {
                rest.push_back(D2D1::Point2F(pts[i].x, pts[i].y));
            }
            sink->AddLines(rest.data(), static_cast<UINT32>(rest.size()));
            sink->EndFigure(D2D1_FIGURE_END_CLOSED);
            sink->Close();
            target->FillGeometry(geom, brush);
            sink->Release();
            geom->Release();
            break;
        }
        case DrawCommandKind::FillGradientRect: {
            // 圆角矩形 + 纵向线性渐变(top → bottom)。LinearGradientBrush 两段:
            // 0 = color_top,1 = color_bottom。每帧 create + release 简化生命周期 —
            // session 缓存的话 key 是 (top,bottom) 数对,实际 unique 组合不多但
            // 复杂度上升,V1 暂不缓存。
            ensure_aa(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
            const D2D1_GRADIENT_STOP stops[2] = {
                {0.0F, D2D1::ColorF(command.color.r, command.color.g, command.color.b, command.color.a)},
                {1.0F, D2D1::ColorF(command.gradient_end_color.r, command.gradient_end_color.g,
                                     command.gradient_end_color.b, command.gradient_end_color.a)},
            };
            ID2D1GradientStopCollection* stop_collection = nullptr;
            if (FAILED(target->CreateGradientStopCollection(stops, 2, &stop_collection)) ||
                stop_collection == nullptr) {
                break;
            }
            ID2D1LinearGradientBrush* gbrush = nullptr;
            const D2D1_LINEAR_GRADIENT_BRUSH_PROPERTIES grad_props =
                D2D1::LinearGradientBrushProperties(
                    D2D1::Point2F(command.bounds.x, command.bounds.y),
                    D2D1::Point2F(command.bounds.x,
                                   command.bounds.y + command.bounds.height));
            if (FAILED(target->CreateLinearGradientBrush(grad_props, stop_collection, &gbrush)) ||
                gbrush == nullptr) {
                stop_collection->Release();
                break;
            }
            if (command.corner_radius > 0.0F) {
                const D2D1_ROUNDED_RECT rr = {d2d_rect, command.corner_radius,
                                               command.corner_radius};
                target->FillRoundedRectangle(rr, gbrush);
            } else {
                target->FillRectangle(d2d_rect, gbrush);
            }
            gbrush->Release();
            stop_collection->Release();
            break;
        }
        }
    }

    target->PopAxisAlignedClip();
    const HRESULT end_status = target->EndDraw();
    if (end_status == static_cast<HRESULT>(D2DERR_RECREATE_TARGET)) {
        // 设备丢失（GPU reset / driver reload 等）时 D2D 会要求重建 target。
        // 下次 BindDC 会失败，session 会回退。V1 不做主动重建，下一帧自然恢复。
    }
}

void paint_widget_tree(const Widget& widget, PaintContext& context, RectF clip_rect);
void clear_dirty_widget_tree(Widget& widget);
bool has_dirty(DirtyFlags flags, DirtyFlags target);
bool has_dirty_widget_tree(const Widget& widget, DirtyFlags target);
bool dirty_bounds_widget_tree(const Widget& widget, DirtyFlags target, RectF& bounds);

void ensure_animation_timer(Window& window) {
    if (WindowRuntimeAccess::native_handle(window) == nullptr ||
        WindowRuntimeAccess::animation_timer_active(window)) {
        return;
    }

    SetTimer(reinterpret_cast<HWND>(WindowRuntimeAccess::native_handle(window)), kAnimationTimerId,
             kAnimationTimerIntervalMs, nullptr);
    WindowRuntimeAccess::animation_timer_active(window) = true;
}

void stop_animation_timer(Window& window) {
    if (WindowRuntimeAccess::native_handle(window) == nullptr ||
        !WindowRuntimeAccess::animation_timer_active(window)) {
        return;
    }

    KillTimer(reinterpret_cast<HWND>(WindowRuntimeAccess::native_handle(window)),
              kAnimationTimerId);
    WindowRuntimeAccess::animation_timer_active(window) = false;
}

void invalidate_window(Window& window, BOOL erase = FALSE) {
    if (WindowRuntimeAccess::native_handle(window) != nullptr) {
        InvalidateRect(reinterpret_cast<HWND>(WindowRuntimeAccess::native_handle(window)), nullptr,
                       erase);
    }
}

RECT logical_rect_to_device_rect(Window& window, RectF rect, float inflate = 4.0F) {
    const float scale = normalize_scale(WindowRuntimeAccess::dpi_scale(window));
    const RectF device = scaled_rect(inflated_rect(rect, inflate), scale);
    return RECT{
        scale_to_long(device.x, 1.0F),
        scale_to_long(device.y, 1.0F),
        scale_to_long(device.x + device.width, 1.0F),
        scale_to_long(device.y + device.height, 1.0F),
    };
}

void invalidate_window_rect(Window& window, RectF rect, BOOL erase = FALSE) {
    if (WindowRuntimeAccess::native_handle(window) == nullptr || rect.empty()) {
        return;
    }

    RECT native_rect = logical_rect_to_device_rect(window, rect);
    InvalidateRect(reinterpret_cast<HWND>(WindowRuntimeAccess::native_handle(window)), &native_rect,
                   erase);
}

bool is_large_dirty_area(Window& window, RectF dirty_bounds) {
    if (WindowRuntimeAccess::content(window) == nullptr) {
        return true;
    }

    const RectF root_frame = WindowRuntimeAccess::content(window)->frame();
    const float root_area = root_frame.width * root_frame.height;
    const float dirty_area = dirty_bounds.width * dirty_bounds.height;
    return root_area > 0.0F && dirty_area / root_area > 0.25F;
}

void schedule_deferred_repaint(Window& window) {
    if (WindowRuntimeAccess::native_handle(window) == nullptr ||
        WindowRuntimeAccess::deferred_repaint_pending(window)) {
        return;
    }

    WindowRuntimeAccess::deferred_repaint_pending(window) = true;
    PostMessageW(reinterpret_cast<HWND>(WindowRuntimeAccess::native_handle(window)),
                 kDeferredRepaintMessage, 0, 0);
}

void invalidate_dirty_window(Window& window, BOOL erase = FALSE) {
    if (WindowRuntimeAccess::content(window) == nullptr) {
        invalidate_window(window, erase);
        return;
    }

    // dirty_bounds_widget_tree 的返回值天然就是 has_dirty，直接把两步合成一步，
    // WM_MOUSEMOVE / hover 路径省掉一半 O(N) 遍历。
    RectF dirty_bounds{};
    if (dirty_bounds_widget_tree(*WindowRuntimeAccess::content(window), DirtyFlags::Paint,
                                 dirty_bounds)) {
        if (is_large_dirty_area(window, dirty_bounds)) {
            schedule_deferred_repaint(window);
            return;
        }

        invalidate_window_rect(window, dirty_bounds, erase);
    }
}

void repaint_window_now(Window& window, BOOL erase = FALSE) {
    if (WindowRuntimeAccess::native_handle(window) == nullptr) {
        return;
    }

    RedrawWindow(reinterpret_cast<HWND>(WindowRuntimeAccess::native_handle(window)), nullptr,
                 nullptr, RDW_INVALIDATE | RDW_UPDATENOW | (erase ? RDW_ERASE : RDW_NOERASE));
}

void repaint_window_rect_now(Window& window, RectF rect, BOOL erase = FALSE) {
    if (WindowRuntimeAccess::native_handle(window) == nullptr || rect.empty()) {
        return;
    }

    RECT native_rect = logical_rect_to_device_rect(window, rect);
    RedrawWindow(reinterpret_cast<HWND>(WindowRuntimeAccess::native_handle(window)), &native_rect,
                 nullptr, RDW_INVALIDATE | RDW_UPDATENOW | (erase ? RDW_ERASE : RDW_NOERASE));
}

void repaint_dirty_window_now(Window& window, BOOL erase = FALSE, bool defer_large = true) {
    if (WindowRuntimeAccess::content(window) == nullptr) {
        repaint_window_now(window, erase);
        return;
    }

    RectF dirty_bounds{};
    if (dirty_bounds_widget_tree(*WindowRuntimeAccess::content(window), DirtyFlags::Paint,
                                 dirty_bounds)) {
        if (defer_large && is_large_dirty_area(window, dirty_bounds)) {
            schedule_deferred_repaint(window);
            return;
        }

        repaint_window_rect_now(window, dirty_bounds, erase);
    }
}

void flush_deferred_repaint(Window& window) {
    WindowRuntimeAccess::deferred_repaint_pending(window) = false;
    if (WindowRuntimeAccess::content(window) == nullptr ||
        !has_dirty_widget_tree(*WindowRuntimeAccess::content(window), DirtyFlags::Paint)) {
        return;
    }

    repaint_window_now(window, FALSE);
}

void release_back_buffer(Window& window) {
    HDC memory_dc = reinterpret_cast<HDC>(WindowRuntimeAccess::back_buffer_dc(window));
    HBITMAP bitmap = reinterpret_cast<HBITMAP>(WindowRuntimeAccess::back_buffer_bitmap(window));
    HGDIOBJ old_bitmap =
        reinterpret_cast<HGDIOBJ>(WindowRuntimeAccess::back_buffer_old_bitmap(window));

    if (memory_dc != nullptr) {
        if (old_bitmap != nullptr) {
            SelectObject(memory_dc, old_bitmap);
        }

        if (bitmap != nullptr) {
            DeleteObject(bitmap);
        }

        DeleteDC(memory_dc);
    }

    WindowRuntimeAccess::back_buffer_dc(window) = nullptr;
    WindowRuntimeAccess::back_buffer_bitmap(window) = nullptr;
    WindowRuntimeAccess::back_buffer_old_bitmap(window) = nullptr;
    WindowRuntimeAccess::back_buffer_width(window) = 0;
    WindowRuntimeAccess::back_buffer_height(window) = 0;
}

HDC ensure_back_buffer(Window& window, HDC target_dc, int width, int height) {
    if (width <= 0 || height <= 0) {
        return nullptr;
    }

    HDC memory_dc = reinterpret_cast<HDC>(WindowRuntimeAccess::back_buffer_dc(window));
    if (memory_dc != nullptr && WindowRuntimeAccess::back_buffer_width(window) == width &&
        WindowRuntimeAccess::back_buffer_height(window) == height) {
        return memory_dc;
    }

    release_back_buffer(window);

    memory_dc = CreateCompatibleDC(target_dc);
    if (memory_dc == nullptr) {
        return nullptr;
    }

    HBITMAP bitmap = CreateCompatibleBitmap(target_dc, width, height);
    if (bitmap == nullptr) {
        DeleteDC(memory_dc);
        return nullptr;
    }

    HGDIOBJ old_bitmap = SelectObject(memory_dc, bitmap);
    WindowRuntimeAccess::back_buffer_dc(window) = memory_dc;
    WindowRuntimeAccess::back_buffer_bitmap(window) = bitmap;
    WindowRuntimeAccess::back_buffer_old_bitmap(window) = old_bitmap;
    WindowRuntimeAccess::back_buffer_width(window) = width;
    WindowRuntimeAccess::back_buffer_height(window) = height;
    return memory_dc;
}

void render_window_content(Window& window, HDC hdc, const RECT& client_rect,
                           const RECT& paint_rect) {
    const int client_width = client_rect.right - client_rect.left;
    const int client_height = client_rect.bottom - client_rect.top;
    if (client_width <= 0 || client_height <= 0) {
        return;
    }

    RECT clipped_paint{
        std::max(client_rect.left, paint_rect.left),
        std::max(client_rect.top, paint_rect.top),
        std::min(client_rect.right, paint_rect.right),
        std::min(client_rect.bottom, paint_rect.bottom),
    };
    if (clipped_paint.right <= clipped_paint.left || clipped_paint.bottom <= clipped_paint.top) {
        clipped_paint = client_rect;
    }

    const int paint_width = clipped_paint.right - clipped_paint.left;
    const int paint_height = clipped_paint.bottom - clipped_paint.top;
    const float dpi_scale = normalize_scale(WindowRuntimeAccess::dpi_scale(window));
    const float logical_width = static_cast<float>(client_width) / dpi_scale;
    const float logical_height = static_cast<float>(client_height) / dpi_scale;
    const RectF clip_rect{
        static_cast<float>(clipped_paint.left),
        static_cast<float>(clipped_paint.top),
        static_cast<float>(paint_width),
        static_cast<float>(paint_height),
    };

    HDC memory_dc = ensure_back_buffer(window, hdc, client_width, client_height);
    if (memory_dc == nullptr) {
        return;
    }

    const int saved_dc = SaveDC(memory_dc);
    IntersectClipRect(memory_dc, clipped_paint.left, clipped_paint.top, clipped_paint.right,
                      clipped_paint.bottom);

    // D2D 的 Clear 会在 BeginDraw 之后清 clip 区；这里保留一次 GDI 清底作为
    // D2D 不可用时的兜底（replay_paint_commands 的 fallback 路径也会走到）。
    fill_rect_gdi(memory_dc, clipped_paint, Color::from_rgba8(24U, 28U, 34U));

    if (window.content() != nullptr) {
        // 只在尺寸变化或 Layout 脏时才 arrange。之前每帧都 arrange 一次，对
        // gallery 这种几百个 widget 的树，光 set_frame 链的等值比较都是一笔
        // 明显开销（尤其 WM_TIMER 16ms 触发的动画路径上）。
        float& aw = WindowRuntimeAccess::arranged_width(window);
        float& ah = WindowRuntimeAccess::arranged_height(window);
        const bool size_changed = aw != logical_width || ah != logical_height;
        const bool layout_dirty = has_dirty(window.content()->dirty_flags(), DirtyFlags::Layout) ||
                                  has_dirty_widget_tree(*window.content(), DirtyFlags::Layout);
        if (size_changed || layout_dirty) {
            window.content()->arrange(RectF{
                0.0F,
                0.0F,
                logical_width,
                logical_height,
            });
            aw = logical_width;
            ah = logical_height;
        }

        const RectF logical_clip{
            clip_rect.x / dpi_scale,
            clip_rect.y / dpi_scale,
            clip_rect.width / dpi_scale,
            clip_rect.height / dpi_scale,
        };

        PaintContext& context = WindowRuntimeAccess::paint_context(window);
        context.clear();
        paint_widget_tree(*window.content(), context, logical_clip);
        const RECT render_target_rect{0, 0, client_width, client_height};
        replay_paint_commands(memory_dc, context, dpi_scale, clip_rect, PointF{},
                              render_target_rect);
        clear_dirty_widget_tree(*window.content());
    }

    RestoreDC(memory_dc, saved_dc);
    BitBlt(hdc, clipped_paint.left, clipped_paint.top, paint_width, paint_height, memory_dc,
           clipped_paint.left, clipped_paint.top, SRCCOPY);
}

void paint_widget_tree(const Widget& widget, PaintContext& context, RectF clip_rect) {
    if (!widget.visible()) {
        return;
    }

    if (!rects_intersect(inflated_rect(widget.frame(), 8.0F), clip_rect)) {
        return;
    }

    widget.paint(context);

    // 容器声明 clips_children = true 时(典型:ScrollView),把 clip 收紧到自己
    // frame,让超出 viewport 的 child 在递归早停。不收紧的话 child frame 部分
    // 在 ScrollView 之外但仍在全窗 clip 内时,会被画出来(滚动列表的"溢出像素")。
    const RectF child_clip = widget.clips_children()
                                 ? intersect_rect(clip_rect, widget.frame())
                                 : clip_rect;

    for (const auto& child : widget.children()) {
        const auto* child_widget = dynamic_cast<const Widget*>(child.get());
        if (child_widget != nullptr) {
            paint_widget_tree(*child_widget, context, child_clip);
        }
    }
}

bool has_dirty(DirtyFlags flags, DirtyFlags target) {
    return (flags & target) != DirtyFlags::None;
}

bool has_dirty_widget_tree(const Widget& widget, DirtyFlags target) {
    if (has_dirty(widget.dirty_flags(), target)) {
        return true;
    }
    // subtree_dirty 摘要：子树里没人标过 target 的话直接跳过递归。
    // gallery 这类几百个 widget、动画期间只有 1-2 个真脏的场景，能把
    // O(N) 全树扫描压到 O(dirty_path_length)。
    if (!has_dirty(widget.subtree_dirty_flags(), target)) {
        return false;
    }

    for (const auto& child : widget.children()) {
        const auto* child_widget = dynamic_cast<const Widget*>(child.get());
        if (child_widget != nullptr && has_dirty_widget_tree(*child_widget, target)) {
            return true;
        }
    }

    return false;
}

bool dirty_bounds_widget_tree(const Widget& widget, DirtyFlags target, RectF& bounds) {
    bool found = false;
    if (has_dirty(widget.dirty_flags(), target)) {
        // 用 effective_paint_bounds 取代 frame —— Dropdown 等 popup widget
        // 实际绘制范围超出自己 frame,需要把浮层一并算进 invalidate 区,
        // 否则 mark_dirty 后只刷 trigger,popup 要等下次别的事件才能可见。
        bounds = widget.effective_paint_bounds();
        found = true;
    }

    // subtree_dirty 没标过 target 时，子树里也不会有 dirty，跳过递归。
    if (has_dirty(widget.subtree_dirty_flags(), target)) {
        for (const auto& child : widget.children()) {
            const auto* child_widget = dynamic_cast<const Widget*>(child.get());
            if (child_widget == nullptr) {
                continue;
            }

            RectF child_bounds{};
            if (dirty_bounds_widget_tree(*child_widget, target, child_bounds)) {
                bounds = found ? union_rect(bounds, child_bounds) : child_bounds;
                found = true;
            }
        }
    }

    return found;
}

void clear_dirty_widget_tree(Widget& widget) {
    widget.clear_dirty();
    // 子树整树清完后，subtree_dirty 摘要也要清掉，否则下次 mark_dirty 的早停判定
    // 会因为祖先 subtree_dirty 仍然包含目标 flag 而提前返回，新的 dirty 反而冒不上来。
    widget.clear_subtree_dirty();

    for (const auto& child : widget.children()) {
        auto* child_widget = dynamic_cast<Widget*>(child.get());
        if (child_widget != nullptr) {
            clear_dirty_widget_tree(*child_widget);
        }
    }
}

bool tick_widget_tree(Widget& widget, float delta_seconds) {
    if (!widget.visible()) {
        return false;
    }

    bool active = widget.tick(delta_seconds);
    for (const auto& child : widget.children()) {
        auto* child_widget = dynamic_cast<Widget*>(child.get());
        if (child_widget != nullptr) {
            active = tick_widget_tree(*child_widget, delta_seconds) || active;
        }
    }

    return active;
}

EventState load_event_state(Window& window) {
    return EventState{
        WindowRuntimeAccess::hovered_widget(window),
        WindowRuntimeAccess::pressed_widget(window),
        WindowRuntimeAccess::focused_widget(window),
    };
}

void save_event_state(Window& window, const EventState& state) {
    WindowRuntimeAccess::hovered_widget(window) = state.hovered;
    WindowRuntimeAccess::pressed_widget(window) = state.pressed;
    WindowRuntimeAccess::focused_widget(window) = state.focused;
}

PointF lparam_to_client_point(LPARAM lparam) {
    return PointF{
        static_cast<float>(GET_X_LPARAM(lparam)),
        static_cast<float>(GET_Y_LPARAM(lparam)),
    };
}

PointF lparam_to_logical_point(Window& window, LPARAM lparam) {
    return device_to_logical(lparam_to_client_point(lparam),
                             WindowRuntimeAccess::dpi_scale(window));
}

// UTF-16 → UTF-8。WM_DROPFILES 的 DragQueryFileW 拿到的是 wchar 路径,jtUI
// 内部统一 UTF-8(DropFilesEvent::paths_utf8 / 后续 std::filesystem::u8path
// 链路),host 侧转一次落地。失败 / 空串都返回空 string,调用方丢弃即可。
std::string wide_to_utf8_host(const wchar_t* w) {
    if (w == nullptr || *w == L'\0') return {};
    const int needed = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0,
                                            nullptr, nullptr);
    if (needed <= 1) return {};  // -1 includes NUL,1 = empty
    std::string out(static_cast<std::size_t>(needed - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w, -1, out.data(), needed,
                         nullptr, nullptr);
    return out;
}


bool perform_window_action(Window& window, WindowAction action) {
    HWND hwnd = reinterpret_cast<HWND>(WindowRuntimeAccess::native_handle(window));
    if (hwnd == nullptr) {
        return false;
    }

    switch (action) {
    case WindowAction::Minimize:
        ShowWindow(hwnd, SW_MINIMIZE);
        return true;
    case WindowAction::ToggleMaximize: {
        const bool maximized = IsZoomed(hwnd) != FALSE;
        ShowWindow(hwnd, maximized ? SW_RESTORE : SW_MAXIMIZE);
        return true;
    }
    case WindowAction::Close:
        PostMessageW(hwnd, WM_CLOSE, 0, 0);
        return true;
    case WindowAction::None:
    case WindowAction::DragMove:
        break;
    }

    return false;
}

void activate_widget(Window& window, Widget* widget, PointF point) {
    if (widget == nullptr || !widget->enabled()) {
        return;
    }

    // 系统级 window action（拖拽 / 最小化 / 最大化 / 关闭）优先于业务 click：
    // frameless 窗口的标题栏区点击不应该再触发 widget 业务回调。
    if (perform_window_action(window, widget->window_action_at(point))) {
        return;
    }

    // 业务 click 沿 root → target 的命中链走 capture/target/bubble 三阶段。
    // Target phase Widget::on_event 默认实现会调 on_click(point)。祖先 widget
    // 想拦截或观察可以 override on_event，按 phase 判定后调 ev.handled = true。
    Widget* root = WindowRuntimeAccess::content(window).get();
    if (root == nullptr) {
        return;
    }
    std::vector<Widget*> path;
    EventDispatcher::build_path(*root, point, path);
    if (path.empty()) {
        return;
    }
    MouseEvent mouse{};
    mouse.kind = EventKind::MouseClick;
    mouse.type = EventType::MouseUp;
    mouse.position = point;
    Event event = mouse;
    EventDispatcher::dispatch_event_along_path(path, event);
    // 不在这里 invalidate：紧接着 WM_LBUTTONUP 会走同步 repaint_dirty_window_now，
    // 再遍历一次脏树只会多花时间。
}

bool register_window_class() {
    static bool registered = false;
    if (registered) {
        return true;
    }

    WNDCLASSEXW window_class{};
    window_class.cbSize = sizeof(window_class);
    window_class.lpfnWndProc = [](HWND hwnd, UINT message, WPARAM wparam,
                                  LPARAM lparam) -> LRESULT {
        auto* window = reinterpret_cast<Window*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));

        switch (message) {
        case kDeferredRepaintMessage:
            if (window != nullptr) {
                flush_deferred_repaint(*window);
                return 0;
            }
            break;
        case kPendingCallbackMessage:
            // 安全地 drain 所有 post 进来的 callback。这条消息独立于 widget tick /
            // event dispatch,callback 内部 rebuild widget tree 不会 UAF。
            if (window != nullptr && window->application() != nullptr) {
                window->application()->drain_pending_callbacks();
                if (WindowRuntimeAccess::content(*window) != nullptr) {
                    repaint_dirty_window_now(*window, FALSE, /*defer_large=*/false);
                }
            }
            return 0;
        case WM_NCCREATE: {
            const auto* create_struct = reinterpret_cast<const CREATESTRUCTW*>(lparam);
            auto* created_window = reinterpret_cast<Window*>(create_struct->lpCreateParams);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(created_window));
            // **关键**: 提前赋 native_handle_。CreateWindowExW 内部派发
            // WM_NCCREATE → WM_CREATE → WM_SIZE 等都是同步,只有 return
            // 之后调用方才能拿到 hwnd 赋给 native_handle_。但中间触发的
            // WM_SIZE 会让 on_resized → rebuild → app.post,post 内部检查
            // `windows_.front()->native_handle_` 仍为 nullptr → PostMessage
            // 跳过 → callback 永久卡在 pending_callbacks_,且 rebuild_pending
            // atomic 永远 true → 后续切主题 / resize 全部 coalesced 表现
            // 为"严重延迟"。在最早的 WM_NCCREATE 就赋值修复这条死锁。
            WindowRuntimeAccess::native_handle(*created_window) = hwnd;
            WindowRuntimeAccess::dpi_scale(*created_window) = window_dpi_scale(hwnd);
            // 注册系统拖放。P1 期走 WM_DROPFILES 简易路径(只在 drop 时拿到
            // 路径列表,没有 hover 视觉反馈)。P2 期切 IDropTarget(OleInitialize
            // + RegisterDragDrop)就能支持拖动悬停高亮 + 虚拟文件(jtcli →
            // 桌面下载方向需要)。届时仅替换本调用点,WM_DROPFILES case 下线,
            // DropFilesEvent 上层接口不变。
            DragAcceptFiles(hwnd, TRUE);
            return TRUE;
        }
        case WM_NCCALCSIZE:
            if (window != nullptr && window->options().frameless && wparam == TRUE) {
                return 0;
            }
            break;
        case WM_GETMINMAXINFO: {
            // Frameless windows that return 0 from WM_NCCALCSIZE confuse
            // Windows' default maximize math — the system uses the
            // window's full bounding rect including the would-be frame,
            // so SW_MAXIMIZE bleeds 8-12 px past every screen edge (the
            // taskbar gets clipped or a "fat invisible border" eats
            // input on the right / bottom). Override here to clamp to
            // the active monitor's work area exactly.
            if (window == nullptr || !window->options().frameless) break;
            auto* mmi = reinterpret_cast<MINMAXINFO*>(lparam);
            HMONITOR monitor =
                MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
            MONITORINFO mi{};
            mi.cbSize = sizeof(mi);
            if (!GetMonitorInfoW(monitor, &mi)) break;
            const int work_w = mi.rcWork.right - mi.rcWork.left;
            const int work_h = mi.rcWork.bottom - mi.rcWork.top;
            mmi->ptMaxPosition.x = mi.rcWork.left - mi.rcMonitor.left;
            mmi->ptMaxPosition.y = mi.rcWork.top  - mi.rcMonitor.top;
            mmi->ptMaxSize.x      = work_w;
            mmi->ptMaxSize.y      = work_h;
            mmi->ptMaxTrackSize.x = work_w;
            mmi->ptMaxTrackSize.y = work_h;
            return 0;
        }
        case WM_NCPAINT:
            if (window != nullptr && window->options().frameless) {
                return 0;
            }
            break;
        case WM_NCACTIVATE:
            if (window != nullptr && window->options().frameless) {
                return TRUE;
            }
            break;
        case WM_NCHITTEST: {
            if (window == nullptr || !window->options().frameless) {
                break;
            }

            const float dpi_scale = WindowRuntimeAccess::dpi_scale(*window);
            const LONG border = window->options().resizable ? scale_to_long(6.0F, dpi_scale) : 0L;
            RECT native_rect{};
            GetWindowRect(hwnd, &native_rect);
            const LONG x = GET_X_LPARAM(lparam);
            const LONG y = GET_Y_LPARAM(lparam);

            const bool left = border > 0 && x >= native_rect.left && x < native_rect.left + border;
            const bool right =
                border > 0 && x < native_rect.right && x >= native_rect.right - border;
            const bool top = border > 0 && y >= native_rect.top && y < native_rect.top + border;
            const bool bottom =
                border > 0 && y < native_rect.bottom && y >= native_rect.bottom - border;

            if (top && left) {
                return HTTOPLEFT;
            }
            if (top && right) {
                return HTTOPRIGHT;
            }
            if (bottom && left) {
                return HTBOTTOMLEFT;
            }
            if (bottom && right) {
                return HTBOTTOMRIGHT;
            }
            if (left) {
                return HTLEFT;
            }
            if (right) {
                return HTRIGHT;
            }
            if (top) {
                return HTTOP;
            }
            if (bottom) {
                return HTBOTTOM;
            }

            if (WindowRuntimeAccess::content(*window) != nullptr) {
                POINT client_point{x, y};
                ScreenToClient(hwnd, &client_point);
                const PointF logical_point = device_to_logical(
                    PointF{static_cast<float>(client_point.x), static_cast<float>(client_point.y)},
                    dpi_scale);
                Widget* hit = EventDispatcher::hit_test(
                    *WindowRuntimeAccess::content(*window), logical_point);
                if (hit != nullptr &&
                    hit->window_action_at(logical_point) == WindowAction::DragMove) {
                    return HTCAPTION;
                }
            }

            return HTCLIENT;
        }
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT: {
            PAINTSTRUCT paint{};
            HDC hdc = BeginPaint(hwnd, &paint);

            RECT client_rect{};
            GetClientRect(hwnd, &client_rect);

            if (window != nullptr) {
                render_window_content(*window, hdc, client_rect, paint.rcPaint);
            } else {
                fill_rect_gdi(hdc, client_rect, Color::from_rgba8(24U, 28U, 34U));
            }

            EndPaint(hwnd, &paint);
            return 0;
        }
        case WM_MOUSEMOVE: {
            if (window == nullptr) {
                return 0;
            }

            TRACKMOUSEEVENT event{};
            event.cbSize = sizeof(event);
            event.dwFlags = TME_LEAVE;
            event.hwndTrack = hwnd;
            TrackMouseEvent(&event);

            EventState state = load_event_state(*window);
            EventDispatcher::dispatch_pointer_move(WindowRuntimeAccess::content(*window).get(),
                                                   lparam_to_logical_point(*window, lparam), state);
            save_event_state(*window, state);
            // 直接调 invalidate_dirty_window —— 它内部会一次遍历同时判定 has_dirty
            // 和 bounds，不需要再走一遍 has_dirty_widget_tree 预检。
            if (WindowRuntimeAccess::content(*window) != nullptr) {
                invalidate_dirty_window(*window, FALSE);
            }
            return 0;
        }
        case WM_MOUSELEAVE:
            if (window != nullptr) {
                EventState state = load_event_state(*window);
                EventDispatcher::dispatch_pointer_leave(state);
                save_event_state(*window, state);
                if (WindowRuntimeAccess::content(*window) != nullptr &&
                    has_dirty_widget_tree(*WindowRuntimeAccess::content(*window), DirtyFlags::Paint)) {
                    invalidate_dirty_window(*window, FALSE);
                }
            }
            return 0;
        case WM_LBUTTONDOWN: {
            if (window == nullptr || WindowRuntimeAccess::content(*window) == nullptr) {
                return 0;
            }

            SetFocus(hwnd);
            const PointF point = lparam_to_logical_point(*window, lparam);
            EventState state = load_event_state(*window);
            Widget* hit = EventDispatcher::dispatch_pointer_down(
                WindowRuntimeAccess::content(*window).get(), point, state);
            if (hit != nullptr) {
                SetCapture(hwnd);
            }
            const bool focus_changed = EventDispatcher::set_focus(
                state, hit != nullptr && hit->accepts_focus() ? hit : nullptr);
            save_event_state(*window, state);
            if (focus_changed) {
                invalidate_dirty_window(*window, FALSE);
            }
            // 按下也可能启动动画（Button 的 press 过渡、后续其他受 pressed() 影响的组件），
            // 不在这里 ensure 的话 tick 要等到 LBUTTONUP 才跑，按下期间根本不动。
            ensure_animation_timer(*window);
            // 关键：在同步 paint 之前先推进一帧动画。否则这一帧画的还是动画目标
            // 为 0 的初始值，真正的第一帧动画要等 WM_TIMER（~16-30ms 以后）
            // 才出现，用户感受就是"按下和反馈之间有一拍"。
            if (WindowRuntimeAccess::content(*window) != nullptr) {
                tick_widget_tree(*WindowRuntimeAccess::content(*window), 1.0F / 60.0F);
            }
            // 鼠标按下也算一次 tick，更新时间戳，下次 WM_TIMER delta 才不会从
            // 上次定时器时间起算（那时间戳通常远在过去）。
            {
                LARGE_INTEGER now{};
                QueryPerformanceCounter(&now);
                WindowRuntimeAccess::last_tick_qpc(*window) = now.QuadPart;
            }
            repaint_dirty_window_now(*window, FALSE, /*defer_large=*/false);
            return 0;
        }
        case WM_RBUTTONDOWN: {
            if (window == nullptr || WindowRuntimeAccess::content(*window) == nullptr) {
                return 0;
            }
            const PointF point = lparam_to_logical_point(*window, lparam);
            EventDispatcher::dispatch_pointer_right_down(
                WindowRuntimeAccess::content(*window).get(), point);
            repaint_dirty_window_now(*window, FALSE, /*defer_large=*/false);
            return 0;
        }
        // 系统拖放落到窗口。wparam=HDROP,DragQueryFileW 拿路径数,逐一 UTF-8
        // 转码进 paths_utf8;DragQueryPoint 拿客户坐标 → 经 device_to_logical
        // 转 jtUI 逻辑坐标(同 mouse 路径);最后走 EventDispatcher::dispatch_drop_files
        // 沿命中链派发。必须 DragFinish 释放 HDROP — 否则 shell 进程持有的资源
        // 拖久了会泄漏。
        case WM_DROPFILES: {
            if (window == nullptr || WindowRuntimeAccess::content(*window) == nullptr) {
                if (wparam != 0) DragFinish(reinterpret_cast<HDROP>(wparam));
                return 0;
            }
            HDROP hdrop = reinterpret_cast<HDROP>(wparam);
            const UINT count = DragQueryFileW(hdrop, 0xFFFFFFFFu, nullptr, 0);
            std::vector<std::string> paths;
            paths.reserve(count);
            for (UINT i = 0; i < count; ++i) {
                const UINT len_no_nul = DragQueryFileW(hdrop, i, nullptr, 0);
                if (len_no_nul == 0) continue;
                std::wstring wpath(static_cast<std::size_t>(len_no_nul) + 1, L'\0');
                const UINT got = DragQueryFileW(hdrop, i, wpath.data(),
                                                 static_cast<UINT>(wpath.size()));
                if (got == 0) continue;
                wpath.resize(got);
                std::string utf8 = wide_to_utf8_host(wpath.c_str());
                if (!utf8.empty()) paths.push_back(std::move(utf8));
            }
            POINT pt{};
            DragQueryPoint(hdrop, &pt);
            const PointF point = device_to_logical(
                PointF{static_cast<float>(pt.x), static_cast<float>(pt.y)},
                WindowRuntimeAccess::dpi_scale(*window));
            DragFinish(hdrop);

            if (!paths.empty()) {
                EventDispatcher::dispatch_drop_files(
                    WindowRuntimeAccess::content(*window).get(),
                    point, std::move(paths));
                repaint_dirty_window_now(*window, FALSE,
                                          /*defer_large=*/false);
            }
            return 0;
        }
        case WM_LBUTTONUP: {
            if (window == nullptr) {
                return 0;
            }

            const PointF point = lparam_to_logical_point(*window, lparam);
            EventState state = load_event_state(*window);
            Widget* activation = nullptr;
            EventDispatcher::dispatch_pointer_up(WindowRuntimeAccess::content(*window).get(), point,
                                                 state, activation);
            save_event_state(*window, state);

            if (activation != nullptr) {
                activate_widget(*window, activation, point);
            }

            if (GetCapture() == hwnd) {
                ReleaseCapture();
            }

            EventState post_state = load_event_state(*window);
            EventDispatcher::dispatch_pointer_move(WindowRuntimeAccess::content(*window).get(),
                                                   point, post_state);
            save_event_state(*window, post_state);

            ensure_animation_timer(*window);
            // 同 LBUTTONDOWN：先推进一帧动画，再同步 paint，让释放后的过渡
            // (Switch 的 knob 往回滑 / Button 的亮度恢复) 从这一帧就开始。
            if (WindowRuntimeAccess::content(*window) != nullptr) {
                tick_widget_tree(*WindowRuntimeAccess::content(*window), 1.0F / 60.0F);
            }
            {
                LARGE_INTEGER now{};
                QueryPerformanceCounter(&now);
                WindowRuntimeAccess::last_tick_qpc(*window) = now.QuadPart;
            }
            // 点击释放是用户输入路径，强制同步绘制，否则主题/语言这类改全树的操作会被
            // defer_large 延到下一条 PostMessage，用户能明显感知到一帧以上的延迟。
            repaint_dirty_window_now(*window, FALSE, /*defer_large=*/false);
            return 0;
        }
        // IME 候选窗口跟随光标 — 仅在 STARTCOMPOSITION 时 set 一次位置,
        // 之后让默认 wndproc 处理。曾试过 WM_IME_COMPOSITION + WM_IME_NOTIFY
        // 都拦截重设位置,但 WM_IME_NOTIFY 有几十种 IMN_* 子事件,在某些
        // 输入法(终端 + 搜狗)下递归触发 ImmSetCandidateWindow → IME 状态
        // 机循环 → 进程卡死被 kill。STARTCOMPOSITION 设一次足够 — 一次
        // 组字会话内光标几乎不会移动(用户专心选字),候选条位置稳定。
        case WM_IME_STARTCOMPOSITION: {
            if (window != nullptr) {
                Widget* focused = WindowRuntimeAccess::focused_widget(*window);
                if (focused != nullptr) {
                    HIMC himc = ImmGetContext(hwnd);
                    if (himc != nullptr) {
                        const float scale = WindowRuntimeAccess::dpi_scale(*window);
                        const PointF caret = focused->ime_caret_position();
                        COMPOSITIONFORM cf{};
                        cf.dwStyle = CFS_POINT;
                        cf.ptCurrentPos.x = static_cast<LONG>(caret.x * scale);
                        cf.ptCurrentPos.y = static_cast<LONG>(caret.y * scale);
                        ImmSetCompositionWindow(himc, &cf);
                        CANDIDATEFORM candf{};
                        candf.dwIndex = 0;
                        candf.dwStyle = CFS_CANDIDATEPOS;
                        candf.ptCurrentPos = cf.ptCurrentPos;
                        ImmSetCandidateWindow(himc, &candf);
                        ImmReleaseContext(hwnd, himc);
                    }
                }
            }
            break;  // 让默认 wndproc 接管后续 IME 流程
        }
        // IME composition message — 只放行 GCS_RESULTSTR (用户提交的最终
        // 字符,走 WM_CHAR 进入 widget),屏蔽 GCS_COMPSTR / GCS_COMPATTR /
        // GCS_COMPCLAUSE 等组字临时字符串 flags。某些 IME (搜狗 / 微软)
        // 默认在 client 区域 **inline 绘制** composition string,直接画在
        // widget 文字层上,看起来像「输入中文时后面的代码被覆盖」。strip
        // 掉那些 flags 让 IME 不 inline,候选条仍正常弹(由系统候选窗负责)。
        case WM_IME_COMPOSITION: {
            if ((lparam & GCS_RESULTSTR) != 0) {
                // 提交字符走 default → 触发 WM_CHAR 给 dispatch_text_input
                return DefWindowProcW(hwnd, message, wparam, GCS_RESULTSTR);
            }
            // 其它 composition flags 全 strip,IME 不 inline 渲染
            return 0;
        }
        case WM_CHAR:
            if (window != nullptr) {
                EventState state = load_event_state(*window);
                // WM_CHAR delivers UTF-16 code units. For BMP code points
                // (most ASCII / Latin / CJK, U+0000-U+FFFF) it's one
                // message with wparam = the code unit. For non-BMP it's
                // two messages: high surrogate (U+D800-U+DBFF) then low
                // surrogate (U+DC00-U+DFFF). Combine them into a UTF-32
                // scalar before dispatch — gates everywhere downstream
                // expect a complete code-point. UI thread is single, so
                // a thread_local pending state is sufficient.
                static thread_local wchar_t s_pending_high = 0;
                const wchar_t code = static_cast<wchar_t>(wparam);
                char32_t cp = 0;
                if (code >= 0xD800 && code <= 0xDBFF) {
                    s_pending_high = code;
                    return 0;  // wait for the low surrogate
                }
                if (code >= 0xDC00 && code <= 0xDFFF) {
                    if (s_pending_high == 0) {
                        // Orphan low surrogate — drop, don't crash anything.
                        return 0;
                    }
                    cp = 0x10000U
                       + ((static_cast<char32_t>(s_pending_high) - 0xD800U) << 10)
                       + (static_cast<char32_t>(code) - 0xDC00U);
                    s_pending_high = 0;
                } else {
                    s_pending_high = 0;  // any non-surrogate clears state
                    cp = static_cast<char32_t>(code);
                }
                if (EventDispatcher::dispatch_text_input(state, cp)) {
                    repaint_dirty_window_now(*window, FALSE, /*defer_large=*/false);
                    return 0;
                }
            }
            break;
        case WM_MOUSEWHEEL: {
            if (window == nullptr || WindowRuntimeAccess::content(*window) == nullptr) {
                return 0;
            }
            // WM_MOUSEWHEEL 的 lparam 是屏幕坐标，要转 client。
            POINT screen_pt{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
            ScreenToClient(hwnd, &screen_pt);
            const PointF logical = device_to_logical(
                PointF{static_cast<float>(screen_pt.x), static_cast<float>(screen_pt.y)},
                WindowRuntimeAccess::dpi_scale(*window));
            // WHEEL_DELTA = 120 是一个"刻度"。除掉得到浮点 notch 数。
            const float delta = static_cast<float>(GET_WHEEL_DELTA_WPARAM(wparam))
                                / static_cast<float>(WHEEL_DELTA);
            if (EventDispatcher::dispatch_pointer_wheel(
                    WindowRuntimeAccess::content(*window).get(), logical, delta)) {
                repaint_dirty_window_now(*window, FALSE, /*defer_large=*/false);
            }
            return 0;
        }
        case WM_KEYDOWN:
            if (window != nullptr) {
                // GetKeyState 高位（0x8000）表示当前键按下，低位是 toggle 状态。
                // 这里只关心瞬时按下，所以用 < 0（int16_t 高位即符号位）。
                const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
                const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
                const bool alt = (GetKeyState(VK_MENU) & 0x8000) != 0;
                // 全局快捷键优先：先匹配 Application::shortcuts_，命中则消费，
                // 不再 dispatch 给 focused widget。Ctrl+B / Esc / Ctrl+, 等都走这里。
                if (window->application() != nullptr &&
                    window->application()->try_invoke_shortcut(
                        static_cast<std::int32_t>(wparam), ctrl, shift, alt)) {
                    repaint_dirty_window_now(*window, FALSE, /*defer_large=*/false);
                    return 0;
                }
                EventState state = load_event_state(*window);
                // VK_TAB 默认走焦点循环;shift 决定方向。但 focused widget
                // 如果 override Widget::wants_tab() return true (终端 / 编辑器
                // 等想把 Tab 当字符消费),就跳过焦点循环,让 dispatch_key_down
                // 把 VK_TAB 正常派发给 widget 自己处理。
                //
                // 设计为 widget-local opt-in 而不是 application-global flag,
                // 因为同一个 app 里既有想吃 Tab 的 widget(终端)又有想被 Tab
                // 切换焦点的 widget(对话框里的 TextInput),只能根据当前 focus
                // 决定。
                constexpr std::int32_t vk_tab = 0x09;
                if (wparam == vk_tab) {
                    Widget* focused = WindowRuntimeAccess::focused_widget(*window);
                    const bool widget_consumes_tab =
                        (focused != nullptr && focused->wants_tab());
                    if (!widget_consumes_tab) {
                        Widget* root_widget =
                            WindowRuntimeAccess::content(*window).get();
                        if (EventDispatcher::advance_focus(
                                state, root_widget, /*reverse=*/shift)) {
                            save_event_state(*window, state);
                            repaint_dirty_window_now(
                                *window, FALSE, /*defer_large=*/false);
                        }
                        return 0;
                    }
                    // fall through:wants_tab widget 接管,走 dispatch_key_down
                    // 路径(下面的 if 块),Tab 字符通过 on_key_down / on_event
                    // 抵达 widget。
                }
                if (EventDispatcher::dispatch_key_down(state, static_cast<std::int32_t>(wparam),
                                                       shift, ctrl, alt)) {
                    repaint_dirty_window_now(*window, FALSE, /*defer_large=*/false);
                    return 0;
                }
            }
            break;
        case WM_TIMER:
            if (window != nullptr && wparam == kAnimationTimerId &&
                WindowRuntimeAccess::content(*window) != nullptr) {
                stop_animation_timer(*window);

                // 用真实 wall-clock 算 delta。之前硬编码 1/60s = 16.67ms，但
                // WM_TIMER 是 16ms，timer 又会因为 UI 忙偶尔延迟，假 delta 会让
                // AudioPlayer 的 played_position 模型偏离 WASAPI 真实播放速度，
                // 触发"提交追赶"导致卡顿。
                LARGE_INTEGER freq{};
                LARGE_INTEGER now{};
                QueryPerformanceFrequency(&freq);
                QueryPerformanceCounter(&now);
                std::int64_t& last = WindowRuntimeAccess::last_tick_qpc(*window);
                float delta_seconds = 1.0F / 60.0F;
                if (last != 0 && freq.QuadPart > 0) {
                    const std::int64_t diff = now.QuadPart - last;
                    delta_seconds = static_cast<float>(
                        static_cast<double>(diff) / static_cast<double>(freq.QuadPart));
                    // 异常大 delta（>500ms）通常是窗口被冻结/移动；强制 clamp
                    // 让动画/音频不会一次性跳过头。
                    if (delta_seconds > 0.5F) delta_seconds = 0.5F;
                    if (delta_seconds < 0.0F) delta_seconds = 1.0F / 60.0F;
                }
                last = now.QuadPart;

                if (tick_widget_tree(*WindowRuntimeAccess::content(*window),
                                      delta_seconds)) {
                    // 关键：同步绘制。之前用 invalidate_dirty_window（InvalidateRect）
                    // 让 OS 异步派 WM_PAINT，每一帧动画都要吃一次消息调度延迟，
                    // 叠起来就是用户看到的"卡顿 + 抽帧"。同步走 RedrawWindow(RDW_UPDATENOW)
                    // 把 tick → pixel 关在同一个 WM_TIMER 回调里。
                    repaint_dirty_window_now(*window, FALSE, /*defer_large=*/false);
                    ensure_animation_timer(*window);
                }
                return 0;
            }
            break;
        case WM_DPICHANGED:
            if (window != nullptr) {
                WindowRuntimeAccess::dpi_scale(*window) = dpi_to_scale(HIWORD(wparam));
                const auto* suggested_rect = reinterpret_cast<const RECT*>(lparam);
                if (suggested_rect != nullptr) {
                    SetWindowPos(hwnd, nullptr, suggested_rect->left, suggested_rect->top,
                                 suggested_rect->right - suggested_rect->left,
                                 suggested_rect->bottom - suggested_rect->top,
                                 SWP_NOZORDER | SWP_NOACTIVATE);
                }
                invalidate_window(*window, FALSE);
                return 0;
            }
            break;
        case WM_SIZE:
            if (window != nullptr) {
                // 拿新 client area 物理 size,转 logical(除 dpi_scale)。
                // wparam 是 size type (SIZE_MINIMIZED 等);lparam 低 16 位 = width,
                // 高 16 位 = height。
                if (wparam != SIZE_MINIMIZED) {
                    const float dpi_scale = normalize_scale(WindowRuntimeAccess::dpi_scale(*window));
                    const float new_w = static_cast<float>(LOWORD(lparam)) / dpi_scale;
                    const float new_h = static_cast<float>(HIWORD(lparam)) / dpi_scale;
                    // emit signal 让 host 重 build content tree。host 通常通过
                    // Application::post 排到帧间隙(避免在 WM_SIZE 栈里析构 widget)。
                    window->on_resized().emit(SizeF{new_w, new_h});
                }
                invalidate_window(*window, FALSE);
            } else {
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        case WM_CLOSE:
            // 让 host 注入的 close_handler 决定是否真关。force flag 是 host 在
            // 确认对话框 OK 后设的"放行 ticket",消费一次后清零。没 handler 或
            // handler 返回 true → 走原 DestroyWindow 路径。
            if (window != nullptr) {
                if (!window->consume_force_close()) {
                    const auto& h = window->close_handler();
                    if (h && !h()) {
                        return 0;  // host 拒绝本次关闭,静默忽略
                    }
                }
            }
            DestroyWindow(hwnd);
            return 0;
        case WM_DESTROY:
            if (window != nullptr) {
                stop_animation_timer(*window);
                release_back_buffer(*window);
                WindowRuntimeAccess::native_handle(*window) = nullptr;
            }
            PostQuitMessage(0);
            return 0;
        default:
            break;
        }

        return DefWindowProcW(hwnd, message, wparam, lparam);
    };
    window_class.hInstance = GetModuleHandleW(nullptr);
    window_class.hCursor = LoadCursor(nullptr, IDC_ARROW);
    window_class.hbrBackground = nullptr;
    window_class.lpszClassName = kWindowClassName;

    const ATOM atom = RegisterClassExW(&window_class);
    if (atom == 0) {
        const DWORD error = GetLastError();
        if (error != ERROR_CLASS_ALREADY_EXISTS) {
            return false;
        }
    }

    registered = true;
    return true;
}

DWORD compute_window_style(const WindowOptions& options) {
    DWORD style = WS_SYSMENU | WS_MINIMIZEBOX;
    if (options.frameless) {
        style |= WS_POPUP;
    } else {
        style |= WS_CAPTION;
    }

    if (options.resizable) {
        style |= WS_THICKFRAME | WS_MAXIMIZEBOX;
    }

    return style;
}

void suppress_native_frame(HWND handle) {
    // Frameless 窗口启用 DWM 系统阴影。
    //
    // 关键:之前用 DWMWA_NCRENDERING_POLICY=DISABLED 关掉 NC 渲染,这把
    // DWM 阴影一并关了 —— frameless 窗口贴在桌面上,浅色主题下跟桌面背
    // 景几乎融为一体。改成 ENABLED + DwmExtendFrameIntoClientArea(MARGINS
    // {0,0,0,1}) 是 Win32 frameless+shadow 的 canonical 配方:
    //   - WM_NCCALCSIZE 返回 0 让 client = window(无可见 NC 边框);
    //   - DwmExtendFrameIntoClientArea 告诉 DWM「我把系统 frame 延伸到
    //     客户区 N 像素」,任意一边非零都会触发 DWM 给整个窗口画 drop shadow;
    //   - DWMNCRP_ENABLED 让 NC 渲染保持开启 — 阴影由 DWM 在 NC 路径渲染,
    //     NC 关掉就没阴影。
    // MARGINS 4 个字段顺序 = cxLeftWidth / cxRightWidth / cyTopHeight /
    // cyBottomHeight。早期用 {1,1,1,1} 四周各 1px,鼠标进入触发 DWM NC
    // 重绘时四条边都会刷出 active border 的 highlight(深色主题下尤其明
    // 显),自定义标题栏 / 自管 client 之外露出一圈"系统残边"。
    // 改成 {0,0,0,1} 只在底部留 1px 触发 shadow,上 / 左 / 右三条边完全
    // 无 frame visuals。但底部那 1px 在内容区底部不被 sidebar 盖住时
    // (例如终端区域贴底) 仍可见 — 这是当前已知遗留, 经多轮尝试
    // (BORDER_COLOR=NONE / =bg_base / IMMERSIVE_DARK_MODE 跟随主题切换)
    // 都会让主题切换性能严重劣化 (双 invalidate + 多 DwmSetWindowAttribute
    // 调用累积), 5-18 决定回退接受这条 1px 残边换主题切换流畅。
    // 根因解需要更激进的方案 (自管 shadow / 去 WS_THICKFRAME), 待后续。
    const DWMNCRENDERINGPOLICY rendering_policy = DWMNCRP_ENABLED;
    DwmSetWindowAttribute(handle, DWMWA_NCRENDERING_POLICY, &rendering_policy,
                          sizeof(rendering_policy));
    const MARGINS shadow_margins{0, 0, 0, 1};
    DwmExtendFrameIntoClientArea(handle, &shadow_margins);

    SetWindowPos(handle, nullptr, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
}

} // namespace
#endif

Window::Window(WindowOptions options) : options_(std::move(options)) {}

const WindowOptions& Window::options() const noexcept {
    return options_;
}

const std::string& Window::title() const noexcept {
    return options_.title;
}

bool Window::visible() const noexcept {
    return visible_;
}

Widget* Window::content() const noexcept {
    return content_.get();
}

void Window::set_title(std::string title) {
    options_.title = std::move(title);
#if defined(_WIN32)
    if (native_handle_ != nullptr) {
        const std::wstring wide_title = utf8_to_wide(options_.title);
        SetWindowTextW(reinterpret_cast<HWND>(native_handle_),
                       wide_title.empty() ? L"" : wide_title.c_str());
    }
#endif
}

void Window::set_visible(bool visible) noexcept {
    visible_ = visible;
#if defined(_WIN32)
    if (native_handle_ != nullptr) {
        ShowWindow(reinterpret_cast<HWND>(native_handle_), visible_ ? SW_SHOW : SW_HIDE);
    }
#endif
}

void Window::set_content(std::unique_ptr<Widget> root) {
    content_ = std::move(root);
#if defined(_WIN32)
    WindowRuntimeAccess::hovered_widget(*this) = nullptr;
    WindowRuntimeAccess::pressed_widget(*this) = nullptr;
    WindowRuntimeAccess::focused_widget(*this) = nullptr;
    invalidate_window(*this, TRUE);
#endif
}

void Window::set_focused_widget(Widget* widget) noexcept {
    if (focused_widget_ == widget) return;
    if (focused_widget_ != nullptr) {
        focused_widget_->set_focused(false);
    }
    focused_widget_ = widget;
    if (focused_widget_ != nullptr) {
        focused_widget_->set_focused(true);
    }
}

void Window::reset_pointer_state(bool safe_to_deref) noexcept {
    if (safe_to_deref) {
        if (hovered_widget_ != nullptr) {
            hovered_widget_->set_hovered(false);
        }
        if (pressed_widget_ != nullptr) {
            pressed_widget_->set_pressed(false);
        }
        if (focused_widget_ != nullptr) {
            focused_widget_->set_focused(false);
        }
    }
    hovered_widget_ = nullptr;
    pressed_widget_ = nullptr;
    focused_widget_ = nullptr;
#if defined(_WIN32)
    if (native_handle_ != nullptr) {
        HWND hwnd = reinterpret_cast<HWND>(native_handle_);
        if (GetCapture() == hwnd) {
            ReleaseCapture();
        }
    }
#endif
}

Window& Application::create_window(WindowOptions options) {
    windows_.push_back(std::make_unique<Window>(std::move(options)));
    windows_.back()->application_ = this;
    return *windows_.back();
}

const std::vector<std::unique_ptr<Window>>& Application::windows() const noexcept {
    return windows_;
}

ShortcutId Application::register_shortcut(Shortcut shortcut) {
    const ShortcutId id = next_shortcut_id_++;
    shortcuts_.push_back(ShortcutEntry{id, std::move(shortcut)});
    return id;
}

void Application::remove_shortcut(ShortcutId id) {
    shortcuts_.erase(
        std::remove_if(shortcuts_.begin(), shortcuts_.end(),
                       [id](const ShortcutEntry& e) { return e.id == id; }),
        shortcuts_.end());
}

bool Application::try_invoke_shortcut(std::int32_t key_code, bool ctrl, bool shift,
                                      bool alt) const {
    for (const auto& entry : shortcuts_) {
        const Shortcut& s = entry.shortcut;
        if (s.key_code == key_code && s.ctrl == ctrl && s.shift == shift && s.alt == alt) {
            if (s.callback) {
                s.callback();
            }
            return true;
        }
    }
    return false;
}

namespace {
// 进程级"当前活着的 Application"指针。jtUI 允许多 Application 共存,所以
// 这里用 atomic + CAS-on-clear 处理 LIFO 多实例:析构只在自己仍然是
// current 时才清,否则保留(给可能存在的、尚未析构的兄弟实例继续提供
// instance())。单实例 jtcli 场景下退化成普通 set/clear。
std::atomic<Application*> g_current_application{nullptr};
}  // namespace

Application::Application() {
    g_current_application.store(this, std::memory_order_release);
}

Application* Application::instance() noexcept {
    return g_current_application.load(std::memory_order_acquire);
}

Application::~Application() {
    // 等所有 run_async worker 退出 — worker 内部 *this 还会被访问(post + release)。
    // 不等就 UAF:Application 死后 worker 完成时访问 self → 段错误。
    {
        std::unique_lock<std::mutex> lk(worker_done_mu_);
        worker_done_cv_.wait(lk, [this] { return in_flight_workers_.load() == 0; });
    }
    // 仅当我是 current 才清;否则有可能在多实例 stack 里压住别的兄弟,留给它。
    Application* expected = this;
    g_current_application.compare_exchange_strong(
        expected, nullptr,
        std::memory_order_acq_rel,
        std::memory_order_relaxed);
}

float Application::measure_text_width(const std::string& text,
                                       const std::string& font_family,
                                       float font_size,
                                       bool bold) const {
    if (text.empty() || font_size <= 0.0F) return 0.0F;
    DirectTextSession& session = direct_text_session();
    if (!session.ok()) return 0.0F;

    // 复用 jtUI 自身 text_format cache。注意:text_format 第一个参数是
    // float font_size (12.5pt 这种),内部自己算 font_size_key = round(size*100)
    // 当 cache key。之前错把 font_size_key (1250) 当 size 传进去,等于让
    // DirectWrite 创建 1250pt 字体,advance 膨胀 100 倍 → 单字符 measure
    // 返回 687px,光标 hit-test 第一个字符就吞完整个 click_x 飞行首。
    IDWriteTextFormat* format = session.text_format(
        font_size, bold, TextAlignment::Leading, font_family);
    if (format == nullptr) return 0.0F;

    // UTF-8 → wide
    const std::wstring wide = utf8_to_wide(text);
    if (wide.empty()) return 0.0F;

    IDWriteTextLayout* layout = nullptr;
    const HRESULT hr = session.dwrite_factory()->CreateTextLayout(
        wide.c_str(), static_cast<UINT32>(wide.size()),
        format, /*maxWidth=*/100000.0F, /*maxHeight=*/100000.0F, &layout);
    if (FAILED(hr) || layout == nullptr) return 0.0F;

    DWRITE_TEXT_METRICS metrics{};
    layout->GetMetrics(&metrics);
    layout->Release();

    // 注:返回的是 96 DPI 下 font_size pt 的 advance,即 widget 视觉空间
    // (logical px) 中的字符宽度。jtUI 的 replay_paint_commands 内部把
    // font_size 和 bounds 都按 dpi_scale 缩放再交给 D2D 渲染,渲染出的
    // device px 已经被 widget 的 logical 坐标系反向除回去 — 所以 widget
    // 视觉宽度恰好就是这个 96 DPI advance,不需要再乘 scale (之前乘了一次
    // 让光标第一个字符就吃完整个 click_x → 光标停留行首)。
    return metrics.widthIncludingTrailingWhitespace;
}

void Application::register_async_worker() {
    in_flight_workers_.fetch_add(1, std::memory_order_acq_rel);
}

void Application::release_async_worker() {
    if (in_flight_workers_.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        std::lock_guard<std::mutex> lk(worker_done_mu_);
        worker_done_cv_.notify_all();
    }
}

void Application::post(std::function<void()> callback) {
    if (!callback) return;
    {
        std::lock_guard<std::mutex> lk(pending_mu_);
        pending_callbacks_.push_back(std::move(callback));
    }

#if defined(_WIN32)
    // 触发 message pump:发一个自定义 WM_APP 消息让 WndProc 在下次 iteration 调
    // drain_pending_callbacks。pump 任意 windows 上的 hwnd 都行;选第一个。
    // 注:windows_ 由主线程写,post 可能从 worker thread 调 — 读 windows_ 在
    // Application 创建 window 之后才会发生(host 生命周期保证),且 native_handle_
    // 只在 create_window 时设一次,worker 读不会和写竞争。
    if (!windows_.empty() && windows_.front()->native_handle_ != nullptr) {
        // 复用 anonymous namespace 顶部的 kPendingCallbackMessage(WM_APP+2),
        // 不再局部 redeclare — 之前的局部 constexpr 触发 C4459 shadowing 警告。
        PostMessageW(reinterpret_cast<HWND>(windows_.front()->native_handle_),
                     kPendingCallbackMessage, 0, 0);
    }
#else
    // Linux:没 GUI loop,Application::run 直接 return 0。post 没"延后"语义,
    // 立即同步调 callback(因为不会有 "下一帧" 的概念)。drain 在这里执行。
    drain_pending_callbacks();
#endif
}

void Application::drain_pending_callbacks() {
    // swap 出本地 vector 再调,让 callback 内部 post 新 callback 不会让我们
    // 当前迭代器失效(新 callback 进入 pending_callbacks_,留待下次 drain)。
    // mutex 只盖 swap,callback 调用过程在锁外 — 否则 callback 内部调 post
    // 会死锁。
    std::vector<std::function<void()>> local;
    {
        std::lock_guard<std::mutex> lk(pending_mu_);
        local.swap(pending_callbacks_);
    }
    for (auto& cb : local) {
        if (cb) cb();
    }
}

#if defined(_WIN32)
namespace {

// 把系统 timer 精度拉到 1ms。Windows 默认系统时钟 tick 是 15.6ms，意味着
// SetTimer(16ms) 实际到 WM_TIMER 的时间可能飘到 30ms+，这是 Button 按下后
// "差半拍才变暗"的最根本来源。timeBeginPeriod(1) 之后，16ms 的 timer 能
// 稳定在 ~16ms 触发。退出时 timeEndPeriod 对齐恢复。
//
// Windows 10 21H2 之后 timeBeginPeriod 改为进程内生效，不会再全局拖累其他
// 进程功耗；旧系统仍然全局 —— 对一个活跃前台 UI 应用来说这个代价可接受。
class HighResolutionTimerScope {
  public:
    HighResolutionTimerScope() {
        TIMECAPS caps{};
        if (timeGetDevCaps(&caps, sizeof(caps)) == MMSYSERR_NOERROR) {
            period_ = std::max<UINT>(caps.wPeriodMin, 1U);
            if (timeBeginPeriod(period_) == TIMERR_NOERROR) {
                active_ = true;
            }
        }
    }

    HighResolutionTimerScope(const HighResolutionTimerScope&) = delete;
    HighResolutionTimerScope& operator=(const HighResolutionTimerScope&) = delete;

    ~HighResolutionTimerScope() {
        if (active_) {
            timeEndPeriod(period_);
        }
    }

  private:
    UINT period_{1};
    bool active_{false};
};

} // namespace
#endif

int Application::run() {
#if defined(_WIN32)
    if (windows_.empty()) {
        return 0;
    }

    HighResolutionTimerScope high_res_timer{};

    // OLE 初始化 — DoDragDrop / RegisterDragDrop / IDataObject / OleSetClipboard
    // 全部依赖。OleInitialize 内部调 CoInitializeEx(STA),COM 进程级单次,
    // 重复调返回 S_FALSE 也 OK。失败(极少见,仅 RPC 服务异常)只代表拖出下载
    // 不可用,主功能(终端 / 上传 / 拖入)仍能跑 — 不 fail run() 整体。
    // 同线程 OleUninitialize 在 message loop 退出后调,顺序对称。
    const HRESULT ole_hr = OleInitialize(nullptr);
    const bool ole_initialized = SUCCEEDED(ole_hr);

    (void)enable_process_dpi_awareness();

    if (!register_window_class()) {
        if (ole_initialized) OleUninitialize();
        return -1;
    }

    HINSTANCE instance = GetModuleHandleW(nullptr);

    for (const auto& window : windows_) {
        const DWORD style = compute_window_style(window->options_);
        const float initial_dpi_scale = system_dpi_scale();
        window->dpi_scale_ = initial_dpi_scale;
        RECT bounds{
            0,
            0,
            scale_to_long(window->options_.size.width, initial_dpi_scale),
            scale_to_long(window->options_.size.height, initial_dpi_scale),
        };

        // frameless 下 WM_NCCALCSIZE 返回 0，client == window，
        // 再 AdjustWindowRectEx 会把 WS_THICKFRAME 的边框也算进 client，
        // 导致请求的 size 比实际 client 小一圈，右下会露出底层背景。
        if (!window->options_.frameless) {
            if (AdjustWindowRectExForDpi(
                    &bounds, style, FALSE, 0,
                    static_cast<UINT>(round_to_int(initial_dpi_scale * 96.0F))) == FALSE) {
                AdjustWindowRectEx(&bounds, style, FALSE, 0);
            }
        }

        const std::wstring wide_title = utf8_to_wide(window->options_.title);
        HWND handle =
            CreateWindowExW(0, kWindowClassName, wide_title.empty() ? L"jtUI" : wide_title.c_str(),
                            style, CW_USEDEFAULT, CW_USEDEFAULT, bounds.right - bounds.left,
                            bounds.bottom - bounds.top, nullptr, nullptr, instance, window.get());

        if (handle == nullptr) {
            return -1;
        }

        window->native_handle_ = handle;
        window->dpi_scale_ = window_dpi_scale(handle);
        if (window->options_.frameless) {
            suppress_native_frame(handle);
        }
        // Optional: center on the active monitor's work area. Done after
        // CreateWindowExW so we can MonitorFromWindow on the actual handle
        // (multi-monitor setups vary). Uses ptMaxPosition-ish math but
        // applied as an absolute SetWindowPos.
        if (window->options_.center_on_screen) {
            HMONITOR monitor =
                MonitorFromWindow(handle, MONITOR_DEFAULTTOPRIMARY);
            MONITORINFO mi{};
            mi.cbSize = sizeof(mi);
            if (GetMonitorInfoW(monitor, &mi)) {
                RECT win{};
                GetWindowRect(handle, &win);
                const int win_w = win.right - win.left;
                const int win_h = win.bottom - win.top;
                const int work_w = mi.rcWork.right - mi.rcWork.left;
                const int work_h = mi.rcWork.bottom - mi.rcWork.top;
                const int x = mi.rcWork.left + (work_w - win_w) / 2;
                const int y = mi.rcWork.top  + (work_h - win_h) / 2;
                SetWindowPos(handle, nullptr, x, y, 0, 0,
                              SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
            }
        }
        ensure_animation_timer(*window);
        ShowWindow(handle, window->visible_ ? SW_SHOW : SW_HIDE);
        UpdateWindow(handle);
    }

    // Safety net: native_handle 已通过 WM_NCCREATE 提前赋值, 但任何启动期
    // 在 PostMessage 路径上失败的 callback (例如其它代码在 app.run 之前
    // post 的) 都先 drain 一次, 避免它们卡死在 pending 列表里饿死后续
    // rebuild。drain 内部 swap + 跑, 不会跟接下来的消息泵竞争。
    if (!windows_.empty() && windows_.front()->native_handle_ != nullptr) {
        drain_pending_callbacks();
        // 跑完之后, 后续 widget tree 可能需要重画(callback 内部 set_content
        // 会 invalidate, 但还没进消息泵 paint 不会跑)。让消息泵自然 drain
        // 即可, 第一次 WM_PAINT 就把新树画出来。
    }

    MSG message{};
    while (GetMessageW(&message, nullptr, 0, 0) > 0) {
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }

    // OLE 反初始化 — 必须跟 OleInitialize 同线程调,且严格成对。
    if (ole_initialized) OleUninitialize();

    return static_cast<int>(message.wParam);
#else
    return 0;
#endif
}

// Window::request_close — 触发 WM_CLOSE 走 wndproc(再次走 close_handler /
// force_close ticket 逻辑)。Linux 端没 native handle,no-op。
void Window::request_close() noexcept {
#if defined(_WIN32)
    if (native_handle_ != nullptr) {
        PostMessageW(static_cast<HWND>(native_handle_), WM_CLOSE, 0, 0);
    }
#endif
}

} // namespace hui
