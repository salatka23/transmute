#include "win64/runtime/core_foundation.hpp"
#include "win64/gui/gdiplus_core.hpp"

#include <algorithm>
#include <numbers>

// Brushes as sources of colour for rows of device pixels.
namespace transmute::win64::gdip {

namespace {

// Eight rows of eight pixels, the top row in the high byte and its left
// pixel in the high bit, in the order of HatchStyle.
constexpr std::uint64_t hatches[hatch_styles]{
    0xff00000000000000, 0x8080808080808080, 0, 0, 0xff80808080808080, 0, // the diagonals are smoothed
    0x8000000008000000, 0x8000080080000800, 0x8800220088002200, 0x8822882288228822, 0xaa44aa11aa44aa11,
    0xaa55aa51aa55aa15, 0xaa55aa55aa55aa55, 0xee55bb55ee55bb55, 0x77dd77dd77dd77dd, 0x77ffddff77ffddff,
    0xeffffeffeffffeff, 0xfffffff7ffffff7f, 0x8844221188442211, 0x1122448811224488, 0xcc663399cc663399,
    0x3366cc993366cc99, 0xc1e070381c0e0783, 0x83070e1c3870e0c1, 0x8888888888888888, 0xff000000ff000000,
    0x5555555555555555, 0xff00ff00ff00ff00, 0xcccccccccccccccc, 0xffff0000ffff0000, 0x0000884422110000,
    0x0000112244880000, 0xf00000000f000000, 0x8080808008080808, 0x8008400210012004, 0xb130031bd8c00c8d,
    0x8142241881422418, 0x001825c0001825c0, 0x0102040818244281, 0xff808080ff080808, 0x8854224588142251,
    0xaa55aa55f0f0f0f0, 0x0010081000800180, 0xaa00800080008000, 0x8000220008002200, 0x038448300c020101,
    0xff66ff99ff66ff99, 0x77898f8f7798f8f8, 0xff888888ff888888, 0x9966669999666699, 0xf0f0f0f00f0f0f0f,
    0x8244281028448201, 0x10387cfe7c381000,
};

// How much of the foreground a hatch shows at a pixel of its cell, of 255.
unsigned hatch_cover(int style, int x, int y) {
    if (style != 2 && style != 3 && style != 5) return hatches[style] >> (63 - (y * 8 + x)) & 1 ? 255 : 0;
    const auto along = [](int d) { d &= 7; return d == 0 ? 234u : d == 1 || d == 7 ? 64u : 0u; };
    return std::max(style != 3 ? along(x - y) : 0u, style != 2 ? along(x + y + 1) : 0u);
}

double fold(double v, bool mirrored) {
    const double whole = std::floor(v), part = v - whole;
    return mirrored && std::fmod(std::abs(whole), 2) == 1 ? 1 - part : part;
}
bool folds_x(int wrap) { return wrap == FlipX || wrap == FlipXY; }
bool folds_y(int wrap) { return wrap == FlipY || wrap == FlipXY; }

std::pair<std::size_t, double> locate(const std::vector<float>& at, double t) {
    const auto next = std::ranges::upper_bound(at, float(t));
    if (next == at.begin()) return {0, 0};
    const auto i = std::size_t(next - at.begin()) - 1;
    if (next == at.end()) return {i, 0};
    const double span = double(at[i + 1]) - at[i];
    return {i, span > 0 ? (t - at[i]) / span : 0};
}

// The sectors of a path gradient: from the centre to each stretch of outline.
struct Fan {
    struct Edge { Point a, b; Word from, to; };
    std::vector<Edge> edges;
    Point center;
    double focus;
    std::size_t last{};

    explicit Fan(const Brush& brush) : center(CGPointMake(brush.center.x, brush.center.y)),
                                       focus(std::clamp((brush.focus.x + brush.focus.y) / 2., 0., 1.)) {
        const auto& p = brush.path;
        const auto color = [&](std::size_t i) {
            return brush.surround.empty() ? 0xffffffffu : brush.surround[std::min(i, brush.surround.size() - 1)];
        };
        const auto at = [&](std::size_t i) { return CGPointMake(p.points[i].x, p.points[i].y); };
        const auto edge = [&](Point a, Point b, Word from, Word to) {
            if (a.x != b.x || a.y != b.y) edges.push_back({a, b, from, to});
        };
        for (const auto [first, stop] : figures(p)) {
            for (std::size_t i = first; i < stop;) {
                if ((p.types[i + 1] & type_mask) == type_bezier && i + 3 <= stop) {
                    const auto a = at(i), b = at(i + 1), c = at(i + 2), d = at(i + 3);
                    constexpr int steps = 24;
                    auto before = a;
                    for (int k = 1; k <= steps; ++k) {
                        const double t = double(k) / steps, s = 1 - t;
                        const double wa = s * s * s, wb = 3 * s * s * t, wc = 3 * s * t * t, wd = t * t * t;
                        const auto now = CGPointMake(a.x * wa + b.x * wb + c.x * wc + d.x * wd, a.y * wa + b.y * wb + c.y * wc + d.y * wd);
                        edge(before, now, mix(color(i), color(i + 3), t - 1. / steps), mix(color(i), color(i + 3), t));
                        before = now;
                    }
                    i += 3;
                } else {
                    edge(at(i), at(i + 1), color(i), color(i + 1));
                    ++i;
                }
            }
            edge(at(stop), at(first), color(stop), color(first));
        }
    }

