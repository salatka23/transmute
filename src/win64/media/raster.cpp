#include "win64/media/raster.hpp"

#include <algorithm>
#include <cmath>

namespace transmute::win64::media {
using namespace mf;
namespace {

enum class Layout { index8, bgrx, bgra, rgba, bgr, rgb565, rgb555, rgb10, yuy2, uyvy, yvyu, ayuv, y216, v216, v410, y41p, nv12, p010, p208, nv11, yv12, i420 };

std::optional<Layout> layout_of(const Guid& id) {
    const auto four = [](const char (&s)[5]) { return media_guid(fourcc(s[0], s[1], s[2], s[3])); };
    // DirectShow has its own names for the RGB formats.
    constexpr auto show = [](Dword first, Word second) { return guid(first, second, 0x11ce, {0x9f, 0x53, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70}); };
    static const std::pair<Guid, Layout> all[] = {
        {video_rgb32, Layout::bgrx}, {video_argb32, Layout::bgra}, {video_abgr32, Layout::rgba}, {video_rgb24, Layout::bgr},
        {video_rgb565, Layout::rgb565}, {video_rgb555, Layout::rgb555}, {video_a2r10g10b10, Layout::rgb10},
        {video_rgb8, Layout::index8}, {show(0xe436eb7a, 0x524f), Layout::index8},
        {show(0xe436eb7e, 0x524f), Layout::bgrx}, {show(0xe436eb7d, 0x524f), Layout::bgr}, {show(0xe436eb7b, 0x524f), Layout::rgb565},
        {show(0xe436eb7c, 0x524f), Layout::rgb555},
        {guid(0x773c9ac0, 0x3274, 0x11d0, {0xb7, 0x24, 0x00, 0xaa, 0x00, 0x6c, 0x1a, 0x01}), Layout::bgra},
        {video_yuy2, Layout::yuy2}, {video_uyvy, Layout::uyvy}, {four("YVYU"), Layout::yvyu}, {video_ayuv, Layout::ayuv},
        {four("Y216"), Layout::y216}, {four("V216"), Layout::v216}, {four("v410"), Layout::v410}, {four("V410"), Layout::v410},
        {four("Y41P"), Layout::y41p}, {video_nv12, Layout::nv12}, {four("420O"), Layout::nv12}, {video_p010, Layout::p010}, {four("P016"), Layout::p010},
        {four("P208"), Layout::p208}, {four("NV11"), Layout::nv11}, {video_yv12, Layout::yv12}, {video_i420, Layout::i420},
        {video_iyuv, Layout::i420}};
    for (const auto& [guid, layout] : all) if (guid == id) return layout;
    return {};
}
bool is_rgb(Layout l) { return l <= Layout::rgb10; }

std::size_t row_size(Layout l, std::size_t width) {
    switch (l) {
    case Layout::bgrx: case Layout::bgra: case Layout::rgba: case Layout::rgb10: case Layout::ayuv: case Layout::v410: return width * 4;
    case Layout::bgr: return width * 3;
    case Layout::rgb565: case Layout::rgb555: case Layout::p010: return width * 2;
    case Layout::yuy2: case Layout::uyvy: case Layout::yvyu: return (width + 1) / 2 * 4;
    case Layout::y216: case Layout::v216: return (width + 1) / 2 * 8;
    case Layout::y41p: return (width + 7) / 8 * 12;
    default: return width;
    }
}
// All bytes of a picture whose rows are `stride` apart.
std::size_t whole_size(Layout l, std::size_t stride, std::size_t height) {
    switch (l) {
    case Layout::nv12: case Layout::p010: case Layout::yv12: case Layout::i420: return stride * height + stride / 2 * 2 * ((height + 1) / 2);
    case Layout::p208: return stride * height * 2;
    case Layout::nv11: return stride * height + stride / 2 * height;
    default: return stride * height;
    }
}

// Three components of 8 bits for each pixel, and alpha.
struct Pixels {
    std::size_t width, height;
    std::vector<Byte> data;
    Pixels(std::size_t w, std::size_t h) : width(w), height(h), data(w * h * 4, 0xff) {}
    Byte* row(unsigned component, std::size_t y) { return data.data() + (component * height + y) * width; }
    const Byte* row(unsigned component, std::size_t y) const { return data.data() + (component * height + y) * width; }
};

Word word_at(const Byte* p) { return Word(p[0] | p[1] << 8); }
Dword dword_at(const Byte* p) { return fourcc(char(p[0]), char(p[1]), char(p[2]), char(p[3])); }
void put_word(Byte* p, unsigned v) { p[0] = Byte(v); p[1] = Byte(v >> 8); }
constexpr Byte wide5(unsigned v) { return Byte((v & 31) << 3 | (v & 31) >> 2); }
constexpr Byte wide6(unsigned v) { return Byte((v & 63) << 2 | (v & 63) >> 4); }

struct Source {
    Layout layout;
    const Byte* base;
    std::ptrdiff_t stride;
    std::size_t height;
    std::span<const Byte> palette;
    const Byte* row(std::size_t y) const { return base + std::ptrdiff_t(y) * stride; }
    const Byte* after() const { return base + std::ptrdiff_t(height) * stride; } // of the first plane

