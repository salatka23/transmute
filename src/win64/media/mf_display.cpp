#include "win64/media/mf_display.hpp"

#include <algorithm>
#include <cmath>

namespace transmute::win64::media::mf {

void Display::show(Context& x, Picture picture, Time at) {
    shown = std::move(picture);
    shown_at = at;
    ++pictures;
    draw(x);
}
std::span<const Interface* const> Display::faces(const Guid& service) {
    static constexpr const Interface* render[] = {&display_type, &position_mapper_type};
    static constexpr const Interface* mixer[] = {&processor_type, &mixer_bitmap_type, &mixer_control_type, &position_mapper_type};
    if (service == service_render) return render;
    if (service == service_mixer) return mixer;
    return {};
}
bool Display::hidden(const Interface& i) {
    return std::ranges::any_of(std::array{&display_type, &processor_type, &mixer_bitmap_type, &mixer_control_type, &position_mapper_type},
                               [&](const Interface* s) { return s == &i; });
}
const Interface* Display::face(const Guid& service, const Guid& interface) {
    for (const auto* f : faces(service)) if (interface == f->id || (f->base && interface == f->base->id)) return f;
    return nullptr;
}

Rect Display::area(Context& x) const {
    if (target) return *target;
    const Scratch s(x, 16);
    x.memory.write(s, Rect{});
    x.user("GetClientRect", window, s);
    return x.memory.read<Rect>(s);
}
Rect Display::fitted(const Rect& to, Dword w, Dword h) {
    const auto width = to.right - to.left, height = to.bottom - to.top;
    const auto scale = std::min(double(width) / w, double(height) / h);
    const auto iw = Long(std::lround(w * scale)), ih = Long(std::lround(h * scale));
    Rect inner{to.left + (width - iw) / 2, to.top + (height - ih) / 2, 0, 0};
    inner.right = inner.left + iw;
    inner.bottom = inner.top + ih;
    return inner;
}
void Display::draw(Context& x) {
    if (!window || shown.pixels.empty() || !Dword(x.user("IsWindow", window))) return;
    const auto to = area(x);
    if (to.right <= to.left || to.bottom <= to.top) return;
    const auto [w, h] = native(x);
    auto inner = aspect_mode & 1 && w && h ? fitted(to, w, h) : to;
    const auto iw = float(inner.right - inner.left), ih = float(inner.bottom - inner.top);
    inner = {inner.left + Long(std::lround(place.left * iw)), inner.top + Long(std::lround(place.top * ih)), inner.left + Long(std::lround(place.right * iw)),
             inner.top + Long(std::lround(place.bottom * ih))};
    // What GDI cannot do is done here first.
    if (changes_picture() && inner.right > inner.left && inner.bottom > inner.top)
        paint(x, to, inner, compose(shown, source, inner.right - inner.left, inner.bottom - inner.top), Share{});
    else paint(x, to, inner, shown, source);
}
void Display::paint(Context& x, const Rect& to, const Rect& inner, const Picture& image, const Share& part) {
    const Scratch s(x, 64 + 4 * image.pixels.size());
    BitmapHeader header;
    header.width = image.width;
    header.height = -image.height;
    header.bits = 32;
    x.memory.write(s + 64, image.pixels.data(), 4 * image.pixels.size());
    const auto fx = Long(part.left * float(image.width)), fy = Long(part.top * float(image.height));
    const auto fw = Long(std::lround((part.right - part.left) * float(image.width))), fh = Long(std::lround((part.bottom - part.top) * float(image.height)));
    const auto height = image.height;
    const auto dc = x.user("GetDC", window);
    if (!dc) return;
    const auto brush = x.gdi("CreateSolidBrush", border);
    for (const auto& r : {Rect{to.left, to.top, to.right, inner.top}, Rect{to.left, inner.bottom, to.right, to.bottom},
                          Rect{to.left, inner.top, inner.left, inner.bottom}, Rect{inner.right, inner.top, to.right, inner.bottom}}) {
        if (r.left >= r.right || r.top >= r.bottom) continue;
        x.memory.write(s, r);
        x.user("FillRect", dc, s, brush);
    }
    x.gdi("DeleteObject", brush);
    x.memory.write(s, header);
    x.gdi("SetStretchBltMode", dc, 3); // COLORONCOLOR
    // The source rectangle of a top-down bitmap counts from its last row.
    x.gdi("StretchDIBits", dc, inner.left, inner.top, inner.right - inner.left, inner.bottom - inner.top, fx, height - fy - fh, fw, fh, s + 64, Va(s), 0,
          0x00cc0020); // SRCCOPY
    x.user("ReleaseDC", window, dc);
}

static Va put_size(Context& x, unsigned i, std::pair<Dword, Dword> size) { return x.put(i, std::array{size.first, size.second}); }
Va Display::GetNativeVideoSize(Context& x) {
    if (!x.arg(1) && !x.arg(2)) return e_pointer;
    if (closed()) return e_shutdown;
    put_size(x, 1, native(x));
    put_size(x, 2, native(x));
    return s_ok;
}
Va Display::GetIdealVideoSize(Context& x) {
    if (!x.arg(1) && !x.arg(2)) return e_pointer;
    if (closed()) return e_shutdown;
    const auto size = native(x);
    put_size(x, 1, {std::max(size.first / 32, 1u), std::max(size.second / 32, 1u)});
    put_size(x, 2, {Dword(x.user("GetSystemMetrics", 0)), Dword(x.user("GetSystemMetrics", 1))});
    return s_ok;
}
Va Display::SetVideoPosition(Context& x) {
    if (!x.arg(1) && !x.arg(2)) return e_pointer;
    if (x.arg(1)) {
        const auto s = x.memory.read<Share>(x.arg(1));
        if (!(s.left >= 0 && s.top >= 0 && s.right <= 1 && s.bottom <= 1 && s.left < s.right && s.top < s.bottom)) return e_invalid_arg;
        source = s;
    }
    if (x.arg(2)) {
        const auto r = x.memory.read<Rect>(x.arg(2));
        if (r.left > r.right || r.top > r.bottom) return e_invalid_arg;
        target = r;
    }
    draw(x);
    return s_ok;
}
Va Display::GetVideoPosition(Context& x) {
    if (!x.arg(1) || !x.arg(2)) return e_pointer;
    x.put(1, source);
    x.put(2, target.value_or(Rect{}));
    return s_ok;
}
Va Display::SetAspectRatioMode(Context& x) {
    if (x.u32(1) & ~0xfu) return e_invalid_arg;
    aspect_mode = x.u32(1);
    draw(x);
    return s_ok;
}
Va Display::GetAspectRatioMode(Context& x) { return x.put(1, aspect_mode) ? s_ok : e_pointer; }
Va Display::SetVideoWindow(Context& x) {
    if (!Dword(x.user("IsWindow", x.arg(1)))) return e_invalid_arg;
    window = x.arg(1);
    return s_ok;
}
Va Display::GetVideoWindow(Context& x) { return x.put(1, window) ? s_ok : e_pointer; }
Va Display::RepaintVideo(Context& x) { return draw(x), s_ok; }
Va Display::GetCurrentImage(Context& x) {
    if (!x.arg(1) || !x.arg(2) || !x.arg(3)) return e_pointer;
    if (closed()) return e_shutdown;
    if (shown.pixels.empty()) return e_invalid_request;
    BitmapHeader h;
    h.width = shown.width;
    h.height = shown.height;
    h.bits = 32;
    h.image_size = Dword(4 * shown.pixels.size());
    x.put(1, h);
    const auto bits = x.task_alloc(h.image_size);
    for (Long y = 0; y < shown.height; ++y)
        x.memory.write(bits + Va(shown.height - 1 - y) * shown.width * 4, shown.pixels.data() + std::size_t(y) * shown.width, std::size_t(shown.width) * 4);
    x.put(2, bits);
    x.put(3, h.image_size);
    x.put(4, shown_at);
    return s_ok;
}
Va Display::SetBorderColor(Context& x) { return border = x.u32(1), s_ok; }
Va Display::GetBorderColor(Context& x) { return x.put(1, border) ? s_ok : e_pointer; }
Va Display::SetRenderingPrefs(Context& x) { return x.u32(1) & ~0xffu ? e_invalid_arg : (preferences = x.u32(1), s_ok); }
Va Display::GetRenderingPrefs(Context& x) { return x.put(1, preferences) ? s_ok : e_pointer; }
Va Display::SetFullscreen(Context& x) { return full = x.u32(1), s_ok; } // the program sizes its window itself
Va Display::GetFullscreen(Context& x) { return x.put(1, Dword(full)) ? s_ok : e_pointer; }

namespace {
constexpr Guid iid_display_control = guid(0xa490b1e4, 0xab84, 0x4d31, {0xa1, 0xb2, 0x18, 0x1e, 0x03, 0xb1, 0x07, 0x7a});
constexpr Method display_methods[] = {
    MEDIA_METHOD(Display, GetNativeVideoSize), MEDIA_METHOD(Display, GetIdealVideoSize), MEDIA_METHOD(Display, SetVideoPosition),
    MEDIA_METHOD(Display, GetVideoPosition), MEDIA_METHOD(Display, SetAspectRatioMode), MEDIA_METHOD(Display, GetAspectRatioMode),
    MEDIA_METHOD(Display, SetVideoWindow), MEDIA_METHOD(Display, GetVideoWindow), MEDIA_METHOD(Display, RepaintVideo),
    MEDIA_METHOD(Display, GetCurrentImage), MEDIA_METHOD(Display, SetBorderColor), MEDIA_METHOD(Display, GetBorderColor),
    MEDIA_METHOD(Display, SetRenderingPrefs), MEDIA_METHOD(Display, GetRenderingPrefs), MEDIA_METHOD(Display, SetFullscreen),
    MEDIA_METHOD(Display, GetFullscreen),
};
} // namespace
constexpr Interface display_type{"IMFVideoDisplayControl", iid_display_control, nullptr, display_methods};

} // namespace transmute::win64::media::mf