    // How far from the outline (0) to the centre (1), and the outline's colour.
    std::optional<std::pair<double, Word>> operator()(Point p) {
        const double x = p.x - center.x, y = p.y - center.y;
        for (std::size_t n = 0; n < edges.size(); ++n) {
            const auto i = (last + n) % edges.size();
            const auto& e = edges[i];
            const double ax = e.a.x - center.x, ay = e.a.y - center.y, bx = e.b.x - center.x, by = e.b.y - center.y;
            const double area = ax * by - ay * bx;
            if (std::abs(area) < 1e-12) continue;
            const double u = (x * by - y * bx) / area, v = (ax * y - ay * x) / area;
            constexpr double slack = 1e-9;
            if (u < -slack || v < -slack || u + v > 1 + slack) continue;
            last = i;
            const double t = 1 - (u + v);
            return std::pair{focus < 1 ? std::min(1., t / (1 - focus)) : 1., mix(e.from, e.to, u + v > 0 ? v / (u + v) : 0)};
        }
        return std::nullopt;
    }
};

} // namespace

Tiles::Tiles(const Image& image, int w, Rect area, const Adjustment* adjust)
    : width(image.width), height(image.height), wrap(w), part(area) {
    const std::size_t across = std::size_t(part.right - part.left);
    pixels.resize(across * std::size_t(part.bottom - part.top));
    const bool change = adjust && adjust->active();
    for (int y = part.top; y < part.bottom; ++y) {
        const std::span row(pixels.data() + std::size_t(y - part.top) * across, across);
        image.read(part.left, y, row);
        if (change) {
            // Neighbours are often alike.
            Word before = row.empty() ? 0 : ~row[0], after = 0;
            for (auto& v : row) {
                if (v != before) { before = v; after = (*adjust)(v); }
                v = after;
            }
        }
        for (auto& v : row) v = premultiply(v);
    }
}

Word Tiles::at(long x, long y) const {
    if (x < 0 || y < 0 || x >= width || y >= height) {
        if (wrap == Clamp) return outside;
        const auto turn = [](long v, int size, bool mirrored) {
            long cell = v / size, in = v % size;
            if (in < 0) { in += size; --cell; }
            return mirrored && cell & 1 ? size - 1 - in : in;
        };
        x = turn(x, width, folds_x(wrap));
        y = turn(y, height, folds_y(wrap));
    }
    if (x < part.left || y < part.top || x >= part.right || y >= part.bottom) return outside;
    return pixels[std::size_t(y - part.top) * std::size_t(part.right - part.left) + std::size_t(x - part.left)];
}

Word Tiles::linear(double u, double v) const {
    const double left = std::floor(u), top = std::floor(v);
    const long i = long(left), j = long(top);
    const unsigned fx = unsigned((u - left) * 256), fy = unsigned((v - top) * 256);
    if (!fx && !fy) return at(i, j);
    const Word four[4]{at(i, j), at(i + 1, j), at(i, j + 1), at(i + 1, j + 1)};
    const unsigned share[4]{(256 - fx) * (256 - fy), fx * (256 - fy), (256 - fx) * fy, fx * fy};
    Word sum = 0;
    for (unsigned shift = 0; shift < 32; shift += 8) {
        unsigned total = 32768;
        for (int k = 0; k < 4; ++k) total += (four[k] >> shift & 255) * share[k];
        sum |= (total >> 16) << shift;
    }
    return sum;
}

Word Tiles::cubic(double u, double v) const {
    const double left = std::floor(u), top = std::floor(v);
    const long i = long(left), j = long(top);
    const auto weights = [](double t, double (&w)[4]) { // Catmull-Rom
        w[0] = ((-.5 * t + 1) * t - .5) * t;
        w[1] = (1.5 * t - 2.5) * t * t + 1;
        w[2] = ((-1.5 * t + 2) * t + .5) * t;
        w[3] = (.5 * t - .5) * t * t;
    };
    double wx[4], wy[4], sum[4]{};
    weights(u - left, wx);
    weights(v - top, wy);
    for (int y = 0; y < 4; ++y) for (int x = 0; x < 4; ++x) {
        const double share = wx[x] * wy[y];
        if (!share) continue;
        const Word p = at(i + x - 1, j + y - 1);
        for (int k = 0; k < 4; ++k) sum[k] += (p >> (k * 8) & 255) * share;
    }
    const Word a = Word(std::clamp(std::lround(sum[3]), 0l, 255l));
    Word out = a << 24;
    for (int k = 0; k < 3; ++k) out |= Word(std::clamp(std::lround(sum[k]), 0l, long(a))) << (k * 8);
    return out;
}

void Tiles::shrink(int w, int h) {
    if (part.left || part.top || part.right != width || part.bottom != height) return;
    using Four = std::array<float, 4>;
    // One axis at a time, each new pixel the average of the span it covers.
    const auto pass = [](const std::vector<Four>& in, int from, int to, int lines, std::size_t step, std::size_t line_step,
                         std::size_t out_step, std::size_t out_line) {
        std::vector<Four> out(std::size_t(to) * std::size_t(lines));
        const double ratio = double(from) / to;
        for (int i = 0; i < to; ++i) {
            const double a = i * ratio, b = std::min<double>(from, a + ratio);
            for (int k = int(a); k < from && k < b; ++k) {
                const float share = float((std::min(b, k + 1.) - std::max(a, double(k))) / ratio);
                for (int l = 0; l < lines; ++l) {
                    const auto& s = in[std::size_t(k) * step + std::size_t(l) * line_step];
                    auto& d = out[std::size_t(i) * out_step + std::size_t(l) * out_line];
                    for (int c = 0; c < 4; ++c) d[std::size_t(c)] += s[std::size_t(c)] * share;
                }
            }
        }
        return out;
    };
    std::vector<Four> now(pixels.size());
    for (std::size_t i = 0; i < pixels.size(); ++i)
        for (unsigned c = 0; c < 4; ++c) now[i][c] = float(pixels[i] >> (c * 8) & 255);
    if (w < width) { now = pass(now, width, w, height, 1, std::size_t(width), 1, std::size_t(w)); width = w; }
    if (h < height) { now = pass(now, height, h, width, std::size_t(width), 1, std::size_t(width), 1); height = h; }
    part = {0, 0, width, height};
    pixels.resize(now.size());
    for (std::size_t i = 0; i < now.size(); ++i) {
        Word v = 0;
        for (unsigned c = 0; c < 4; ++c) v |= Word(std::clamp(std::lround(now[i][c]), 0l, 255l)) << (c * 8);
        pixels[i] = v;
    }
}

double Gradient::factor(double t) const {
    if (factors.size() < 2) return t;
    const auto [i, part] = locate(positions, t);
    return part > 0 ? factors[i] + (double(factors[i + 1]) - factors[i]) * part : factors[i];
}

Word Gradient::operator()(double t, Word from, Word to) const {
    if (colors.empty()) return mix(from, to, factor(t), gamma);
    const auto [i, part] = locate(color_positions, t);
    return part > 0 ? mix(colors[i], colors[i + 1], part, gamma) : colors[i];
}

void set_line(Brush& brush, RectF r, double angle, bool scalable) {
    const double turn = angle * std::numbers::pi / 180;
    double x = std::cos(turn), y = std::sin(turn);
    if (scalable) {
        // The middle colour runs from corner to corner of a rectangle at 45 degrees.
        x *= std::abs(r.h);
        y *= std::abs(r.w);
        const double length = std::hypot(x, y);
        x /= length;
        y /= length;
    }
    const auto clean = [](double v) { return std::abs(v) < 1e-7 ? 0 : v; };
    x = clean(x);
    y = clean(y);
    const double along = std::abs(r.w * x) + std::abs(r.h * y), across = std::abs(r.w * y) + std::abs(r.h * x);
    const double w = std::abs(r.w), h = std::abs(r.h), cx = r.x + r.w / 2., cy = r.y + r.h / 2.;
    auto& m = brush.transform;
    m = CGAffineTransformMake(x * along / w, y * along / w, -y * across / h, x * across / h, 0, 0);
    m.tx = cx - cx * m.a - cy * m.c;
    m.ty = cy - cx * m.b - cy * m.d;
    brush.area = r;
}

void set_line(Brush& brush, PointF from, PointF to) {
    const double dx = double(to.x) - from.x, dy = double(to.y) - from.y, length = std::hypot(dx, dy);
    RectF r{std::min(from.x, to.x), std::min(from.y, to.y), std::abs(float(dx)), std::abs(float(dy))};
    if (!r.h) { r.h = r.w; r.y -= r.h / 2; }
    else if (!r.w) { r.w = r.h; r.x -= r.w / 2; }
    const double across = std::abs(r.w * dy / length) + std::abs(r.h * dx / length);
    const double cx = r.x + r.w / 2., cy = r.y + r.h / 2.;
    auto& m = brush.transform;
    m = CGAffineTransformMake(dx / r.w, dy / r.w, -dy / length * across / r.h, dx / length * across / r.h, 0, 0);
    m.tx = cx - cx * m.a - cy * m.c;
    m.ty = cy - cx * m.b - cy * m.d;
    brush.area = r;
}

Shader shader(const Brush& brush, const Transform& device, PointI origin, bool smooth, double shift) {
    if (brush.kind == Brush::Solid)
        return [color = brush.color](int, int, std::span<Word> out) { std::ranges::fill(out, color); };
    if (brush.kind == Brush::Hatch)
        return [colors = std::pair{brush.color, brush.back}, style = brush.hatch, origin](int x, int y, std::span<Word> out) {
            Word cell[8];
            for (int i = 0; i < 8; ++i) cell[i] = mix(colors.second, colors.first, hatch_cover(style, i, (y - origin.y) & 7) / 255.);
            for (auto& v : out) v = cell[(x++ - origin.x) & 7];
        };
    const auto whole = CGAffineTransformConcat(brush.transform, device);
    if (std::abs(determinant(whole)) < 1e-12) return [](int, int, std::span<Word> out) { std::ranges::fill(out, 0u); };
    const auto back = CGAffineTransformInvert(whole);
    const auto start = [back](int x, int y) { return CGPointApplyAffineTransform(CGPointMake(x + .5, y + .5), back); };

    if (brush.kind == Brush::Linear)
        return [=, gradient = brush.gradient, from = brush.color, to = brush.back, area = brush.area,
                wrap = brush.wrap](int x, int y, std::span<Word> out) {
            const double t0 = (start(x, y).x - area.x) / area.w, step = back.a / area.w;
            for (std::size_t i = 0; i < out.size(); ++i) {
                const double t = t0 + step * double(i);
                out[i] = wrap == Clamp && (t < 0 || t > 1) ? 0 : gradient(t == 1 ? 1 : fold(t, folds_x(wrap)), from, to);
            }
        };

    if (brush.kind == Brush::PathGradient) {
        const auto box = brush.path.bounds(CGAffineTransformIdentity);
        return [=, fan = std::make_shared<Fan>(brush), gradient = brush.gradient, center = brush.back,
                wrap = brush.wrap](int x, int y, std::span<Word> out) {
            auto p = start(x, y);
            for (auto& v : out) {
                auto q = p;
                if (wrap != Clamp && box.w > 0 && box.h > 0) {
                    q.x = box.x + fold((p.x - box.x) / box.w, folds_x(wrap)) * box.w;
                    q.y = box.y + fold((p.y - box.y) / box.h, folds_y(wrap)) * box.h;
                }
                const auto hit = (*fan)(q);
                v = hit ? gradient(hit->first, hit->second, center) : 0;
                p.x += back.a;
                p.y += back.b;
            }
        };
    }

    if (!brush.image) return [](int, int, std::span<Word> out) { std::ranges::fill(out, 0u); };
    auto tiles = std::make_shared<Tiles>(*brush.image, brush.wrap, Rect{0, 0, brush.image->width, brush.image->height});
    const bool exact = back.a == 1 && back.d == 1 && !back.b && !back.c && back.tx == std::rint(back.tx) && back.ty == std::rint(back.ty);
    return [=, tiles = std::move(tiles), average = smooth && !exact, centre = .5 - shift](int x, int y, std::span<Word> out) {
        auto p = CGPointApplyAffineTransform(CGPointMake(x + centre, y + centre), back);
        p.x -= centre;
        p.y -= centre;
        for (auto& v : out) {
            v = unpremultiply(average ? tiles->linear(p.x, p.y) : tiles->nearest(p.x, p.y));
            p.x += back.a;
            p.y += back.b;
        }
    };
}

} // namespace transmute::win64::gdip