    // One row, from pixel `x`, as R G B or Y U V, and alpha.
    void load(std::size_t x, std::size_t y, std::size_t count, Byte* a, Byte* b, Byte* c, Byte* alpha) const {
        const auto* p = row(y);
        const auto each = [&](auto&& f) { for (std::size_t i = 0; i < count; ++i) f(i, x + i); };
        // Pairs of pixels with one U and V: the places of Y, U and V in four units.
        const auto pairs = [&](unsigned unit, unsigned high, unsigned y0, unsigned u, unsigned v) {
            each([&](std::size_t i, std::size_t at) {
                const auto* q = p + at / 2 * 4 * unit + high;
                a[i] = q[(y0 + at % 2 * 2) * unit];
                b[i] = q[u * unit];
                c[i] = q[v * unit];
            });
        };
        const auto planes = [&](const Byte* u, const Byte* v, unsigned across, unsigned step) {
            std::copy_n(p + x, count, a);
            each([&](std::size_t i, std::size_t at) { b[i] = u[at / across * step]; c[i] = v[at / across * step]; });
        };
        switch (layout) {
        case Layout::index8:
            each([&](auto i, auto at) {
                const std::size_t entry = p[at] * 4;
                const bool known = entry + 4 <= palette.size();
                a[i] = known ? palette[entry + 2] : palette.empty() ? p[at] : Byte{};
                b[i] = known ? palette[entry + 1] : palette.empty() ? p[at] : Byte{};
                c[i] = known ? palette[entry] : palette.empty() ? p[at] : Byte{};
            });
            break;
        case Layout::bgrx: each([&](auto i, auto at) { a[i] = p[at * 4 + 2]; b[i] = p[at * 4 + 1]; c[i] = p[at * 4]; }); break;
        case Layout::bgra: each([&](auto i, auto at) { a[i] = p[at * 4 + 2]; b[i] = p[at * 4 + 1]; c[i] = p[at * 4]; alpha[i] = p[at * 4 + 3]; }); break;
        case Layout::rgba: each([&](auto i, auto at) { a[i] = p[at * 4]; b[i] = p[at * 4 + 1]; c[i] = p[at * 4 + 2]; alpha[i] = p[at * 4 + 3]; }); break;
        case Layout::bgr: each([&](auto i, auto at) { a[i] = p[at * 3 + 2]; b[i] = p[at * 3 + 1]; c[i] = p[at * 3]; }); break;
        case Layout::rgb565: each([&](auto i, auto at) { const auto v = word_at(p + at * 2); a[i] = wide5(v >> 11); b[i] = wide6(v >> 5); c[i] = wide5(v); }); break;
        case Layout::rgb555: each([&](auto i, auto at) { const auto v = word_at(p + at * 2); a[i] = wide5(v >> 10); b[i] = wide5(v >> 5); c[i] = wide5(v); }); break;
        case Layout::rgb10: each([&](auto i, auto at) { const auto v = dword_at(p + at * 4); a[i] = Byte(v >> 22); b[i] = Byte(v >> 12); c[i] = Byte(v >> 2); }); break;
        case Layout::yuy2: pairs(1, 0, 0, 1, 3); break;
        case Layout::uyvy: pairs(1, 0, 1, 0, 2); break;
        case Layout::yvyu: pairs(1, 0, 0, 3, 1); break;
        case Layout::y216: pairs(2, 1, 0, 1, 3); break;
        case Layout::v216: pairs(2, 1, 1, 0, 2); break;
        case Layout::ayuv: each([&](auto i, auto at) { a[i] = p[at * 4 + 2]; b[i] = p[at * 4 + 1]; c[i] = p[at * 4]; alpha[i] = p[at * 4 + 3]; }); break;
        case Layout::v410: each([&](auto i, auto at) { const auto v = dword_at(p + at * 4); a[i] = Byte(v >> 14); b[i] = Byte(v >> 4); c[i] = Byte(v >> 24); }); break;
        case Layout::y41p: {
            constexpr unsigned luma[8] = {1, 3, 5, 7, 8, 9, 10, 11};
            each([&](auto i, auto at) { const auto* q = p + at / 8 * 12; a[i] = q[luma[at % 8]]; b[i] = q[at % 8 / 4 * 4]; c[i] = q[at % 8 / 4 * 4 + 2]; });
            break;
        }
        case Layout::p010: {
            const auto* uv = after() + std::ptrdiff_t(y / 2) * stride;
            each([&](auto i, auto at) { a[i] = p[at * 2 + 1]; b[i] = uv[at / 2 * 4 + 1]; c[i] = uv[at / 2 * 4 + 3]; });
            break;
        }
        case Layout::nv12: { const auto* uv = after() + std::ptrdiff_t(y / 2) * stride; planes(uv, uv + 1, 2, 2); break; }
        case Layout::p208: { const auto* uv = after() + std::ptrdiff_t(y) * stride; planes(uv, uv + 1, 2, 2); break; }
        case Layout::nv11: { const auto* uv = after() + std::ptrdiff_t(y) * (stride / 2); planes(uv, uv + 1, 4, 2); break; }
        case Layout::yv12: case Layout::i420: {
            const auto half = stride / 2;
            const auto* first = after() + std::ptrdiff_t(y / 2) * half;
            const auto* second = first + std::ptrdiff_t((height + 1) / 2) * half;
            layout == Layout::i420 ? planes(first, second, 2, 1) : planes(second, first, 2, 1);
            break;
        }
        }
    }
};

struct Target {
    Layout layout;
    Byte* base;
    std::ptrdiff_t stride;
    std::size_t height;
    Byte* row(std::size_t y) const { return base + std::ptrdiff_t(y) * stride; }
    Byte* after() const { return base + std::ptrdiff_t(height) * stride; }

