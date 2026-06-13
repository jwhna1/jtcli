#pragma once

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "hui/foundation/color.hpp"
#include "hui/foundation/geometry.hpp"
#include "hui/foundation/pixel_buffer.hpp"

namespace hui {

enum class TextAlignment : std::uint8_t {
    Leading,   // 左对齐(LTR)/ 顶对齐
    Center,    // 居中
    Trailing,  // 右对齐(LTR)/ 底对齐 — DWrite DWRITE_TEXT_ALIGNMENT_TRAILING
};

enum class DrawCommandKind : std::uint8_t {
    FillRect,
    StrokeRect,
    FillRoundedRect,
    StrokeRoundedRect,
    FillEllipse,
    StrokeEllipse,
    Line,
    Text,
    DrawTexture,
    Bezier,            // 三次贝塞尔曲线 stroke,p0=bounds.{x,y} p1=control1 p2=control2 p3=end_point
    FillPolygon,       // 任意多边形 fill,顶点列表存 polygon_points
    FillGradientRect,  // 圆角矩形 + 纵向线性渐变(color = 顶部色,gradient_end_color = 底部色)
};

// 多边形顶点数据(Polygon 命令携带)。共享 vector 让命令复制廉价。
struct PolygonPoints {
    std::vector<PointF> points;
};

struct DrawCommand {
    DrawCommandKind kind {DrawCommandKind::FillRect};
    RectF bounds {};
    Color color {};
    std::string text {};
    std::uint64_t resource_id {0};
    float stroke_thickness {1.0F};
    float corner_radius {0.0F};
    float font_size {14.0F};
    bool bold {false};
    PointF end_point {};
    TextAlignment text_alignment {TextAlignment::Leading};
    // 字体族名(空 = 默认 Segoe UI)。terminal/code 等需要 monospace 的场景传
    // "Consolas" / "Cascadia Mono" 之类。application.cpp 的 text_format 缓
    // 存 key 包含 font_family,所以多种字体共存不冲突。
    std::string font_family {};
    // DrawTexture 命令携带的像素数据。shared_ptr<vector> 共享，复制命令廉价。
    // resource_id 是给未来纹理 registry 用的键；v1 replay 直接用 pixel_buffer。
    PixelBuffer pixel_buffer {};
    // Bezier 命令的 p1 / p2 控制点(p0 = bounds 起点,p3 = end_point)。
    PointF bezier_c1 {};
    PointF bezier_c2 {};
    // FillPolygon 顶点(顺序连接,自动闭合)。
    PolygonPoints polygon {};
    // FillGradientRect 底部色(顶部色用 color 字段)。
    Color gradient_end_color {};
    // Text 命令是否启用 D2D1_DRAW_TEXT_OPTIONS_CLIP。默认 true,跟历史行为一致;
    // 终端 view 这种"每 cell 1 字符 + 1 cell 宽 rect"的网格渲染要传 false,
    // 否则 DirectWrite fallback (✓ ✗ ➤ 之类的 dingbat / Segoe UI Symbol)
    // glyph 的 visible bbox 超过 cell advance 时右半边会被裁。
    bool clip {true};
};

class PaintContext {
public:
    void fill_rect(RectF bounds, Color color) {
        DrawCommand c{};
        c.kind = DrawCommandKind::FillRect;
        c.bounds = bounds;
        c.color = color;
        commands_.push_back(std::move(c));
    }

    void stroke_rect(RectF bounds, Color color, float thickness = 1.0F) {
        DrawCommand c{};
        c.kind = DrawCommandKind::StrokeRect;
        c.bounds = bounds;
        c.color = color;
        c.stroke_thickness = thickness;
        commands_.push_back(std::move(c));
    }

    void fill_rounded_rect(RectF bounds, Color color, float radius) {
        DrawCommand c{};
        c.kind = DrawCommandKind::FillRoundedRect;
        c.bounds = bounds;
        c.color = color;
        c.corner_radius = radius;
        commands_.push_back(std::move(c));
    }

    void stroke_rounded_rect(RectF bounds, Color color, float radius, float thickness = 1.0F) {
        DrawCommand c{};
        c.kind = DrawCommandKind::StrokeRoundedRect;
        c.bounds = bounds;
        c.color = color;
        c.corner_radius = radius;
        c.stroke_thickness = thickness;
        commands_.push_back(std::move(c));
    }

    void fill_ellipse(RectF bounds, Color color) {
        DrawCommand c{};
        c.kind = DrawCommandKind::FillEllipse;
        c.bounds = bounds;
        c.color = color;
        commands_.push_back(std::move(c));
    }

    void stroke_ellipse(RectF bounds, Color color, float thickness = 1.0F) {
        DrawCommand c{};
        c.kind = DrawCommandKind::StrokeEllipse;
        c.bounds = bounds;
        c.color = color;
        c.stroke_thickness = thickness;
        commands_.push_back(std::move(c));
    }

    void line(PointF start, PointF end, Color color, float thickness = 1.0F) {
        DrawCommand c{};
        c.kind = DrawCommandKind::Line;
        c.bounds = RectF{start.x, start.y, 0.0F, 0.0F};
        c.color = color;
        c.stroke_thickness = thickness;
        c.end_point = end;
        commands_.push_back(std::move(c));
    }

