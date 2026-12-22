#include "win64/media/mf_mixing.hpp"

#include <algorithm>
#include <cmath>
#include <numbers>

namespace transmute::win64::media::mf {
namespace {

constexpr Guid software_processor = guid(0x4553d47f, 0xee7e, 0x4e3f, {0x94, 0x75, 0xdb, 0xf1, 0x37, 0x6c, 0x48, 0x10});
constexpr Guid iid_video_processor = guid(0x6ab0000c, 0xfece, 0x4d1f, {0xa2, 0xac, 0xa9, 0x57, 0x35, 0x30, 0x65, 0x6e});
constexpr Guid iid_mixer_bitmap = guid(0x814c7b20, 0x0fdb, 0x4eec, {0xaf, 0x8f, 0xf9, 0x57, 0xc8, 0xf6, 0x9e, 0xdc});
constexpr Guid iid_mixer_control = guid(0xa5c6c53f, 0xc202, 0x4aa5, {0x96, 0x95, 0x17, 0x5b, 0xa8, 0xc5, 0x08, 0xa5});
constexpr Guid iid_mixer_control2 = guid(0x8459616d, 0x966e, 0x4930, {0xb6, 0x58, 0x54, 0xfa, 0x7e, 0x5a, 0x16, 0xd3});
constexpr Guid iid_position_mapper = guid(0x1f6a9f17, 0xe70b, 0x4e24, {0x8a, 0xe4, 0x0b, 0x2c, 0x3b, 0xa7, 0xa4, 0xae});

enum : Dword { whole_surface = 1, use_key = 2, use_source = 4, use_target = 8, use_filter = 0x10, use_alpha = 0x20 }; // MFVideoAlphaBitmapFlags

struct Range { Long least, most, usual, step; }; // DXVA2_ValueRange
constexpr Long fixed(double v) { return Long(v * 65536); }
constexpr std::array<Range, 4> ranges{Range{fixed(-100), fixed(100), 0, fixed(0.1)}, Range{0, fixed(2), fixed(1), fixed(0.01)},
                                      Range{fixed(-180), fixed(180), 0, fixed(0.1)}, Range{0, fixed(2), fixed(1), fixed(0.01)}};

Dword clamp_pixel(double r, double g, double b) {
    const auto one = [](double v) { return Dword(std::clamp(std::lround(v), 0l, 255l)); };
    return 0xff000000 | one(r) << 16 | one(g) << 8 | one(b);
}
Dword swapped(Dword color) { return (color & 0xff) << 16 | (color & 0xff00) | (color >> 16 & 0xff); }

} // namespace

// ---- The picture -------------------------------------------------------

Picture Mixing::compose(const Picture& picture, const Share& part, Long width, Long height) const {
    Picture out{width, height};
    const auto fx = part.left * float(picture.width), fy = part.top * float(picture.height);
    const auto sx = (part.right - part.left) * float(picture.width) / float(width), sy = (part.bottom - part.top) * float(picture.height) / float(height);
    const bool adjust = adjusted();
    const auto brightness = values_[0] / 65536.0, contrast = values_[1] / 65536.0, hue = values_[2] / 65536.0 * std::numbers::pi / 180,
               color = values_[3] / 65536.0 * contrast;
    const auto c = std::cos(hue) * color, s = std::sin(hue) * color;
    for (Long y = 0; y < height; ++y) {
        const auto from_y = std::min(Long(fy + (float(y) + 0.5f) * sy), picture.height - 1);
        for (Long i = 0; i < width; ++i) {
            auto p = picture.at(std::min(Long(fx + (float(i) + 0.5f) * sx), picture.width - 1), from_y);
            if (adjust) {
                const double r = p >> 16 & 0xff, g = p >> 8 & 0xff, b = p & 0xff;
                const auto l = 0.299 * r + 0.587 * g + 0.114 * b, u = 0.492 * (b - l), v = 0.877 * (r - l);
                const auto light = l * contrast + brightness, u2 = u * c + v * s, v2 = v * c - u * s;
                const auto r2 = light + v2 / 0.877, b2 = light + u2 / 0.492;
                p = clamp_pixel(r2, (light - 0.299 * r2 - 0.114 * b2) / 0.587, b2);
            }
            out.pixels[std::size_t(y) * width + i] = p;
        }
    }
    if (!overlay_) return out;
    const auto& o = *overlay_;
    const auto left = Long(std::lround(o.to.left * float(width))), right = Long(std::lround(o.to.right * float(width))),
               top = Long(std::lround(o.to.top * float(height))), bottom = Long(std::lround(o.to.bottom * float(height)));
    const auto w = o.from.right - o.from.left, h = o.from.bottom - o.from.top;
    for (auto y = top; y < bottom; ++y)
        for (auto i = left; i < right; ++i) {
            const auto p = o.image.at(o.from.left + Long(std::int64_t(i - left) * w / (right - left)), o.from.top + Long(std::int64_t(y - top) * h / (bottom - top)));
            if (o.flags & use_key && (p & 0xffffff) == swapped(o.key & 0xffffff)) continue;
            const auto a = double(o.alpha) * (o.pixel_alpha ? double(p >> 24) / 255 : 1);
            auto& q = out.pixels[std::size_t(y) * width + i];
            const auto mix = [&](unsigned shift) { return double(p >> shift & 0xff) * a + double(q >> shift & 0xff) * (1 - a); };
            q = clamp_pixel(mix(16), mix(8), mix(0));
        }
    return out;
}

// ---- IMFVideoProcessor -------------------------------------------------

Va Mixing::GetAvailableVideoProcessorModes(Context& x) {
    if (!typed()) return e_type_not_set;
    if (!x.arg(1)) return e_pointer;
    x.put(1, 1u);
    if (x.arg(2)) {
        const auto list = x.task_alloc(16);
        x.memory.write(list, software_processor);
        x.put(2, list);
    }
    return s_ok;
}
Va Mixing::GetVideoProcessorCaps(Context& x) {
    if (!typed()) return e_type_not_set;
    if (!x.arg(1) || !x.arg(2)) return e_pointer;
    if (x.id(1) != software_processor) return e_invalid_arg;
    // DXVA2_VideoProcessorCaps: a software device without references that
    // converts to RGB, scales and adjusts colours.
    x.put(2, std::array<Dword, 10>{4, 2, 0, 0, 0, 0, 0xf, 0x17, 0, 0});
    return s_ok;
}
Va Mixing::GetVideoProcessorMode(Context& x) {
    if (!typed()) return e_type_not_set;
    return x.put(1, mode_chosen() ? software_processor : null_guid) ? mode_chosen() ? s_ok : s_false : e_pointer;
}
Va Mixing::SetVideoProcessorMode(Context& x) {
    if (!typed()) return e_type_not_set;
    if (!x.arg(1)) return e_pointer;
    return x.id(1) == software_processor ? s_ok : 0x8876086c; // D3DERR_INVALIDCALL
}
Va Mixing::GetProcAmpRange(Context& x) {
    if (!typed()) return e_type_not_set;
    if (!x.arg(2)) return e_pointer;
    const auto which = x.u32(1);
    if (which > 8 || !std::has_single_bit(which)) return e_invalid_arg;
    x.put(2, ranges[std::size_t(std::countr_zero(which))]);
    return s_ok;
}
Va Mixing::GetProcAmpValues(Context& x) {
    if (!typed()) return e_type_not_set;
    if (!x.arg(2)) return e_pointer;
    for (unsigned i = 0; i < 4; ++i)
        if (x.u32(1) >> i & 1) x.memory.write(x.arg(2) + 4 * i, values_[i]);
    return s_ok;
}
Va Mixing::SetProcAmpValues(Context& x) {
    if (!typed()) return e_type_not_set;
    if (!x.arg(2)) return e_pointer;
    const auto wanted = x.memory.read<std::array<Long, 4>>(x.arg(2));
    for (unsigned i = 0; i < 4; ++i)
        if (x.u32(1) >> i & 1 && (wanted[i] < ranges[i].least || wanted[i] > ranges[i].most)) return e_invalid_arg;
    for (unsigned i = 0; i < 4; ++i)
        if (x.u32(1) >> i & 1) values_[i] = wanted[i];
    repaint(x);
    return s_ok;
}
// The noise and detail filters do not exist here.
Va Mixing::GetFilteringRange(Context& x) { return typed() ? x.arg(2) ? Dword(e_not_impl) : e_pointer : e_type_not_set; }
Va Mixing::GetFilteringValue(Context& x) { return typed() ? x.arg(2) ? Dword(e_not_impl) : e_pointer : e_type_not_set; }
Va Mixing::SetFilteringValue(Context& x) { return typed() ? x.arg(2) ? Dword(e_not_impl) : e_pointer : e_type_not_set; }
Va Mixing::GetBackgroundColor(Context& x) { return x.put(1, background) ? s_ok : e_pointer; }
Va Mixing::SetBackgroundColor(Context& x) {
    background = x.u32(1);
    repaint(x);
    return s_ok;
}

// ---- IMFVideoMixerBitmap -----------------------------------------------

bool Mixing::apply(Overlay& o, const Parameters& p) {
    if (p.flags & ~0x3fu) return false;
    const Rect all{0, 0, o.image.width, o.image.height};
    if (p.flags & whole_surface) o.from = all;
    else if (p.flags & use_source || p.from.right > p.from.left) {
        if (p.from.left < 0 || p.from.top < 0 || p.from.right > all.right || p.from.bottom > all.bottom || p.from.left >= p.from.right || p.from.top >= p.from.bottom)
            return false;
        o.from = p.from;
    }
    if (p.flags & use_target) {
        if (!p.to.valid()) return false;
        o.to = p.to;
    }
    if (p.flags & use_alpha) {
        if (!(p.alpha >= 0 && p.alpha <= 1)) return false;
        o.alpha = p.alpha;
    }
    if (p.flags & use_key) o.key = p.key;
    if (p.flags & use_filter) o.filter = p.filter;
    o.flags |= p.flags;
    return true;
}
// The bitmap selected into a device context.
bool Mixing::read_dc(Context& x, Va dc, Picture& out) {
    const auto bitmap = x.gdi("GetCurrentObject", dc, 7); // OBJ_BITMAP
    const Scratch s(x, 72);
    if (!bitmap || !Dword(x.gdi("GetObjectW", bitmap, 32, s))) return false;
    const auto [w, h] = x.memory.read<std::array<Long, 2>>(s + 4);
    if (w <= 0 || h <= 0) return false;
    BitmapHeader header;
    header.width = w;
    header.height = -h;
    header.bits = 32;
    x.memory.write(s, header);
    const auto to = x.gdi("CreateCompatibleDC", dc);
    const auto section = x.gdi("CreateDIBSection", dc, s, 0, s + 64, 0, 0);
    if (!to || !section) return x.gdi("DeleteDC", to), false;
    const auto old = x.gdi("SelectObject", to, section);
    x.gdi("BitBlt", to, 0, 0, w, h, dc, 0, 0, 0x00cc0020); // SRCCOPY
    x.gdi("GdiFlush");
    out = Picture{w, h};
    x.memory.read(x.memory.read<Va>(s + 64), out.pixels.data(), 4 * out.pixels.size());
    x.gdi("SelectObject", to, old);
    x.gdi("DeleteObject", section);
    x.gdi("DeleteDC", to);
    return true;
}
bool Mixing::read_surface(Context& x, Va surface, Picture& out, bool& alpha) {
    const Scratch s(x, 48);
    if (failed(Dword(x.invoke(surface, 12, s)))) return false; // GetDesc
    const auto format = x.memory.read<Dword>(s);
    const auto [w, h] = x.memory.read<std::array<Long, 2>>(s + 24);
    if ((format != 21 && format != 22) || failed(Dword(x.invoke(surface, 13, s, 0, 0x10)))) return false; // A8R8G8B8, X8R8G8B8; LockRect, read-only
    const auto pitch = x.memory.read<Long>(s);
    const auto bits = x.memory.read<Va>(s + 8);
    out = Picture{w, h};
    for (Long y = 0; y < h; ++y) x.memory.read(bits + Va(std::int64_t(y) * pitch), out.pixels.data() + std::size_t(y) * std::size_t(w), std::size_t(w) * 4);
    x.invoke(surface, 14);
    alpha = format == 21;
    return true;
}
Va Mixing::SetAlphaBitmap(Context& x) {
    if (!x.arg(1)) return e_pointer;
    struct Bitmap { Dword from_dc, pad; Va object; Parameters p; }; // MFVideoAlphaBitmap
    static_assert(sizeof(Bitmap) == 64);
    const auto b = x.memory.read<Bitmap>(x.arg(1));
    Overlay o;
    if (!b.object || !(b.from_dc ? read_dc(x, b.object, o.image) : read_surface(x, b.object, o.image, o.pixel_alpha))) return e_invalid_arg;
    o.from = {0, 0, o.image.width, o.image.height};
    if (!apply(o, b.p)) return e_invalid_arg;
    overlay_ = std::move(o);
    repaint(x);
    return s_ok;
}
Va Mixing::ClearAlphaBitmap(Context& x) {
    overlay_.reset();
    repaint(x);
    return s_ok;
}
Va Mixing::UpdateAlphaBitmapParameters(Context& x) {
    if (!x.arg(1)) return e_pointer;
    if (!overlay_) return e_invalid_request;
    auto next = *overlay_;
    if (!apply(next, x.memory.read<Parameters>(x.arg(1)))) return e_invalid_arg;
    overlay_ = std::move(next);
    repaint(x);
    return s_ok;
}
Va Mixing::GetAlphaBitmapParameters(Context& x) {
    if (!x.arg(1)) return e_pointer;
    if (!overlay_) return e_invalid_request;
    const auto& o = *overlay_;
    x.put(1, Parameters{o.flags, o.key, o.from, o.to, o.alpha, o.filter});
    return s_ok;
}

// ---- IMFVideoMixerControl2 and IMFVideoPositionMapper ------------------

// There is one stream.
Va Mixing::SetStreamZOrder(Context& x) { return x.u32(1) ? e_stream_number : x.u32(2) ? Dword(e_invalid_arg) : Dword(s_ok); }
Va Mixing::GetStreamZOrder(Context& x) {
    if (!x.arg(2)) return e_pointer;
    if (x.u32(1)) return e_stream_number;
    x.put(2, Dword{});
    return s_ok;
}
Va Mixing::SetStreamOutputRect(Context& x) {
    if (!x.arg(2)) return e_pointer;
    if (x.u32(1)) return e_stream_number;
    const auto r = x.memory.read<Share>(x.arg(2));
    if (!r.valid()) return e_invalid_arg;
    place = r;
    repaint(x);
    return s_ok;
}
Va Mixing::GetStreamOutputRect(Context& x) {
    if (!x.arg(2)) return e_pointer;
    if (x.u32(1)) return e_stream_number;
    x.put(2, place);
    return s_ok;
}
Va Mixing::SetMixingPrefs(Context& x) { return x.u32(1) & ~0x1fu ? e_invalid_arg : (preferences_ = x.u32(1), s_ok); }
Va Mixing::GetMixingPrefs(Context& x) { return x.put(1, preferences_) ? s_ok : e_pointer; }
Va Mixing::MapOutputCoordinateToInputStream(Context& x) {
    if (!x.arg(5) || !x.arg(6)) return e_pointer;
    if (x.u32(3) || x.u32(4)) return e_stream_number;
    const auto w = place.right - place.left, h = place.bottom - place.top;
    if (!(w > 0) || !(h > 0)) return e_invalid_arg;
    x.put(5, (x.call.fp<float>(1) - place.left) / w);
    x.put(6, (x.call.fp<float>(2) - place.top) / h);
    return s_ok;
}

constexpr Method processor_methods[] = {
    MEDIA_METHOD(Mixing, GetAvailableVideoProcessorModes), MEDIA_METHOD(Mixing, GetVideoProcessorCaps), MEDIA_METHOD(Mixing, GetVideoProcessorMode),
    MEDIA_METHOD(Mixing, SetVideoProcessorMode), MEDIA_METHOD(Mixing, GetProcAmpRange), MEDIA_METHOD(Mixing, GetProcAmpValues),
    MEDIA_METHOD(Mixing, SetProcAmpValues), MEDIA_METHOD(Mixing, GetFilteringRange), MEDIA_METHOD(Mixing, GetFilteringValue),
    MEDIA_METHOD(Mixing, SetFilteringValue), MEDIA_METHOD(Mixing, GetBackgroundColor), MEDIA_METHOD(Mixing, SetBackgroundColor),
};
constexpr Method mixer_bitmap_methods[] = {
    MEDIA_METHOD(Mixing, SetAlphaBitmap), MEDIA_METHOD(Mixing, ClearAlphaBitmap), MEDIA_METHOD(Mixing, UpdateAlphaBitmapParameters),
    MEDIA_METHOD(Mixing, GetAlphaBitmapParameters),
};
constexpr Method mixer_control_methods[] = {
    MEDIA_METHOD(Mixing, SetStreamZOrder), MEDIA_METHOD(Mixing, GetStreamZOrder), MEDIA_METHOD(Mixing, SetStreamOutputRect),
    MEDIA_METHOD(Mixing, GetStreamOutputRect),
};
constexpr Method mixer_control2_methods[] = {MEDIA_METHOD(Mixing, SetMixingPrefs), MEDIA_METHOD(Mixing, GetMixingPrefs)};
constexpr Method position_methods[] = {MEDIA_METHOD(Mixing, MapOutputCoordinateToInputStream)};
constexpr Interface control_base{"IMFVideoMixerControl", iid_mixer_control, nullptr, mixer_control_methods};
constexpr Interface processor_type{"IMFVideoProcessor", iid_video_processor, nullptr, processor_methods};
constexpr Interface mixer_bitmap_type{"IMFVideoMixerBitmap", iid_mixer_bitmap, nullptr, mixer_bitmap_methods};
constexpr Interface mixer_control_type{"IMFVideoMixerControl2", iid_mixer_control2, &control_base, mixer_control2_methods};
constexpr Interface position_mapper_type{"IMFVideoPositionMapper", iid_position_mapper, nullptr, position_methods};

} // namespace transmute::win64::media::mf
