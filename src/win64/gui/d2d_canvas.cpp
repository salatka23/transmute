#include "win64/gui/d2d_core.hpp"

#include <algorithm>

namespace transmute::win64::d2d {
namespace {

using Context = std::unique_ptr<std::remove_pointer_t<CGContextRef>, decltype(&CGContextRelease)>;

Word byte(double v) { return Word(std::clamp(v + .5, 0., 255.)); }

// Whole pixels inside a box: all that it touches, or for aliased drawing
// those with their centers in it.
Rect pixels_of(const Box& b, bool aliased, Rect clip) {
    if (clip.empty() || !(b.left < clip.right && b.top < clip.bottom && b.right > clip.left && b.bottom > clip.top)) return {};
    // Clamp before integer conversion, including very distant transforms.
    const auto start = [&](double v) { return int(aliased ? std::ceil(v - .5) : std::floor(v)); };
    const auto end = [&](double v) { return int(std::ceil(aliased ? v - .5 : v)); };
    return cut({start(std::max(b.left, double(clip.left))), start(std::max(b.top, double(clip.top))),
                end(std::min(b.right, double(clip.right))), end(std::min(b.bottom, double(clip.bottom)))}, clip);
}

double share(double a, double b, int cell) { return std::max(0., std::min(b, cell + 1.) - std::max(a, double(cell))); }

int extended(int i, int size, Word mode) {
    if (i >= 0 && i < size) return i;
    if (mode == 0) return i < 0 ? 0 : size - 1;
    if (mode == 1) return (i %= size) < 0 ? i + size : i;
    if ((i %= 2 * size) < 0) i += 2 * size;
    return i < size ? i : 2 * size - 1 - i;
}

// Saturating, as a program's pixels may exceed their alpha.
Word added(Word a, Word b) {
    const auto two = [](Word x, Word y) {
        const Word sum = x + y;
        return (sum | ((sum >> 8) & 0x010001u) * 255) & 0xff00ffu;
    };
    return two(a & 0xff00ffu, b & 0xff00ffu) | two((a >> 8) & 0xff00ffu, (b >> 8) & 0xff00ffu) << 8;
}
Word mixed(Word a, Word b, Word weight) { return scaled(a, 255 - weight) + scaled(b, weight); }

} // namespace

Word premultiply(Color c, double opacity) {
    const double a = std::clamp<double>(c.a, 0, 1) * opacity;
    const auto channel = [&](float v) { return byte(255 * std::clamp<double>(v, 0, 1) * a); };
    return channel(c.r) | channel(c.g) << 8 | channel(c.b) << 16 | byte(255 * a) << 24;
}

std::unique_ptr<Shader> solid(Word value) {
    auto s = std::make_unique<Shader>();
    s->solid = value;
    return s;
}

void Texture::row(int x, int y, std::span<Word> out) const {
    const int w = limit.right - limit.left, h = limit.bottom - limit.top;
    if (w <= 0 || h <= 0) { std::ranges::fill(out, 0); return; }
    const auto texel = [&](int i, int j) {
        const auto v = source->data[std::size_t(limit.top + extended(j, h, extend_y)) * std::size_t(source->width) + std::size_t(limit.left + extended(i, w, extend_x))];
        return opaque ? v | 0xff000000u : v;
    };
    // Whole steps and offsets need no filter.
    const bool filter = smooth && !(map.b == 0 && map.c == 0 && std::abs(map.a) == 1 && std::abs(map.d) == 1 &&
                                    map.tx == std::floor(map.tx) && map.ty == std::floor(map.ty));
    for (std::size_t n = 0; n < out.size(); ++n) {
        const double px = x + double(n) + .5, py = y + .5;
        double u = px * map.a + py * map.c + map.tx - limit.left, v = px * map.b + py * map.d + map.ty - limit.top;
        u = std::clamp(u, -1e9, 1e9);
        v = std::clamp(v, -1e9, 1e9);
        Word value;
        if (filter) {
            u -= .5;
            v -= .5;
            const int i = int(std::floor(u)), j = int(std::floor(v));
            const Word fx = byte((u - i) * 255), fy = byte((v - j) * 255);
            value = mixed(mixed(texel(i, j), texel(i + 1, j), fx), mixed(texel(i, j + 1), texel(i + 1, j + 1), fx), fy);
        } else value = texel(int(std::floor(u)), int(std::floor(v)));
        out[n] = opacity == 255 ? value : scaled(value, opacity);
    }
}

// ---- Coverage

void Mask::fill() {
    if (cover.empty() && !area.empty()) cover.assign(std::size_t(area.right - area.left) * std::size_t(area.bottom - area.top), 255);
}

Box bounding(const Affine& m, Bounds b) {
    // Unbounded areas, as of a layer, stay far away instead of becoming NaN.
    const auto near = [](float v) { return std::isnan(v) ? 0. : std::clamp<double>(v, -1e8, 1e8); };
    Box out{1e300, 1e300, -1e300, -1e300};
    for (const auto x : {b.left, b.right}) for (const auto y : {b.top, b.bottom}) {
        const auto p = CGPointApplyAffineTransform(CGPointMake(near(x), near(y)), m);
        out = {std::min(out.left, p.x), std::min(out.top, p.y), std::max(out.right, p.x), std::max(out.bottom, p.y)};
    }
    return out;
}

Mask mask(const Box& box, bool aliased, Rect clip) {
    Mask out{pixels_of(box, aliased, clip), {}};
    const auto r = out.area;
    if (aliased || r.empty() || (box.left <= r.left && box.top <= r.top && box.right >= r.right && box.bottom >= r.bottom)) return out;
    out.fill();
    for (int y = r.top; y < r.bottom; ++y) {
        const auto high = share(box.top, box.bottom, y);
        auto* row = out.row(y);
        const auto set = [&](int x) { row[x - r.left] = std::uint8_t(byte(255 * high * share(box.left, box.right, x))); };
        if (high < 1) for (int x = r.left; x < r.right; ++x) set(x);
        else { set(r.left); set(r.right - 1); }
    }
    return out;
}

Mask mask(CGPathRef path, bool winding, bool aliased, Rect clip) {
    const auto b = CGPathGetPathBoundingBox(path);
    if (CGRectIsNull(b)) return {};
    Mask out{pixels_of({CGRectGetMinX(b), CGRectGetMinY(b), CGRectGetMaxX(b), CGRectGetMaxY(b)}, false, clip), {}};
    const auto r = out.area;
    if (r.empty()) return out;
    out.fill();
    std::ranges::fill(out.cover, 0);
    const int w = r.right - r.left, h = r.bottom - r.top;
    if (!aliased) {
        const Context mask(CGBitmapContextCreate(out.cover.data(), std::size_t(w), std::size_t(h), 8, std::size_t(w), nullptr, kCGImageAlphaOnly),
                           CGContextRelease);
        require(mask != nullptr, no_memory);
        CGContextTranslateCTM(mask.get(), -r.left, r.bottom);
        CGContextScaleCTM(mask.get(), 1, -1);
        CGContextAddPath(mask.get(), path);
        if (winding) CGContextFillPath(mask.get());
        else CGContextEOFillPath(mask.get());
        CGContextFlush(mask.get());
        return out;
    }
    // The system's own aliased drawing includes partially covered pixels;
    // Direct2D samples the pixel center instead.
    struct Crossing { double x; int way; };
    std::vector<std::vector<Crossing>> rows(static_cast<std::size_t>(h));
    struct Walk {
        std::vector<std::vector<Crossing>>& rows;
        int top;
        CGPoint start{}, at{};
        void line(CGPoint to) {
            auto a = at, b = to;
            at = to;
            if (a.y == b.y) return;
            const int way = a.y < b.y ? 1 : -1;
            if (way < 0) std::swap(a, b);
            const double limit = double(rows.size()) + top;
            for (int y = int(std::ceil(std::clamp(a.y - .5, double(top), limit))); y < limit && y + .5 < b.y; ++y)
                rows[std::size_t(y - top)].push_back({a.x + (b.x - a.x) * (y + .5 - a.y) / (b.y - a.y), way});
        }
        void curve(CGPoint b, CGPoint c, CGPoint d) {
            const auto a = at;
            const double size = std::hypot(b.x - a.x, b.y - a.y) + std::hypot(c.x - b.x, c.y - b.y) + std::hypot(d.x - c.x, d.y - c.y);
            const int steps = int(std::clamp(std::sqrt(size) * 3, 4., 400.));
            for (int i = 1; i <= steps; ++i) {
                const double t = double(i) / steps, s = 1 - t, p = s * s * s, q = 3 * s * s * t, u = 3 * s * t * t, v = t * t * t;
                line(i == steps ? d : CGPointMake(p * a.x + q * b.x + u * c.x + v * d.x, p * a.y + q * b.y + u * c.y + v * d.y));
            }
        }
    } walk{rows, r.top};
    CGPathApply(path, &walk, [](void* info, const CGPathElement* e) {
        auto& w = *static_cast<Walk*>(info);
        const auto* p = e->points;
        switch (e->type) {
        case kCGPathElementMoveToPoint: w.line(w.start); w.start = w.at = p[0]; break;
        case kCGPathElementAddLineToPoint: w.line(p[0]); break;
        case kCGPathElementAddQuadCurveToPoint: {
            const auto a = w.at;
            w.curve(CGPointMake(a.x + (p[0].x - a.x) * 2 / 3, a.y + (p[0].y - a.y) * 2 / 3),
                    CGPointMake(p[1].x + (p[0].x - p[1].x) * 2 / 3, p[1].y + (p[0].y - p[1].y) * 2 / 3), p[1]);
            break;
        }
        case kCGPathElementAddCurveToPoint: w.curve(p[0], p[1], p[2]); break;
        case kCGPathElementCloseSubpath: w.line(w.start); break;
        }
    });
    walk.line(walk.start);
    for (int y = r.top; y < r.bottom; ++y) {
        auto& list = rows[std::size_t(y - r.top)];
        std::ranges::sort(list, {}, &Crossing::x);
        int count{};
        for (std::size_t i = 0; i + 1 < list.size(); ++i) {
            count += winding ? list[i].way : 1;
            if (winding ? !count : !(count & 1)) continue;
            const auto edge = [&](double x) { return int(std::ceil(std::clamp(x, double(r.left), double(r.right)) - .5)); };
            const int from = std::max(edge(list[i].x), r.left), to = std::min(edge(list[i + 1].x), r.right);
            if (from < to) std::fill(out.row(y) + (from - r.left), out.row(y) + (to - r.left), std::uint8_t(255));
        }
    }
    return out;
}

void multiply(Mask& mask, const Shader& by) {
    if (mask.empty() || (by.solid && *by.solid >> 24 == 255)) return;
    mask.fill();
    std::vector<Word> line(std::size_t(mask.area.right - mask.area.left), by.solid.value_or(0));
    for (int y = mask.area.top; y < mask.area.bottom; ++y) {
        if (!by.solid) by.row(mask.area.left, y, line);
        auto* row = mask.row(y);
        for (std::size_t i = 0; i < line.size(); ++i) row[i] = std::uint8_t(scaled(row[i], line[i] >> 24));
    }
}

// ---- Canvas

Word* Canvas::at(int x, int y) {
    for (auto it = levels_.rbegin(); it != levels_.rend(); ++it)
        if (it->own) return it->own->data.data() + std::size_t(y - it->plane.top) * std::size_t(it->own->width) + (x - it->plane.left);
    return base->data.data() + std::size_t(y) * std::size_t(base->width) + x;
}

void Canvas::touch(Rect r) {
    if (r.empty()) return;
    if (changed.empty()) changed = r;
    else changed = {std::min(changed.left, r.left), std::min(changed.top, r.top), std::max(changed.right, r.right), std::max(changed.bottom, r.bottom)};
}

void Canvas::push(const Box& box, bool aliased) {
    require(levels_.size() < 1024, no_memory);
    auto m = mask(box, aliased, clip());
    Level level{m.area, false, {}, {}, {}, {}};
    // Save fractional borders once. Compositing each primitive against the
    // clip would over-darken overlapping draws.
    if (!m.cover.empty())
        for (int y = m.area.top; y < m.area.bottom; ++y)
            for (int x = m.area.left; x < m.area.right; ++x)
                if (const auto v = m.row(y)[x - m.area.left]; v < 255) level.edges.push_back({x, y, *at(x, y), v});
    levels_.push_back(std::move(level));
}

void Canvas::push_layer(Mask m) {
    require(levels_.size() < 1024, no_memory);
    Level level{m.area, true, {}, std::move(m), {}, {}};
    if (!level.area.empty()) {
        level.plane = level.area;
        level.own = std::make_unique<Pixels>(level.area.right - level.area.left, level.area.bottom - level.area.top);
    }
    levels_.push_back(std::move(level));
}

void Canvas::pop(bool layer) {
    require(!levels_.empty(), unbalanced);
    require(levels_.back().layer == layer, pop_mismatch);
    if (!layer) {
        for (const auto& e : levels_.back().edges) {
            auto& pixel = *at(e.x, e.y);
            pixel = mixed(e.prior, pixel, e.cover);
        }
        levels_.pop_back();
        return;
    }
    const auto level = std::move(levels_.back());
    levels_.pop_back();
    if (!level.own) return;
    struct Content final : Shader {
        const Level& level;
        explicit Content(const Level& l) : level(l) {}
        void row(int x, int y, std::span<Word> out) const override {
            const auto from = std::as_const(*level.own).row(y - level.plane.top).subspan(std::size_t(x - level.plane.left), out.size());
            std::ranges::copy(from, out.begin());
        }
    };
    paint(level.mask, Content(level));
}

void Canvas::clear(Word value) {
    const auto r = clip();
    if (r.empty()) return;
    const bool in_layer = std::ranges::any_of(levels_, [](const Level& l) { return l.own != nullptr; });
    if (opaque && !in_layer) value |= 0xff000000u;
    if (!in_layer) touch(r);
    for (int y = r.top; y < r.bottom; ++y) std::fill_n(at(r.left, y), r.right - r.left, value);
}

void Canvas::paint(const Mask& m, const Shader& shader, Word blend) {
    const auto r = cut(m.area, clip());
    if (r.empty() || (shader.solid && !(*shader.solid >> 24) && blend != source_copy)) return;
    const bool in_layer = std::ranges::any_of(levels_, [](const Level& l) { return l.own != nullptr; });
    if (!in_layer) touch(r);
    const auto n = std::size_t(r.right - r.left);
    std::vector<Word> line(shader.solid ? 0 : n);
    for (int y = r.top; y < r.bottom; ++y) {
        auto* to = at(r.left, y);
        const auto* cover = m.row(y);
        if (cover) cover += r.left - m.area.left;
        if (!shader.solid) shader.row(r.left, y, line);
        else if (!cover && (*shader.solid >> 24 == 255 || blend == source_copy) && blend < blend_min) {
            std::fill_n(to, n, *shader.solid);
            continue;
        }
        for (std::size_t i = 0; i < n; ++i) {
            const Word weight = cover ? cover[i] : 255;
            if (!weight) continue;
            Word from = shader.solid ? *shader.solid : line[i];
            if (blend == source_over) {
                if (weight != 255) from = scaled(from, weight);
                const Word rest = 255 - (from >> 24);
                to[i] = rest ? added(from, scaled(to[i], rest)) : from;
                continue;
            }
            const auto each = [&](auto&& f) {
                Word v{};
                for (const int shift : {0, 8, 16, 24}) v |= Word(f((from >> shift) & 255, (to[i] >> shift) & 255)) << shift;
                return v;
            };
            const Word result = blend == source_copy ? from
                              : blend == blend_min ? each([](Word a, Word b) { return std::min(a, b); })
                              : blend == blend_max ? each([](Word a, Word b) { return std::max(a, b); })
                                                   : each([](Word a, Word b) { return std::min(a + b, Word(255)); });
            to[i] = weight == 255 ? result : mixed(to[i], result, weight);
        }
    }
}

} // namespace transmute::win64::d2d