    // 三次贝塞尔曲线(p0 起点,p1/p2 控制点,p3 终点)。stroke only — 路径填充
    // 用 fill_polygon 把 bezier 离散后传顶点(避免 PathGeometry 复杂度爆炸)。
    void draw_bezier(PointF p0, PointF p1, PointF p2, PointF p3, Color color,
                      float thickness = 1.0F) {
        DrawCommand c{};
        c.kind = DrawCommandKind::Bezier;
        c.bounds = RectF{p0.x, p0.y, 0.0F, 0.0F};
        c.color = color;
        c.stroke_thickness = thickness;
        c.end_point = p3;
        c.bezier_c1 = p1;
        c.bezier_c2 = p2;
        commands_.push_back(std::move(c));
    }

    // 任意多边形填充。顶点列表自动闭合(最后一点连回第一点)。3 个以下的顶点
    // 视为退化,后端 noop。复杂多边形 (>200 顶点) 后端可能裁断 — 大型几何请
    // 拆成多个小调用。
    void fill_polygon(std::vector<PointF> points, Color color) {
        if (points.size() < 3) return;
        DrawCommand c{};
        c.kind = DrawCommandKind::FillPolygon;
        c.color = color;
        // bounds 用顶点 AABB 让 dirty rect 跟踪有数。
        float x0 = points[0].x, y0 = points[0].y, x1 = x0, y1 = y0;
        for (const auto& p : points) {
            if (p.x < x0) x0 = p.x;
            if (p.x > x1) x1 = p.x;
            if (p.y < y0) y0 = p.y;
            if (p.y > y1) y1 = p.y;
        }
        c.bounds = RectF{x0, y0, x1 - x0, y1 - y0};
        c.polygon.points = std::move(points);
        commands_.push_back(std::move(c));
    }

    // 圆角矩形 + 纵向线性渐变(top → bottom)。后端 D2D 用 LinearGradientBrush
    // (start.y = bounds.y, end.y = bounds.y + bounds.height)。radius=0 → 普通矩形。
    void fill_gradient_rect(RectF bounds, Color color_top, Color color_bottom, float radius = 0.0F) {
        DrawCommand c{};
        c.kind = DrawCommandKind::FillGradientRect;
        c.bounds = bounds;
        c.color = color_top;
        c.gradient_end_color = color_bottom;
        c.corner_radius = radius;
        commands_.push_back(std::move(c));
    }

    void draw_text(
        RectF bounds,
        std::string text,
        Color color,
        TextAlignment alignment = TextAlignment::Leading,
        float font_size = 14.0F,
        bool bold = false,
        bool clip = true) {
        DrawCommand c{};
        c.kind = DrawCommandKind::Text;
        c.bounds = bounds;
        c.color = color;
        c.text = std::move(text);
        c.font_size = font_size;
        c.bold = bold;
        c.text_alignment = alignment;
        c.clip = clip;
        commands_.push_back(std::move(c));
    }

    // 同名重载,允许指定字体族。空字符串 fallback 到默认 Segoe UI。terminal /
    // file-tree 等想用 monospace 的场景走这个版本传 "Consolas" 之类。
    // clip=false: 关掉 D2D1_DRAW_TEXT_OPTIONS_CLIP,见 DrawCommand::clip 注释。
    void draw_text(
        RectF bounds,
        std::string text,
        Color color,
        TextAlignment alignment,
        float font_size,
        bool bold,
        std::string font_family,
        bool clip = true) {
        DrawCommand c{};
        c.kind = DrawCommandKind::Text;
        c.bounds = bounds;
        c.color = color;
        c.text = std::move(text);
        c.font_size = font_size;
        c.bold = bold;
        c.text_alignment = alignment;
        c.font_family = std::move(font_family);
        c.clip = clip;
        commands_.push_back(std::move(c));
    }

    // 渲染纹理。直接传 PixelBuffer，replay 端用它构造 Gdiplus::Bitmap 并 DrawImage。
    // resource_id 留着给将来做 GPU 端 texture 缓存 / Skia SkImage 的 key（v1 没用上）。
    // pixel_buffer.empty() 时视作占位，后端画一个 bg_raised 底色 + "Texture" 文字。
    void draw_texture(RectF bounds, PixelBuffer buffer,
                      Color tint = Color{1.0F, 1.0F, 1.0F, 1.0F},
                      std::uint64_t resource_id = 0) {
        DrawCommand c{};
        c.kind = DrawCommandKind::DrawTexture;
        c.bounds = bounds;
        c.color = tint;
        c.resource_id = resource_id;
        c.pixel_buffer = std::move(buffer);
        commands_.push_back(std::move(c));
    }

    [[nodiscard]] const std::vector<DrawCommand>& commands() const noexcept {
        return commands_;
    }

    void clear() noexcept {
        // vector::clear 不 shrink capacity，下一帧的 push_back 都是 O(1) 无分配。
        commands_.clear();
    }

    // 预留容量。Gallery 场景一帧典型 200-400 条命令，预留能把头几帧的
    // push_back realloc 开销也省掉。
    void reserve(std::size_t n) { commands_.reserve(n); }

private:
    std::vector<DrawCommand> commands_ {};
};

}  // namespace hui
