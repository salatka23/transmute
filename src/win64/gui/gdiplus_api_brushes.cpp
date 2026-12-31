#include "win64/runtime/core_foundation.hpp"
#include "win64/gui/gdiplus_engine.hpp"

#include <algorithm>

// Brushes, pens and line caps.
namespace transmute::win64::gdip {

namespace {

// Pens and three kinds of brush have a transform with the same six calls.
struct OfPen { static Transform& of(Args& a) { return a.object<Pen>(0)->transform; } };
template<int kind> std::shared_ptr<Brush> brush(Args& a) {
    auto b = a.object<Brush>(0);
    require(b->kind == kind);
    return b;
}
template<int kind> struct OfBrush { static Transform& of(Args& a) { return brush<kind>(a)->transform; } };

template<class Of> Va get_transform(Args& a) { a.object<MatrixObject>(1)->m = Of::of(a); return Ok; }
template<class Of> Va set_transform(Args& a) {
    auto& m = Of::of(a);
    const auto to = a.object<MatrixObject>(1)->m;
    require(std::abs(determinant(to)) > 1e-12);
    m = to;
    return Ok;
}
template<class Of> Va reset_transform(Args& a) { Of::of(a) = CGAffineTransformIdentity; return Ok; }
template<class Of> Va multiply_transform(Args& a) {
    auto& m = Of::of(a);
    const auto by = a.maybe<MatrixObject>(1);
    if (!by) return Ok;
    require(std::abs(determinant(by->m)) > 1e-12);
    multiply(m, by->m, a.word(2));
    return Ok;
}
template<class Of> Va translate_transform(Args& a) { multiply(Of::of(a), CGAffineTransformMakeTranslation(a.real(1), a.real(2)), a.word(3)); return Ok; }
template<class Of> Va scale_transform(Args& a) { multiply(Of::of(a), CGAffineTransformMakeScale(a.real(1), a.real(2)), a.word(3)); return Ok; }
template<class Of> Va rotate_transform(Args& a) { multiply(Of::of(a), rotation(a.real(1)), a.word(2)); return Ok; }

template<int kind> Va get_wrap(Args& a) { return a.put(1, brush<kind>(a)->wrap); }
template<int kind> Va set_wrap(Args& a) {
    const auto b = brush<kind>(a);
    const int wrap = a.i32(1);
    if (kind == Brush::Linear) require(wrap != Clamp);
    if (wrap >= 0 && wrap <= 4) b->wrap = wrap;
    return Ok;
}

// ------------------------------------------------------------------ blends

template<int kind> Va blend_count(Args& a) { return a.put(1, int(brush<kind>(a)->gradient.factors.size())); }
template<int kind> Va get_blend(Args& a) {
    const auto b = brush<kind>(a);
    a.need({1, 2});
    const auto& g = b->gradient;
    require(a.i32(3) > 0);
    require(std::size_t(a.i32(3)) >= g.factors.size(), InsufficientBuffer);
    a.put_list(a.at(1), std::span<const float>(g.factors));
    if (g.factors.size() > 1) a.put_list(a.at(2), std::span<const float>(g.positions));
    return Ok;
}
template<int kind> Va set_blend(Args& a) {
    const auto b = brush<kind>(a);
    a.need({1, 2});
    require(a.i32(3) > 0);
    auto factors = a.list<float>(a.at(1), a.word(3)), positions = a.list<float>(a.at(2), a.word(3));
    require(factors.size() == 1 || (positions.front() == 0 && positions.back() == 1));
    b->gradient.factors = std::move(factors);
    b->gradient.positions = std::move(positions);
    b->gradient.colors.clear();
    b->gradient.color_positions.clear();
    return Ok;
}
template<int kind> Va preset_count(Args& a) { return a.put(1, int(brush<kind>(a)->gradient.colors.size())); }
template<int kind> Va get_preset(Args& a) {
    const auto b = brush<kind>(a);
    a.need({1, 2});
    const auto& g = b->gradient;
    if (kind == Brush::PathGradient) require(a.i32(3) >= 0, OutOfMemory);
    require(a.i32(3) >= 2);
    require(!g.colors.empty(), GenericError);
    require(std::size_t(a.i32(3)) >= g.colors.size(), InsufficientBuffer);
    a.put_list(a.at(1), std::span<const Word>(g.colors));
    a.put_list(a.at(2), std::span<const float>(g.color_positions));
    return Ok;
}
template<int kind> Va set_preset(Args& a) {
    const auto b = brush<kind>(a);
    a.need({1, 2});
    require(a.i32(3) >= 2);
    auto colors = a.list<Word>(a.at(1), a.word(3));
    auto positions = a.list<float>(a.at(2), a.word(3));
    require(positions.front() == 0 && positions.back() == 1);
    b->gradient.colors = std::move(colors);
    b->gradient.color_positions = std::move(positions);
    return Ok;
}

void shape_blend(Brush& b, float focus, float scale, const std::function<double(double)>& rise, int steps) {
    require(focus >= 0 && focus <= 1 && scale >= 0 && scale <= 1);
    auto& g = b.gradient;
    g.factors.clear();
    g.positions.clear();
    g.colors.clear();
    g.color_positions.clear();
    if (focus > 0)
        for (int i = 0; i <= steps; ++i) {
            g.positions.push_back(focus * float(i) / float(steps));
            g.factors.push_back(float(scale * rise(double(i) / steps)));
        }
    if (focus < 1)
        for (int i = focus > 0 ? 1 : 0; i <= steps; ++i) {
            g.positions.push_back(i == steps ? 1 : focus + (1 - focus) * float(i) / float(steps));
            g.factors.push_back(float(scale * rise(1 - double(i) / steps)));
        }
}
template<int kind> Va linear_blend(Args& a) {
    shape_blend(*brush<kind>(a), a.real(1), a.real(2), [](double t) { return t; }, 1);
    return Ok;
}
template<int kind> Va sigma_blend(Args& a) {
    // The integral of a bell curve over two and a half deviations each way.
    static const double end = std::erf(2.5 / std::sqrt(2.));
    shape_blend(*brush<kind>(a), a.real(1), a.real(2),
                [](double t) { return (std::erf((t - .5) * 5 / std::sqrt(2.)) / end + 1) / 2; }, 255);
    return Ok;
}
template<int kind> Va get_gamma(Args& a) { return a.put_flag(1, brush<kind>(a)->gradient.gamma); }
template<int kind> Va set_gamma(Args& a) { brush<kind>(a)->gradient.gamma = a.flag(1); return Ok; }

// ------------------------------------------------------------------ making

std::shared_ptr<Brush> make(Brush::Kind kind, int wrap) {
    auto b = std::make_shared<Brush>();
    b->kind = kind;
    b->wrap = wrap >= 0 && wrap <= 4 ? wrap : int(Tile);
    return b;
}

template<bool w> Va line_brush(Args& a) {
    a.need({0, 1, 5});
    require(a.i32(4) != Clamp);
    const auto from = a.points(0, 1, w)[0], to = a.points(1, 1, w)[0];
    require(!(from == to), OutOfMemory);
    auto b = make(Brush::Linear, a.i32(4));
    set_line(*b, from, to);
    b->color = a.word(2);
    b->back = a.word(3);
    return a.put_new(5, b);
}
Va line_brush(Args& a, bool w, double angle, bool scalable, unsigned wrap) {
    a.need({0, wrap + 1});
    require(a.i32(wrap) != Clamp);
    const auto r = a.rect_at(0, w);
    require(r.w != 0 && r.h != 0, OutOfMemory);
    auto b = make(Brush::Linear, a.i32(wrap));
    set_line(*b, r, angle, scalable);
    b->color = a.word(1);
    b->back = a.word(2);
    return a.put_new(wrap + 1, b);
}
template<bool w> Va line_brush_in(Args& a) {
    require(a.i32(3) >= 0 && a.i32(3) <= 3);
    constexpr double angles[]{0, 90, 45, 135};
    return line_brush(a, w, angles[a.i32(3)], true, 4);
}
template<bool w> Va line_brush_at(Args& a) { return line_brush(a, w, a.real(3), a.flag(4), 5); }

Va path_brush(Args& a, unsigned out, const Path& path, int wrap) {
    require(path.points.size() >= 2, OutOfMemory);
    auto b = make(Brush::PathGradient, wrap);
    b->path = path;
    double x = 0, y = 0;
    for (const auto p : path.points) { x += p.x; y += p.y; }
    b->center = {float(x / double(path.points.size())), float(y / double(path.points.size()))};
    b->surround = {0xffffffffu};
    b->back = 0xff000000u;
    return a.put_new(out, b);
}
template<bool w> Va path_brush_of_points(Args& a) {
    a.need({0, 3});
    Path path;
    const auto list = a.points(0, a.i32(1), w);
    require(list.size() >= 2, OutOfMemory);
    path.start(list[0]);
    for (std::size_t i = 1; i < list.size(); ++i) path.line(list[i]);
    path.close();
    return path_brush(a, 3, path, a.i32(2));
}

Va get_surround(Args& a) {
    const auto b = brush<Brush::PathGradient>(a);
    a.need({1, 2});
    const auto count = b->path.points.size();
    require(a.m.read<int>(a.at(2)) >= int(count));
    std::vector<Word> all(count);
    for (std::size_t i = 0; i < count; ++i) all[i] = b->surround[std::min(i, b->surround.size() - 1)];
    a.put_list(a.at(1), std::span<const Word>(all));
    const bool same = std::ranges::all_of(all, [&](Word v) { return v == all[0]; });
    return a.put(2, same ? 1 : int(count));
}
Va set_surround(Args& a) {
    const auto b = brush<Brush::PathGradient>(a);
    a.need({1, 2});
    const int count = a.m.read<int>(a.at(2));
    require(count > 0 && std::size_t(count) <= b->path.points.size());
    b->surround = a.list<Word>(a.at(1), std::size_t(count));
    return Ok;
}

Va texture(Args& a, unsigned out, std::optional<RectF> part, int wrap, const Attributes* attributes) {
    a.need({out});
    const auto image = a.object<Image>(0);
    require(wrap >= 0 && wrap <= 4);
    RectI r{0, 0, image->width, image->height};
    if (part) {
        r = {int(std::lround(part->x)), int(std::lround(part->y)), int(std::lround(part->w)), int(std::lround(part->h))};
        require(r.w > 0 && r.h > 0 && r.x >= 0 && r.y >= 0 && r.w <= image->width - r.x && r.h <= image->height - r.y, OutOfMemory);
    }
    auto b = make(Brush::Texture, wrap);
    const auto* adjust = attributes ? &attributes->of(2) : nullptr;
    const bool change = adjust && adjust->active();
    b->image = image->copy(r, change ? format_32argb : image->format);
    if (change) {
        std::vector<Word> row(std::size_t(r.w));
        for (int y = 0; y < r.h; ++y) {
            b->image->read(0, y, row);
            for (auto& v : row) v = (*adjust)(v);
            b->image->write(0, y, row);
        }
    }
    return a.put_new(out, b);
}
template<bool w> Va texture_part(Args& a) { return texture(a, 6, a.rect(2, w), a.i32(1), nullptr); }
template<bool w> Va texture_adjusted(Args& a) {
    const auto attributes = a.maybe<Attributes>(1);
    return texture(a, 6, a.rect(2, w), attributes ? attributes->wrap : int(Tile), attributes.get());
}

#define TRANSFORMS(kind, owner) \
    {"GdipGet" kind "Transform", get_transform<owner>}, {"GdipSet" kind "Transform", set_transform<owner>}, \
    {"GdipReset" kind "Transform", reset_transform<owner>}, {"GdipMultiply" kind "Transform", multiply_transform<owner>}, \
    {"GdipTranslate" kind "Transform", translate_transform<owner>}, {"GdipScale" kind "Transform", scale_transform<owner>}, \
    {"GdipRotate" kind "Transform", rotate_transform<owner>}
#define BLENDS(kind, type) \
    {"GdipGet" kind "BlendCount", blend_count<type>}, {"GdipGet" kind "Blend", get_blend<type>}, {"GdipSet" kind "Blend", set_blend<type>}, \
    {"GdipGet" kind "PresetBlendCount", preset_count<type>}, {"GdipGet" kind "PresetBlend", get_preset<type>}, \
    {"GdipSet" kind "PresetBlend", set_preset<type>}, {"GdipSet" kind "SigmaBlend", sigma_blend<type>}, \
    {"GdipSet" kind "LinearBlend", linear_blend<type>}, {"GdipGet" kind "GammaCorrection", get_gamma<type>}, \
    {"GdipSet" kind "GammaCorrection", set_gamma<type>}, {"GdipGet" kind "WrapMode", get_wrap<type>}, {"GdipSet" kind "WrapMode", set_wrap<type>}

constexpr Entry brushes[]{
    {"GdipCloneBrush", [](Args& a) -> Va { return a.put_new(1, std::make_shared<Brush>(*a.object<Brush>(0))); }},
    {"GdipDeleteBrush", [](Args& a) -> Va { a.object<Brush>(0); a.e.objects.erase(a.at(0)); return Ok; }},
    {"GdipGetBrushType", [](Args& a) -> Va { return a.put<Word>(1, a.object<Brush>(0)->kind); }},
    {"GdipCreateSolidFill", [](Args& a) -> Va {
        auto b = make(Brush::Solid, Tile);
        b->color = a.word(0);
        return a.put_new(1, b);
    }},
    {"GdipSetSolidFillColor", [](Args& a) -> Va { brush<Brush::Solid>(a)->color = a.word(1); return Ok; }},
    {"GdipGetSolidFillColor", [](Args& a) -> Va { return a.put(1, brush<Brush::Solid>(a)->color); }},
    {"GdipCreateHatchBrush", [](Args& a) -> Va {
        a.need({3});
        require(a.i32(0) >= 0 && a.i32(0) < hatch_styles);
        auto b = make(Brush::Hatch, Tile);
        b->hatch = a.i32(0);
        b->color = a.word(1);
        b->back = a.word(2);
        return a.put_new(3, b);
    }},
    {"GdipGetHatchStyle", [](Args& a) -> Va { return a.put(1, brush<Brush::Hatch>(a)->hatch); }},
    {"GdipGetHatchForegroundColor", [](Args& a) -> Va { return a.put(1, brush<Brush::Hatch>(a)->color); }},
    {"GdipGetHatchBackgroundColor", [](Args& a) -> Va { return a.put(1, brush<Brush::Hatch>(a)->back); }},

    {"GdipCreateLineBrush", line_brush<false>}, {"GdipCreateLineBrushI", line_brush<true>},
    {"GdipCreateLineBrushFromRect", line_brush_in<false>}, {"GdipCreateLineBrushFromRectI", line_brush_in<true>},
    {"GdipCreateLineBrushFromRectWithAngle", line_brush_at<false>}, {"GdipCreateLineBrushFromRectWithAngleI", line_brush_at<true>},
    {"GdipSetLineColors", [](Args& a) -> Va { const auto b = brush<Brush::Linear>(a); b->color = a.word(1); b->back = a.word(2); return Ok; }},
    {"GdipGetLineColors", [](Args& a) -> Va { const auto b = brush<Brush::Linear>(a); return a.put(1, std::array<Word, 2>{b->color, b->back}); }},
    {"GdipGetLineRect", [](Args& a) -> Va { return a.put_rect(1, brush<Brush::Linear>(a)->area, false); }},
    {"GdipGetLineRectI", [](Args& a) -> Va { return a.put_rect(1, brush<Brush::Linear>(a)->area, true); }},
    BLENDS("Line", Brush::Linear), TRANSFORMS("Line", OfBrush<Brush::Linear>),

    {"GdipCreatePathGradient", path_brush_of_points<false>}, {"GdipCreatePathGradientI", path_brush_of_points<true>},
    {"GdipCreatePathGradientFromPath", [](Args& a) -> Va { a.need({1}); return path_brush(a, 1, *a.object<Path>(0), Clamp); }},
    {"GdipGetPathGradientCenterColor", [](Args& a) -> Va { return a.put(1, brush<Brush::PathGradient>(a)->back); }},
    {"GdipSetPathGradientCenterColor", [](Args& a) -> Va { brush<Brush::PathGradient>(a)->back = a.word(1); return Ok; }},
    {"GdipGetPathGradientSurroundColorsWithCount", get_surround}, {"GdipSetPathGradientSurroundColorsWithCount", set_surround},
    {"GdipGetPathGradientSurroundColorCount", [](Args& a) -> Va { return a.put(1, int(brush<Brush::PathGradient>(a)->path.points.size())); }},
    {"GdipGetPathGradientPointCount", [](Args& a) -> Va { return a.put(1, int(brush<Brush::PathGradient>(a)->path.points.size())); }},
    {"GdipGetPathGradientPath", [](Args&) -> Va { return NotImplemented; }}, // Windows has never had these two
    {"GdipSetPathGradientPath", [](Args&) -> Va { return NotImplemented; }},
    {"GdipGetPathGradientCenterPoint", [](Args& a) -> Va { return a.put(1, brush<Brush::PathGradient>(a)->center); }},
    {"GdipGetPathGradientCenterPointI", [](Args& a) -> Va {
        const auto p = brush<Brush::PathGradient>(a)->center;
        return a.put(1, PointI{int(std::lround(p.x)), int(std::lround(p.y))});
    }},
    {"GdipSetPathGradientCenterPoint", [](Args& a) -> Va { const auto b = brush<Brush::PathGradient>(a); b->center = a.points(1, 1, false)[0]; return Ok; }},
    {"GdipSetPathGradientCenterPointI", [](Args& a) -> Va { const auto b = brush<Brush::PathGradient>(a); b->center = a.points(1, 1, true)[0]; return Ok; }},
    {"GdipGetPathGradientRect", [](Args& a) -> Va { return a.put_rect(1, brush<Brush::PathGradient>(a)->path.bounds(CGAffineTransformIdentity), false); }},
    {"GdipGetPathGradientRectI", [](Args& a) -> Va { return a.put_rect(1, brush<Brush::PathGradient>(a)->path.bounds(CGAffineTransformIdentity), true); }},
    {"GdipGetPathGradientFocusScales", [](Args& a) -> Va {
        const auto b = brush<Brush::PathGradient>(a);
        a.need({1, 2});
        a.put(1, b->focus.x);
        return a.put(2, b->focus.y);
    }},
    {"GdipSetPathGradientFocusScales", [](Args& a) -> Va { brush<Brush::PathGradient>(a)->focus = a.point(1, false); return Ok; }},
    BLENDS("PathGradient", Brush::PathGradient), TRANSFORMS("PathGradient", OfBrush<Brush::PathGradient>),

    {"GdipCreateTexture", [](Args& a) -> Va { return texture(a, 2, {}, a.i32(1), nullptr); }},
    {"GdipCreateTexture2", texture_part<false>}, {"GdipCreateTexture2I", texture_part<true>},
    {"GdipCreateTextureIA", texture_adjusted<false>}, {"GdipCreateTextureIAI", texture_adjusted<true>},
    {"GdipGetTextureImage", [](Args& a) -> Va { return a.put_new(1, brush<Brush::Texture>(a)->image->clone()); }},
    {"GdipGetTextureWrapMode", get_wrap<Brush::Texture>}, {"GdipSetTextureWrapMode", set_wrap<Brush::Texture>},
    TRANSFORMS("Texture", OfBrush<Brush::Texture>),
};

// -------------------------------------------------------------------- pens

bool plain_cap(int cap) { return cap >= 0 && cap <= 3; }
void set_cap(Pen& pen, bool end, int cap) {
    (end ? pen.end : pen.start) = cap;
    (end ? pen.end_cap : pen.start_cap).reset();
}

std::shared_ptr<Pen> new_pen(Args& a) {
    require(a.word(2) <= 6 && a.word(2) != 1);
    auto pen = std::make_shared<Pen>();
    pen->width = a.real(1);
    pen->unit = a.word(2);
    return pen;
}

template<class T, T Pen::* member> Va get_pen(Args& a) { return a.put(1, (*a.object<Pen>(0)).*member); }
template<int Pen::* member> Va set_pen(Args& a) { (*a.object<Pen>(0)).*member = a.i32(1); return Ok; }

template<bool end> Va get_custom(Args& a) {
    const auto pen = a.object<Pen>(0);
    a.need({1});
    const auto& cap = end ? pen->end_cap : pen->start_cap;
    if (!cap) return a.put<Va>(1, 0);
    return a.put_new(1, std::make_shared<Cap>(*cap));
}
template<bool end> Va set_custom(Args& a) {
    const auto pen = a.object<Pen>(0);
    const auto cap = a.object<Cap>(1);
    set_cap(*pen, end, 0xff);
    (end ? pen->end_cap : pen->start_cap) = std::make_shared<Cap>(*cap);
    return Ok;
}

constexpr Entry pens[]{
    {"GdipCreatePen1", [](Args& a) -> Va {
        a.need({3});
        auto pen = new_pen(a);
        pen->brush.color = a.word(0);
        return a.put_new(3, pen);
    }},
    {"GdipCreatePen2", [](Args& a) -> Va {
        a.need({3});
        const auto b = a.object<Brush>(0);
        auto pen = new_pen(a);
        pen->brush = *b;
        return a.put_new(3, pen);
    }},
    {"GdipClonePen", [](Args& a) -> Va { return a.put_new(1, std::make_shared<Pen>(*a.object<Pen>(0))); }},
    {"GdipDeletePen", [](Args& a) -> Va { a.object<Pen>(0); a.e.objects.erase(a.at(0)); return Ok; }},
    {"GdipSetPenWidth", [](Args& a) -> Va { a.object<Pen>(0)->width = a.real(1); return Ok; }},
    {"GdipGetPenWidth", get_pen<float, &Pen::width>},
    {"GdipSetPenUnit", [](Args& a) -> Va { const auto p = a.object<Pen>(0); require(a.word(1) <= 6 && a.word(1) != 1); p->unit = a.word(1); return Ok; }},
    {"GdipGetPenUnit", get_pen<Word, &Pen::unit>},
    {"GdipSetPenColor", [](Args& a) -> Va {
        const auto pen = a.object<Pen>(0);
        pen->brush = Brush();
        pen->brush.color = a.word(1);
        return Ok;
    }},
    {"GdipGetPenColor", [](Args& a) -> Va {
        const auto pen = a.object<Pen>(0);
        a.need({1});
        require(pen->brush.kind == Brush::Solid, NotImplemented);
        return a.put(1, pen->brush.color);
    }},
    {"GdipSetPenBrushFill", [](Args& a) -> Va { const auto pen = a.object<Pen>(0); pen->brush = *a.object<Brush>(1); return Ok; }},
    {"GdipGetPenBrushFill", [](Args& a) -> Va { return a.put_new(1, std::make_shared<Brush>(a.object<Pen>(0)->brush)); }},
    {"GdipGetPenFillType", [](Args& a) -> Va { return a.put<Word>(1, a.object<Pen>(0)->brush.kind); }},
    {"GdipSetPenStartCap", [](Args& a) -> Va { set_cap(*a.object<Pen>(0), false, a.i32(1)); return Ok; }},
    {"GdipSetPenEndCap", [](Args& a) -> Va { set_cap(*a.object<Pen>(0), true, a.i32(1)); return Ok; }},
    {"GdipGetPenStartCap", get_pen<int, &Pen::start>}, {"GdipGetPenEndCap", get_pen<int, &Pen::end>},
    {"GdipSetPenDashCap197819", set_pen<&Pen::dash_cap>}, {"GdipGetPenDashCap197819", get_pen<int, &Pen::dash_cap>},
    {"GdipSetPenLineCap197819", [](Args& a) -> Va {
        const auto pen = a.object<Pen>(0);
        set_cap(*pen, false, a.i32(1));
        set_cap(*pen, true, a.i32(2));
        pen->dash_cap = a.i32(3);
        return Ok;
    }},
    {"GdipSetPenCustomStartCap", set_custom<false>}, {"GdipGetPenCustomStartCap", get_custom<false>},
    {"GdipSetPenCustomEndCap", set_custom<true>}, {"GdipGetPenCustomEndCap", get_custom<true>},
    {"GdipSetPenLineJoin", set_pen<&Pen::join>}, {"GdipGetPenLineJoin", get_pen<int, &Pen::join>},
    {"GdipSetPenMode", set_pen<&Pen::mode>}, {"GdipGetPenMode", get_pen<int, &Pen::mode>},
    {"GdipSetPenMiterLimit", [](Args& a) -> Va { a.object<Pen>(0)->miter = std::max(1.f, a.real(1)); return Ok; }},
    {"GdipGetPenMiterLimit", get_pen<float, &Pen::miter>},
    {"GdipSetPenDashStyle", [](Args& a) -> Va {
        const auto pen = a.object<Pen>(0);
        const int style = a.i32(1);
        require(style >= 0 && style <= 5);
        pen->dash = style;
        if (style != 5) pen->pattern.clear();
        else if (pen->pattern.empty()) pen->pattern = {1};
        return Ok;
    }},
    {"GdipGetPenDashStyle", get_pen<int, &Pen::dash>},
    {"GdipSetPenDashOffset", [](Args& a) -> Va { a.object<Pen>(0)->offset = a.real(1); return Ok; }},
    {"GdipGetPenDashOffset", get_pen<float, &Pen::offset>},
    {"GdipGetPenDashCount", [](Args& a) -> Va { return a.put(1, int(a.object<Pen>(0)->pattern.size())); }},
    {"GdipSetPenDashArray", [](Args& a) -> Va {
        const auto pen = a.object<Pen>(0);
        a.need({1});
        require(a.i32(2) > 0);
        auto list = a.list<float>(a.at(1), a.word(2));
        require(std::ranges::all_of(list, [](float v) { return v > 0; }));
        pen->pattern = std::move(list);
        pen->dash = 5;
        return Ok;
    }},
    {"GdipGetPenDashArray", [](Args& a) -> Va {
        const auto pen = a.object<Pen>(0);
        a.need({1});
        require(a.i32(2) >= 0 && std::size_t(a.i32(2)) <= pen->pattern.size());
        a.put_list(a.at(1), std::span<const float>(pen->pattern).first(a.word(2)));
        return Ok;
    }},
    {"GdipGetPenCompoundCount", [](Args& a) -> Va { return a.put(1, int(a.object<Pen>(0)->compound.size())); }},
    {"GdipSetPenCompoundArray", [](Args& a) -> Va {
        const auto pen = a.object<Pen>(0);
        const int count = a.i32(2);
        a.need({1});
        require(count > 0 && count % 2 == 0);
        auto list = a.list<float>(a.at(1), std::size_t(count));
        require(std::ranges::is_sorted(list) && list.front() >= 0 && list.back() <= 1);
        pen->compound = std::move(list);
        return Ok;
    }},
    {"GdipGetPenCompoundArray", [](Args& a) -> Va {
        const auto pen = a.object<Pen>(0);
        a.need({1});
        require(a.i32(2) <= int(pen->compound.size()));
        if (a.i32(2) > 0) a.put_list(a.at(1), std::span<const float>(pen->compound).first(a.word(2)));
        return Ok;
    }},
    TRANSFORMS("Pen", OfPen),

    {"GdipCreateCustomLineCap", [](Args& a) -> Va {
        a.need({4});
        const auto fill = a.maybe<Path>(0), line = a.maybe<Path>(1);
        require(fill || line);
        require(plain_cap(a.i32(2)));
        auto cap = std::make_shared<Cap>();
        if (fill) cap->fill = *fill;
        if (line) cap->stroke = *line;
        cap->base = a.i32(2);
        cap->inset = a.real(3);
        return a.put_new(4, cap);
    }},
    {"GdipCreateAdjustableArrowCap", [](Args& a) -> Va {
        a.need({3});
        auto cap = std::make_shared<Cap>();
        cap->arrow = true;
        cap->height = a.real(0);
        cap->width = a.real(1);
        cap->filled = a.flag(2);
        cap->base = 3;
        cap->shape();
        return a.put_new(3, cap);
    }},
    {"GdipCloneCustomLineCap", [](Args& a) -> Va { return a.put_new(1, std::make_shared<Cap>(*a.object<Cap>(0))); }},
    {"GdipDeleteCustomLineCap", [](Args& a) -> Va { a.object<Cap>(0); a.e.objects.erase(a.at(0)); return Ok; }},
    {"GdipGetCustomLineCapType", [](Args& a) -> Va { return a.put_flag(1, a.object<Cap>(0)->arrow); }},
    {"GdipSetCustomLineCapStrokeCaps", [](Args& a) -> Va {
        const auto cap = a.object<Cap>(0);
        require(plain_cap(a.i32(1)) && plain_cap(a.i32(2)));
        cap->start = a.i32(1);
        cap->end = a.i32(2);
        return Ok;
    }},
    {"GdipGetCustomLineCapStrokeCaps", [](Args& a) -> Va {
        const auto cap = a.object<Cap>(0);
        a.need({1, 2});
        a.put(1, cap->start);
        return a.put(2, cap->end);
    }},
    {"GdipSetCustomLineCapStrokeJoin", [](Args& a) -> Va { a.object<Cap>(0)->join = a.i32(1); return Ok; }},
    {"GdipGetCustomLineCapStrokeJoin", [](Args& a) -> Va { return a.put(1, a.object<Cap>(0)->join); }},
    {"GdipSetCustomLineCapBaseCap", [](Args& a) -> Va { const auto cap = a.object<Cap>(0); require(plain_cap(a.i32(1))); cap->base = a.i32(1); return Ok; }},
    {"GdipGetCustomLineCapBaseCap", [](Args& a) -> Va { return a.put(1, a.object<Cap>(0)->base); }},
    {"GdipSetCustomLineCapBaseInset", [](Args& a) -> Va { a.object<Cap>(0)->inset = a.real(1); return Ok; }},
    {"GdipGetCustomLineCapBaseInset", [](Args& a) -> Va { return a.put(1, a.object<Cap>(0)->inset); }},
    {"GdipSetCustomLineCapWidthScale", [](Args& a) -> Va { a.object<Cap>(0)->scale = a.real(1); return Ok; }},
    {"GdipGetCustomLineCapWidthScale", [](Args& a) -> Va { return a.put(1, a.object<Cap>(0)->scale); }},
#define ARROW(name, member) \
    {"GdipSetAdjustableArrowCap" name, [](Args& a) -> Va { \
        const auto cap = a.object<Cap>(0); require(cap->arrow); cap->member = a.real(1); cap->shape(); return Ok; }}, \
    {"GdipGetAdjustableArrowCap" name, [](Args& a) -> Va { \
        const auto cap = a.object<Cap>(0); require(cap->arrow); return a.put(1, cap->member); }}
    ARROW("Height", height), ARROW("Width", width), ARROW("MiddleInset", middle),
#undef ARROW
    {"GdipSetAdjustableArrowCapFillState", [](Args& a) -> Va {
        const auto cap = a.object<Cap>(0);
        require(cap->arrow);
        cap->filled = a.flag(1);
        cap->shape();
        return Ok;
    }},
    {"GdipGetAdjustableArrowCapFillState", [](Args& a) -> Va { const auto cap = a.object<Cap>(0); require(cap->arrow); return a.put_flag(1, cap->filled); }},
};
#undef TRANSFORMS
#undef BLENDS

} // namespace

std::span<const Entry> brush_calls() { return brushes; }
std::span<const Entry> pen_calls() { return pens; }

} // namespace transmute::win64::gdip
