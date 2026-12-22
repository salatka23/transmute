#include "win64/media/evr.hpp"

#include <algorithm>
#include <cstring>
#include <numeric>

// Samples on Direct3D 9 surfaces, as the mixer and the presenter pass them.
namespace transmute::win64::media::mf {
namespace {

enum : unsigned { surface_device = 3, surface_desc = 12, surface_lock = 13, surface_unlock = 14 }; // IDirect3DSurface9
enum : unsigned { update_surface = 30, render_target_data = 32, plain_surface = 36 };              // IDirect3DDevice9

struct SurfaceBuffer : Object {
    Ptr surface;
    Dword used{};
    std::vector<const Interface*> interfaces() const override;
    void closing(Context&) override { surface.reset(); }
    Va GetCurrentLength(Context& x) { return x.put(1, used) ? s_ok : e_pointer; }
    Va SetCurrentLength(Context& x) { return used = x.u32(1), s_ok; }
    Va GetService(Context& x) {
        if (!x.arg(1) || !x.arg(2) || !x.arg(3)) return e_pointer;
        if (x.id(1) != service_buffer) return e_service;
        return surface ? x.invoke(surface.get(), 0, x.arg(2), x.arg(3)) : Va{e_no_interface};
    }
};
constexpr Method buffer_methods[] = {
    MEDIA_MISSING(Lock), MEDIA_MISSING(Unlock), MEDIA_METHOD(SurfaceBuffer, GetCurrentLength), MEDIA_METHOD(SurfaceBuffer, SetCurrentLength), MEDIA_MISSING(GetMaxLength),
};
constexpr Interface buffer_type{"IMFMediaBuffer.Surface", iid_media_buffer, nullptr, buffer_methods};
constexpr Method service_methods[] = {MEDIA_METHOD(SurfaceBuffer, GetService)};
constexpr Interface service_type{"IMFGetService.Surface", iid_get_service, nullptr, service_methods};
std::vector<const Interface*> SurfaceBuffer::interfaces() const { return {&buffer_type, &service_type}; }

extern const Interface surface_sample_type;
struct SurfaceSample : DesiredSample {
    std::vector<const Interface*> interfaces() const override;
};
constexpr Method surface_sample_methods[] = {
    MEDIA_METHOD(Sample, GetSampleFlags), MEDIA_METHOD(Sample, SetSampleFlags), MEDIA_METHOD(Sample, GetSampleTime), MEDIA_METHOD(Sample, SetSampleTime),
    MEDIA_METHOD(Sample, GetSampleDuration), MEDIA_METHOD(Sample, SetSampleDuration), MEDIA_METHOD(Sample, GetBufferCount), MEDIA_METHOD(Sample, GetBufferByIndex),
    MEDIA_MISSING(ConvertToContiguousBuffer), MEDIA_METHOD(Sample, AddBuffer), MEDIA_METHOD(Sample, RemoveBufferByIndex), MEDIA_METHOD(Sample, RemoveAllBuffers),
    MEDIA_METHOD(Sample, GetTotalLength), MEDIA_MISSING(CopyToBuffer),
};
constexpr Interface surface_sample_type{"IMFSample.Surface", iid_sample, &attributes_type, surface_sample_methods};

constexpr Method desired_methods[] = {
    MEDIA_METHOD(DesiredSample, GetDesiredSampleTimeAndDuration), MEDIA_METHOD(DesiredSample, SetDesiredSampleTimeAndDuration), MEDIA_METHOD(DesiredSample, Clear),
};
constexpr Interface desired_type{"IMFDesiredSample", iid_desired_sample, nullptr, desired_methods};
std::vector<const Interface*> SurfaceSample::interfaces() const { return {&surface_sample_type, &tracked_type, &desired_type}; }

struct Desc { Dword format, type, usage, pool, samples, quality, width, height; }; // D3DSURFACE_DESC

std::optional<Desc> describe(Context& x, Va surface) {
    const Scratch s(x, sizeof(Desc));
    if (failed(Dword(x.invoke(surface, surface_desc, s)))) return {};
    return x.memory.read<Desc>(s);
}
std::optional<std::size_t> mapped_size(const Guid& subtype, std::size_t pitch, std::size_t height) {
    const auto layout = picture_layout(subtype);
    if (!layout) return {};
    const auto first = pitch * height;
    return layout->kind == PictureLayout::semi || layout->kind == PictureLayout::half ? first * 3 / 2 : layout->kind == PictureLayout::twice ? 2 * first : first;
}
// Locks a surface, or a copy of it in system memory, and calls `body` with the start and the pitch.
template<class F> Dword with_pixels(Context& x, Va surface, const Desc& d, bool write, F&& body) {
    const Scratch s(x, 16); // D3DLOCKED_RECT
    const auto lock = [&](Va which) { return Dword(x.invoke(which, surface_lock, s, 0, write ? 0 : 0x10)); }; // D3DLOCK_READONLY
    if (!failed(lock(surface))) {
        body(x.memory.read<Va>(s + 8), x.memory.read<Dword>(s));
        x.invoke(surface, surface_unlock);
        return s_ok;
    }
    if (const auto hr = Dword(x.invoke(surface, surface_device, s)); failed(hr)) return hr;
    const auto device = Ptr::take(x.memory.read<Va>(s));
    if (const auto hr = Dword(x.invoke(device.get(), plain_surface, d.width, d.height, d.format, 2, s, 0)); failed(hr)) return hr; // D3DPOOL_SYSTEMMEM
    const auto copy = Ptr::take(x.memory.read<Va>(s));
    if (!write)
        if (const auto hr = Dword(x.invoke(device.get(), render_target_data, surface, copy.get())); failed(hr)) return hr;
    if (const auto hr = lock(copy.get()); failed(hr)) return hr;
    body(x.memory.read<Va>(s + 8), x.memory.read<Dword>(s));
    x.invoke(copy.get(), surface_unlock);
    return write ? Dword(x.invoke(device.get(), update_surface, copy.get(), 0, surface, 0)) : Dword(s_ok);
}

} // namespace

std::vector<const Interface*> DesiredSample::interfaces() const { return {&sample_type, &tracked_type, &desired_type}; }
Va DesiredSample::GetDesiredSampleTimeAndDuration(Context& x) {
    if (!x.arg(1) || !x.arg(2)) return e_pointer;
    if (!desired) return e_not_available;
    x.put(1, desired->first);
    x.put(2, desired->second);
    return s_ok;
}
Va DesiredSample::SetDesiredSampleTimeAndDuration(Context& x) { return desired = {Time(x.arg(1)), Time(x.arg(2))}, s_ok; }
Va DesiredSample::Clear(Context&) {
    desired.reset(), time.reset(), duration.reset();
    flags = 0;
    items.list.clear();
    return s_ok;
}

Ptr make_surface_sample(Context& x, Va surface) {
    const auto sample = x.core.make<SurfaceSample>();
    const auto buffer = x.core.make<SurfaceBuffer>();
    buffer->surface = Ptr::add(x, surface);
    sample->buffers.push_back(Ptr::take(buffer->pointer(buffer_type)));
    return Ptr::take(sample->pointer(surface_sample_type));
}
Ptr surface_of(Context& x, Va sample) {
    const Scratch s(x, 40);
    x.memory.write<Va>(s, 0);
    if (failed(Dword(x.invoke(sample, 40, 0, s)))) return {}; // GetBufferByIndex
    const auto buffer = Ptr::take(x.memory.read<Va>(s));
    const auto service = buffer ? x.query(buffer.get(), iid_get_service) : Ptr{};
    if (!service) return {};
    x.memory.write<Va>(s, 0);
    x.memory.write(s + 8, service_buffer);
    x.memory.write(s + 24, iid_surface9);
    if (failed(Dword(x.invoke(service.get(), 3, s + 8, s + 24, s)))) return {};
    return Ptr::take(x.memory.read<Va>(s));
}
std::optional<Plane> surface_layout(Context& x, Va surface) {
    const auto d = describe(x, surface);
    if (!d || !convertible(media_guid(d->format))) return {};
    return Plane{media_guid(d->format), d->width, d->height, 0, 0, {}};
}
Dword load_surface(Context& x, Va surface, Surface& out) {
    const auto d = describe(x, surface);
    if (!d) return e_fail;
    out.plane = {media_guid(d->format), d->width, d->height, 0, 0, {}};
    if (!mapped_size(out.plane.subtype, 1, d->height)) return e_media_type;
    return with_pixels(x, surface, *d, false, [&](Va start, Dword pitch) {
        out.plane.stride = pitch;
        out.bytes.resize(*mapped_size(out.plane.subtype, pitch, d->height));
        x.memory.read(start, out.bytes.data(), out.bytes.size());
    });
}
// The rows of `in` may be longer or shorter than those of the surface.
Dword store_surface(Context& x, Va surface, const Surface& in) {
    const auto d = describe(x, surface);
    if (!d) return e_fail;
    if (d->width != in.plane.width || d->height != in.plane.height || media_guid(d->format) != in.plane.subtype || in.plane.stride <= 0) return e_invalid_arg;
    return with_pixels(x, surface, *d, true, [&](Va start, Dword pitch) {
        // Rows of the chroma planes can have half the length.
        const auto layout = picture_layout(in.plane.subtype);
        const bool halved = layout && layout->kind == PictureLayout::half;
        auto stride = std::size_t(in.plane.stride), to_stride = std::size_t(pitch);
        std::size_t from = 0;
        for (std::size_t i = 0; from < in.bytes.size(); ++i) {
            if (halved && i == d->height) stride /= 2, to_stride /= 2;
            x.memory.write(start, in.bytes.data() + from, std::min({stride, to_stride, in.bytes.size() - from}));
            from += stride, start += to_stride;
        }
    });
}

Shown shown_of(const Items& type) {
    const auto [width, height] = halves(type.u64(mt_frame_size).value_or(0));
    Shown shown{{0, 0, width, height}, 0, 0};
    for (const auto* key : {&mt_pan_scan_aperture, &mt_geometric_aperture}) {
        if (key == &mt_pan_scan_aperture && !type.u32(mt_pan_scan, 0)) continue;
        const auto* b = type.blob(*key);
        if (!b || b->size() < 16) continue;
        struct { Word fx; std::int16_t x; Word fy; std::int16_t y; Long width, height; } area; // MFVideoArea
        std::memcpy(&area, b->data(), sizeof area);
        if (area.x < 0 || area.y < 0 || area.width <= 0 || area.height <= 0 || Dword(area.x) + Dword(area.width) > width || Dword(area.y) + Dword(area.height) > height) continue;
        shown.part = {Dword(area.x), Dword(area.y), Dword(area.width), Dword(area.height)};
        break;
    }
    auto [a, b] = halves(type.u64(mt_aspect).value_or(ratio(1, 1)));
    if (!a || !b) a = b = 1;
    const auto across = Va(shown.part.width) * a, down = Va(shown.part.height) * b;
    if (const auto d = std::gcd(across, down)) shown.across = Dword(across / d), shown.down = Dword(down / d);
    return shown;
}

// ---- Exports -----------------------------------------------------------

namespace {

Va sample_from_surface(Context& x) {
    if (!x.arg(1)) return e_pointer;
    x.put(1, make_surface_sample(x, x.arg(0)).detach());
    return s_ok;
}
Va is_yuv(Context& x) {
    constexpr std::array known{fourcc('U', 'Y', 'V', 'Y'), fourcc('Y', 'U', 'Y', '2'), fourcc('A', 'Y', 'U', 'V'), fourcc('I', 'M', 'C', '1'), fourcc('I', 'M', 'C', '2'),
                               fourcc('Y', 'V', '1', '2'), fourcc('N', 'V', '1', '1'), fourcc('N', 'V', '1', '2'), fourcc('Y', '2', '1', '0'), fourcc('Y', '2', '1', '6')};
    return std::ranges::find(known, x.u32(0)) != known.end();
}
constexpr Export exports[] = {
    {"evr.dll", "MFCreateVideoSampleFromSurface", sample_from_surface}, {"evr.dll", "MFIsFormatYUV", is_yuv}, {"mfplat.dll", "MFIsFormatYUV", is_yuv},
};

} // namespace
} // namespace transmute::win64::media::mf

namespace transmute::win64::media {
std::span<const Export> evr_surface_exports() { return mf::exports; }
} // namespace transmute::win64::media