    // The pixels of `in` from pixel (x, y) on. Shared chroma gets the mean of its pixels.
    void store(std::size_t x, std::size_t y, const Pixels& in) const {
        for (std::size_t j = 0; j < in.height; ++j) store_row(x, y + j, in, j);
    }
    void store_row(std::size_t x, std::size_t y, const Pixels& in, std::size_t j) const {
        const auto *a = in.row(0, j), *b = in.row(1, j), *c = in.row(2, j), *alpha = in.row(3, j);
        auto* p = row(y);
        const auto count = in.width;
        const auto each = [&](auto&& f) { for (std::size_t i = 0; i < count; ++i) f(i, x + i); };
        // The mean of one component over `across` columns and `down` rows.
        const auto mean = [&](unsigned component, std::size_t i, unsigned across, unsigned down) {
            unsigned sum = 0, n = 0;
            const auto end = std::min(count, i + across - (x + i) % across);
            for (unsigned r = 0; r < down && j + r < in.height; ++r)
                for (auto k = i; k < end; ++k, ++n) sum += in.row(component, j + r)[k];
            return Byte((sum + n / 2) / n);
        };
        // Calls `f` for every group of columns that shares chroma.
        const auto groups = [&](unsigned across, unsigned down, auto&& f) {
            for (std::size_t i = 0; i < count; i += across - (x + i) % across) f((x + i) / across, mean(1, i, across, down), mean(2, i, across, down));
        };
        const auto pairs = [&](unsigned unit, unsigned high, unsigned y0, unsigned u, unsigned v) {
            each([&](std::size_t i, std::size_t at) { p[(at / 2 * 4 + y0 + at % 2 * 2) * unit + high] = a[i]; });
            groups(2, 1, [&](std::size_t g, Byte cb, Byte cr) { p[(g * 4 + u) * unit + high] = cb; p[(g * 4 + v) * unit + high] = cr; });
        };
        const auto semi = [&](Byte* uv, unsigned across, unsigned down) {
            groups(across, down, [&](std::size_t g, Byte cb, Byte cr) { uv[g * 2] = cb; uv[g * 2 + 1] = cr; });
        };
        switch (layout) {
        case Layout::index8: break; // no one asks for it
        case Layout::bgrx: case Layout::bgra:
            each([&](auto i, auto at) { p[at * 4] = c[i]; p[at * 4 + 1] = b[i]; p[at * 4 + 2] = a[i]; p[at * 4 + 3] = alpha[i]; });
            break;
        case Layout::rgba: each([&](auto i, auto at) { p[at * 4] = a[i]; p[at * 4 + 1] = b[i]; p[at * 4 + 2] = c[i]; p[at * 4 + 3] = alpha[i]; }); break;
        case Layout::bgr: each([&](auto i, auto at) { p[at * 3] = c[i]; p[at * 3 + 1] = b[i]; p[at * 3 + 2] = a[i]; }); break;
        case Layout::rgb565: each([&](auto i, auto at) { put_word(p + at * 2, (a[i] >> 3) << 11 | (b[i] >> 2) << 5 | c[i] >> 3); }); break;
        case Layout::rgb555: each([&](auto i, auto at) { put_word(p + at * 2, (a[i] >> 3) << 10 | (b[i] >> 3) << 5 | c[i] >> 3); }); break;
        case Layout::rgb10:
            each([&](auto i, auto at) {
                const auto ten = [](Byte v) { return Dword(v) << 2 | v >> 6; };
                const auto v = 3u << 30 | ten(a[i]) << 20 | ten(b[i]) << 10 | ten(c[i]);
                put_word(p + at * 4, v);
                put_word(p + at * 4 + 2, v >> 16);
            });
            break;
        case Layout::yuy2: pairs(1, 0, 0, 1, 3); break;
        case Layout::uyvy: pairs(1, 0, 1, 0, 2); break;
        case Layout::yvyu: pairs(1, 0, 0, 3, 1); break;
        case Layout::y216: pairs(2, 1, 0, 1, 3); break;
        case Layout::v216: pairs(2, 1, 1, 0, 2); break;
        case Layout::ayuv: each([&](auto i, auto at) { p[at * 4] = c[i]; p[at * 4 + 1] = b[i]; p[at * 4 + 2] = a[i]; p[at * 4 + 3] = alpha[i]; }); break;
        case Layout::v410:
            each([&](auto i, auto at) {
                const auto v = Dword(b[i]) << 4 | Dword(a[i]) << 14 | Dword(c[i]) << 24;
                put_word(p + at * 4, v);
                put_word(p + at * 4 + 2, v >> 16);
            });
            break;
        case Layout::y41p: {
            constexpr unsigned luma[8] = {1, 3, 5, 7, 8, 9, 10, 11};
            each([&](auto i, auto at) { p[at / 8 * 12 + luma[at % 8]] = a[i]; });
            groups(4, 1, [&](std::size_t g, Byte cb, Byte cr) { p[g / 2 * 12 + g % 2 * 4] = cb; p[g / 2 * 12 + g % 2 * 4 + 2] = cr; });
            break;
        }
        case Layout::p010: {
            each([&](auto i, auto at) { put_word(p + at * 2, a[i] << 8); });
            auto* uv = after() + std::ptrdiff_t(y / 2) * stride;
            if (y % 2 == 0 || !j) groups(2, 2 - y % 2, [&](std::size_t g, Byte cb, Byte cr) { put_word(uv + g * 4, cb << 8); put_word(uv + g * 4 + 2, cr << 8); });
            break;
        }
        case Layout::nv12:
            std::copy_n(a, count, p + x);
            if (y % 2 == 0 || !j) semi(after() + std::ptrdiff_t(y / 2) * stride, 2, 2 - y % 2);
            break;
        case Layout::p208: std::copy_n(a, count, p + x); semi(after() + std::ptrdiff_t(y) * stride, 2, 1); break;
        case Layout::nv11: std::copy_n(a, count, p + x); semi(after() + std::ptrdiff_t(y) * (stride / 2), 4, 1); break;
        case Layout::yv12: case Layout::i420: {
            std::copy_n(a, count, p + x);
            if (y % 2 && j) break;
            const auto half = stride / 2;
            auto* first = after() + std::ptrdiff_t(y / 2) * half;
            auto* second = first + std::ptrdiff_t((height + 1) / 2) * half;
            if (layout == Layout::yv12) std::swap(first, second);
            groups(2, 2 - y % 2, [&](std::size_t g, Byte cb, Byte cr) { first[g] = cb; second[g] = cr; });
            break;
        }
        }
    }
};

struct Weights { double kr, kb, scale_y, scale_c; int low; };
Weights weights(Colors c) {
    return {c.hd ? 0.2126 : 0.299, c.hd ? 0.0722 : 0.114, c.full ? 1.0 : 219.0 / 255, c.full ? 1.0 : 224.0 / 255, c.full ? 0 : 16};
}
Byte clamp(int v) { return Byte(std::clamp(v, 0, 255)); }

void to_rgb(Pixels& p, Colors colors) {
    const auto w = weights(colors);
    const auto fixed = [](double v) { return int(std::lround(v * 65536)); };
    const auto kg = 1 - w.kr - w.kb;
    const int ky = fixed(1 / w.scale_y), rv = fixed(2 * (1 - w.kr) / w.scale_c), bu = fixed(2 * (1 - w.kb) / w.scale_c);
    const int gu = fixed(2 * (1 - w.kb) * w.kb / kg / w.scale_c), gv = fixed(2 * (1 - w.kr) * w.kr / kg / w.scale_c);
    const auto size = p.width * p.height;
    auto *a = p.row(0, 0), *b = p.row(1, 0), *c = p.row(2, 0);
    for (std::size_t i = 0; i < size; ++i) {
        const int y = (a[i] - w.low) * ky + 32768, u = b[i] - 128, v = c[i] - 128;
        a[i] = clamp((y + rv * v) >> 16);
        b[i] = clamp((y - gu * u - gv * v) >> 16);
        c[i] = clamp((y + bu * u) >> 16);
    }
}
void to_yuv(Pixels& p, Colors colors) {
    const auto w = weights(colors);
    const auto fixed = [](double v) { return int(std::lround(v * 65536)); };
    const auto kg = 1 - w.kr - w.kb;
    const int yr = fixed(w.kr * w.scale_y), yg = fixed(kg * w.scale_y), yb = fixed(w.kb * w.scale_y);
    const double su = w.scale_c / (2 * (1 - w.kb)), sv = w.scale_c / (2 * (1 - w.kr));
    const int ur = fixed(-w.kr * su), ug = fixed(-kg * su), ub = -ur - ug, vg = fixed(-kg * sv), vb = fixed(-w.kb * sv), vr = -vg - vb;
    const auto size = p.width * p.height;
    auto *a = p.row(0, 0), *b = p.row(1, 0), *c = p.row(2, 0);
    for (std::size_t i = 0; i < size; ++i) {
        const int r = a[i], g = b[i], l = c[i];
        a[i] = clamp(w.low + ((yr * r + yg * g + yb * l + 32768) >> 16));
        b[i] = clamp(128 + ((ur * r + ug * g + ub * l + 32768) >> 16));
        c[i] = clamp(128 + ((vr * r + vg * g + vb * l + 32768) >> 16));
    }
}

// Bilinear, or the mean of the pixels that fall together.
Pixels resize(const Pixels& in, std::size_t width, std::size_t height) {
    struct Step { std::size_t first; std::vector<unsigned> weights; }; // sum 4096
    const auto steps = [](std::size_t from, std::size_t to) {
        std::vector<Step> out(to);
        const double scale = double(from) / double(to), reach = std::max(1.0, scale);
        for (std::size_t i = 0; i < to; ++i) {
            const double middle = (double(i) + 0.5) * scale - 0.5;
            const auto low = std::max(0.0, std::ceil(middle - reach)), high = std::min(double(from - 1), std::floor(middle + reach));
            std::vector<double> w;
            double sum = 0;
            for (auto k = low; k <= high; ++k) sum += w.emplace_back(std::max(1e-6, 1 - std::abs(k - middle) / reach));
            out[i].first = std::size_t(low);
            unsigned total = 0;
            for (const auto v : w) total += out[i].weights.emplace_back(unsigned(v / sum * 4096));
            *std::ranges::max_element(out[i].weights) += 4096 - total;
        }
        return out;
    };
    const auto columns = steps(in.width, width), lines = steps(in.height, height);
    Pixels out(width, height);
    std::vector<unsigned> line(in.width);
    for (unsigned component = 0; component < 4; ++component)
        for (std::size_t y = 0; y < height; ++y) {
            std::ranges::fill(line, 0u);
            for (std::size_t k = 0; k < lines[y].weights.size(); ++k) {
                const auto* from = in.row(component, lines[y].first + k);
                for (std::size_t x = 0; x < in.width; ++x) line[x] += lines[y].weights[k] * from[x];
            }
            auto* to = out.row(component, y);
            for (std::size_t x = 0; x < width; ++x) {
                std::uint64_t sum = 1 << 23;
                for (std::size_t k = 0; k < columns[x].weights.size(); ++k) sum += std::uint64_t(columns[x].weights[k]) * line[columns[x].first + k];
                to[x] = Byte(sum >> 24);
            }
        }
    return out;
}

} // namespace

bool convertible(const Guid& subtype, bool target) {
    const auto layout = layout_of(subtype);
    return layout && !(target && *layout == Layout::index8);
}

std::optional<Plane> plane_of(const Items& type, bool bottom_up) {
    const auto subtype = type.id(mt_subtype);
    const auto size = type.u64(mt_frame_size);
    if (!subtype || !size || !layout_of(*subtype)) return {};
    const auto [width, height] = halves(*size);
    if (!width || !height || width > 32768 || height > 32768) return {};
    const auto layout = *layout_of(*subtype);
    auto stride = std::ptrdiff_t(picture_stride(*subtype, width).value_or(0));
    // Formats without a common name for their layout pack rows tightly.
    stride = std::max(stride, std::ptrdiff_t(row_size(layout, width)));
    if (is_rgb(layout) && bottom_up) stride = -stride;
    if (const auto given = type.u32(mt_stride); given && Long(*given) && std::size_t(std::abs(Long(*given))) >= row_size(layout, width)) stride = Long(*given);
    if (!is_rgb(layout)) stride = std::abs(stride);
    Plane plane{*subtype, width, height, stride, stride < 0 ? -stride * std::ptrdiff_t(height - 1) : 0};
    if (const auto* palette = layout == Layout::index8 ? type.blob(mt_palette) : nullptr) plane.palette = *palette;
    return plane;
}

Colors colors_of(const Items& type) {
    const auto [width, height] = halves(type.u64(mt_frame_size).value_or(0));
    Colors c;
    if (const auto matrix = type.u32(mt_yuv_matrix, 0)) c.hd = matrix == 1;
    else c.hd = height > 576 || width > 1024;
    c.full = type.u32(mt_nominal_range, 0) == 1;
    return c;
}

Box shown_part(const Items& type) {
    const auto [width, height] = halves(type.u64(mt_frame_size).value_or(0));
    for (const auto* key : {&mt_minimum_aperture, &mt_geometric_aperture}) {
        const auto* b = type.blob(*key);
        if (!b || b->size() < 16) continue;
        struct { Word fx; std::int16_t x; Word fy; std::int16_t y; Long width, height; } area;
        static_assert(sizeof area == 16);
        std::memcpy(&area, b->data(), 16);
        if (area.x >= 0 && area.y >= 0 && area.width > 0 && area.height > 0 && Dword(area.x) + Dword(area.width) <= width &&
            Dword(area.y) + Dword(area.height) <= height)
            return {Dword(area.x), Dword(area.y), Dword(area.width), Dword(area.height)};
    }
    return {0, 0, width, height};
}

bool convert_picture(const Plane& from, Box part, Colors from_colors, std::span<const Byte> in, const Plane& to, Box place, Colors to_colors,
                     std::span<Byte> out) {
    const auto source = layout_of(from.subtype), target = layout_of(to.subtype);
    if (!source || !target || *target == Layout::index8 || !part.width || !part.height || !place.width || !place.height) return false;
    if (whole_size(*source, std::size_t(std::abs(from.stride)), from.height) > in.size() ||
        whole_size(*target, std::size_t(std::abs(to.stride)), to.height) > out.size()) return false;
    if (std::size_t(std::abs(from.stride)) < row_size(*source, from.width) || std::size_t(std::abs(to.stride)) < row_size(*target, to.width)) return false;
    // The same format needs no more than copied rows.
    if (*source == *target && from.width == to.width && from.height == to.height && from.stride == to.stride && part.x == place.x &&
        part.y == place.y && part.width == place.width && part.height == place.height && !is_rgb(*source)) {
        std::copy_n(in.data(), whole_size(*source, std::size_t(from.stride), from.height), out.data());
        return true;
    }
    const Source reader{*source, in.data() + from.top, from.stride, from.height, from.palette};
    const Target writer{*target, out.data() + to.top, to.stride, to.height};
    Pixels pixels(part.width, part.height);
    for (std::size_t y = 0; y < part.height; ++y)
        reader.load(part.x, part.y + y, part.width, pixels.row(0, y), pixels.row(1, y), pixels.row(2, y), pixels.row(3, y));
    const bool same = is_rgb(*source) == is_rgb(*target) && (is_rgb(*source) || (from_colors.hd == to_colors.hd && from_colors.full == to_colors.full));
    if (part.width != place.width || part.height != place.height) pixels = resize(pixels, place.width, place.height);
    if (!same) {
        if (!is_rgb(*source)) to_rgb(pixels, from_colors);
        if (!is_rgb(*target)) to_yuv(pixels, to_colors);
    }
    writer.store(place.x, place.y, pixels);
    return true;
}

} // namespace transmute::win64::media
