#include "win64/media/ds_video_renderer.hpp"
#include "win64/media/player.hpp"

#include <cmath>
#include <cstring>

// The video mixing renderers 7 and 9. They show pictures in a window of their
// own, in one of the program, or hand them to the program in surfaces that it
// allocates. The mixer has one stream; pins for more are there, but take no
// connection.
namespace transmute::win64::media::ds {
namespace {

constexpr Guid class_alloc_presenter = guid(0x99d54f63, 0x1a69, 0x41ae, {0xaa, 0x4d, 0xc9, 0x76, 0xeb, 0x3f, 0x07, 0x13});

constexpr Dword e_no_mixer = vfw_error(0x296), e_no_presenter = vfw_error(0x297), e_no_deinterlace = vfw_error(0x298), e_no_proc_amp = vfw_error(0x299),
                e_no_protection = vfw_error(0x29b), e_ddraw_caps = vfw_error(0x273);

enum : Dword { mode_windowed = 1, mode_windowless = 2, mode_renderless = 4 };
constexpr Dword max_streams = 16;
constexpr Dword d3d_invalid_call = 0x8876086c;

enum : Dword { d3d_r8g8b8 = 20, d3d_a8r8g8b8 = 21, d3d_x8r8g8b8 = 22, d3d_r5g6b5 = 23, d3d_x1r5g5b5 = 24, d3d_a1r5g5b5 = 25, d3d_a4r4g4b4 = 26 };
enum : unsigned { // methods of Direct3D 9 and DirectDraw 7
    device_display_mode = 8, device_create_texture = 23, device_create_target = 28, device_update_surface = 30, device_create_plain = 36,
    texture_level = 18, surface9_desc = 12, surface9_lock = 13, surface9_unlock = 14,
    ddraw_create_surface = 6, ddraw_codes = 13, ddraw_cooperate = 20, surface7_attached = 12, surface7_desc = 22, surface7_lock = 25, surface7_unlock = 32,
};
enum : Dword { alloc_target = 1, alloc_texture = 4, alloc_plain = 8 }; // VMR9AllocFlag
enum : Dword { sample_sync = 1, sample_time_valid = 8 };

constexpr Guid argb1555 = guid(0x297c55af, 0xe209, 0x4cb3, {0xb7, 0x57, 0xc7, 0x6d, 0x6b, 0x9c, 0x88, 0xa8});
constexpr Guid argb4444 = guid(0x6e6415e6, 0x5c24, 0x425f, {0x93, 0xcd, 0x80, 0x10, 0x2b, 0x3d, 0x1c, 0xca});
constexpr Guid argb32 = guid(0x773c9ac0, 0x3274, 0x11d0, {0xb7, 0x24, 0x00, 0xaa, 0x00, 0x6c, 0x1a, 0x01});
constexpr Guid yuv(const char (&c)[5]) { return media_guid(fourcc(c[0], c[1], c[2], c[3])); }

// The formats, and how surfaces and bitmaps have them.
struct Kind { Guid sub; Word bits; Dword d3d, compression; };
const Kind* kind_of(const Guid& sub) {
    static constexpr Kind kinds[] = {
        {rgb32, 32, d3d_x8r8g8b8, bi_rgb}, {argb32, 32, d3d_a8r8g8b8, bi_rgb}, {rgb24, 24, d3d_r8g8b8, bi_rgb}, {rgb565, 16, d3d_r5g6b5, bi_bitfields},
        {rgb555, 16, d3d_x1r5g5b5, bi_rgb}, {argb1555, 16, d3d_a1r5g5b5, bi_rgb}, {argb4444, 16, d3d_a4r4g4b4, bi_bitfields},
        {yuv("NV12"), 12, fourcc('N', 'V', '1', '2'), fourcc('N', 'V', '1', '2')}, {yuv("YV12"), 12, fourcc('Y', 'V', '1', '2'), fourcc('Y', 'V', '1', '2')},
        {yuv("YUY2"), 16, fourcc('Y', 'U', 'Y', '2'), fourcc('Y', 'U', 'Y', '2')}, {yuv("UYVY"), 16, fourcc('U', 'Y', 'V', 'Y'), fourcc('U', 'Y', 'V', 'Y')}};
    const auto it = std::ranges::find(kinds, sub, &Kind::sub);
    return it == std::end(kinds) ? nullptr : it;
}
// The subtype decides, whatever depth the header has.
} // namespace
std::optional<PictureReader> open_kind(const Format& f) {
    const auto v = VideoFormat::parse(f);
    const auto* k = kind_of(f.sub);
    if (f.major != major_video || !v || !k) return {};
    PictureReader r;
    r.bitmap.h = v->bitmap;
    r.bitmap.h.bits = k->bits;
    r.bitmap.h.compression = k->compression;
    if (!sane(r.bitmap.h)) return {};
    if (k->compression > bi_bitfields) r.sub = media_guid(k->compression);
    else if (k->sub == rgb565) r.bitmap.masks = {0xf800, 0x07e0, 0x001f};
    else if (k->sub == argb4444) r.bitmap.masks = {0x0f00, 0x00f0, 0x000f};
    return r;
}
namespace {
// Puts the bits of a sample into a surface, the top row first.
void copy_rows(Context& x, const PictureReader& r, std::span<const Byte> bits, Va to, std::ptrdiff_t pitch) {
    const auto& h = r.bitmap.h;
    const auto width = std::size_t(h.width), height = std::size_t(rows(h));
    std::size_t at = 0;
    const auto plane = [&](std::size_t row, std::size_t stride, std::size_t count, std::ptrdiff_t step, bool flipped) {
        for (std::size_t i = 0; i < count && at + stride * count <= bits.size(); ++i)
            x.memory.write(to + step * (flipped ? count - 1 - i : i), bits.data() + at + i * stride, std::min<std::size_t>(row, std::size_t(std::abs(step))));
        at += stride * count;
        to += step * std::ptrdiff_t(count);
    };
    if (h.bits != 12) return plane(width * h.bits / 8, row_bytes(h.width, h.bits), height, pitch, r.sub == null_guid && h.height > 0);
    plane(width, width, height, pitch, false);
    if (h.compression == fourcc('N', 'V', '1', '2')) return plane(width, width, height / 2, pitch, false);
    plane(width / 2, width / 2, height / 2, pitch / 2, false);
    plane(width / 2, width / 2, height / 2, pitch / 2, false);
}

struct Size { Long width{}, height{}; };
struct NormalRect { float left{}, top{}, right{1}, bottom{1}; };

struct AllocationInfo9 {
    Dword flags{}, width{}, height{}, format{}, pool{}, buffers{};
    Size aspect, native;
};
static_assert(sizeof(AllocationInfo9) == 40);
struct AllocationInfo7 {
    Va flags{}, header{}, pixel_format{};
    Size aspect;
    Dword least{}, most{}, interlace{};
    Size native;
};
static_assert(sizeof(AllocationInfo7) == 56);
struct PresentationInfo {
    Va flags{}, surface{};
    Time start{}, stop{};
    Size aspect;
    Rect source, target;
    Dword more{}, interlace{};
};
static_assert(sizeof(PresentationInfo) == 80);

struct AlphaBitmap {
    Va flags{}, dc{}, surface{};
    Rect source;
    NormalRect target;
    float alpha{1};
    Dword key{};
};
static_assert(sizeof(AlphaBitmap) == 64);

struct SurfaceDesc7 {
    Dword size{136}, flags{}, height{}, width{}, pitch{}, back_buffers{}, levels{}, alpha{}, reserved{};
    Va bits{};
    Dword keys[8]{};
    Dword pixel_size{32}, pixel_flags{}, pixel_code{}, pixel_bits{}, red{}, green{}, blue{}, alpha_mask{};
    Dword caps[4]{}, stage{};
};
static_assert(sizeof(SurfaceDesc7) == 136);

extern const Interface accelerator_type, protection_type, vmr_flags_type, aspect7_type, aspect9_type, deinterlace7_type, deinterlace9_type, config7_type, config9_type,
    bitmap7_type, bitmap9_type, monitor7_type, monitor9_type, mixer7_type, mixer9_type, windowless7_type, windowless9_type, notify7_type, notify9_type;

struct Vmr;

struct VmrInput : VideoInput {
    bool spare{}; // beyond the one stream
    VmrInput(std::u16string n, bool s) : VideoInput(std::move(n)), spare(s) {}
    std::vector<const Interface*> interfaces() const override { return {&pin_type, &input_type, &quality_type, &overlay_type, &accelerator_type}; }
    Dword accept(Context& x, const Format& f) override { return spare ? s_false : VideoInput::accept(x, f); }

    // Samples come only in memory that this end allocates.
    Va GetAllocator(Context& x) override;
    Va NotifyAllocator(Context& x) override { return allocator && x.arg(1) == allocator.get() ? s_ok : e_fail; }

    // IAMVideoAccelerator: decoders do all the work.
    Va GetVideoAcceleratorGUIDs(Context& x) { return x.put(1, Dword{}) ? s_ok : e_pointer; }
    Va NoAccelerator(Context&) { return e_not_impl; }
};

// What the allocator-presenter of a program talks to. It does not keep the filter.
struct SurfaceNotify : Object {
    std::weak_ptr<Object> filter;
    const Interface* type{};
    std::vector<const Interface*> interfaces() const override { return {type}; }
    Va query_other(Context& x, const Guid& id, Va out) override {
        const auto f = filter.lock();
        return f ? Va(f->query(x, id, out)) : Va(e_no_interface);
    }
    template<Va (Vmr::*F)(Context&)> Va pass(Context& x);
};

struct Vmr : VideoRenderer {
    const bool nine;
    Dword mode{mode_windowed};
    bool mode_chosen{};
    Dword streams{}; // of the mixer, or none
    std::vector<std::shared_ptr<VmrInput>> spares;
    Dword prefs{}, mixing_prefs{}, deinterlacing{1}, background{}, aspect_mode{};
    std::array<float, max_streams> alphas;
    std::array<Dword, max_streams> orders{};
    std::array<NormalRect, max_streams> places{};

    // Windowless.
    Va clip{};
    Area place;

    // Renderless.
    std::weak_ptr<Object> notifier;
    Va cookie{};
    Ptr allocator, presenter, device, staging;
    std::vector<Ptr> surfaces;
    std::size_t next{};
    Dword surface_format{};
    Long wanted_buffers{};
    bool terminated{true}, presenting{};

    // The bitmap that the mixer puts on top.
    AlphaBitmap over;
    Picture over_picture;
    Picture mixed;
    bool remix{true};

    explicit Vmr(bool n) : nine(n) {
        class_id = nine ? class_vmr9 : class_vmr7;
        mixing_prefs = nine ? 0x1015 : 0x115; // no decimation, aspect ratio adjusted, bilinear, RGB
        alphas.fill(1);
    }
    void setup(Context& x) {
        in = add_pin<VmrInput>(x, u"VMR Input0", false);
        arrival = x.make_event(true);
        change = x.make_event(false);
        create_window(x, shared_from_this());
    }
    void closing(Context& x) override {
        VideoRenderer::closing(x);
        terminate(x);
        allocator.reset(), presenter.reset(), device.reset(), staging.reset();
    }

    std::vector<const Interface*> interfaces() const override {
        std::vector<const Interface*> list{&filter_type, &basic_video2_type, &video_window_type, &passing_seeking_type, &position_type, &filter_quality_type,
                                           &quality_properties_type, &property_set_type, &protection_type, &vmr_flags_type};
        if (nine) list.insert(list.end(), {&aspect9_type, &deinterlace9_type, &config9_type, &bitmap9_type, &monitor9_type, &mixer9_type, &windowless9_type});
        else list.insert(list.end(), {&aspect7_type, &deinterlace7_type, &config7_type, &bitmap7_type, &monitor7_type, &mixer7_type, &windowless7_type});
        return list;
    }
    bool offers(const Interface& i) const override {
        if (&i == &basic_video2_type || &i == &video_window_type) return mode == mode_windowed;
        if (&i == &windowless7_type || &i == &windowless9_type) return mode == mode_windowless;
        if (&i == &monitor7_type || &i == &monitor9_type) return mode != mode_renderless;
        if (&i == &mixer7_type || &i == &mixer9_type) return streams != 0;
        return true;
    }
    Va query_other(Context& x, const Guid& id, Va out) override {
        const auto& type = nine ? notify9_type : notify7_type;
        if (mode != mode_renderless || id != type.id) return e_no_interface;
        if (const auto n = notifier.lock()) return n->query(x, id, out);
        auto n = std::make_shared<SurfaceNotify>();
        n->filter = weak_from_this();
        n->type = &type;
        x.core.adopt(n);
        notifier = n;
        return x.give(out, n, type);
    }

    Dword takes(Context& x, const Format& f) override {
        // Surfaces of the program get the bits as they are.
        if (const auto* k = kind_of(f.sub); !nine && mode == mode_renderless && !streams && device && k && k->compression > bi_bitfields && !drawable(x, k->compression)) return s_false;
        return (f.kind == format_video || f.kind == format_video2) && open(f) ? s_ok : s_false;
    }
    bool drawable(Context& x, Dword code) {
        const auto d = Ptr::add(x, device.get());
        Scratch cells(x, 264);
        x.memory.write(cells, Dword{64});
        if (failed(Dword(x.invoke(d.get(), ddraw_codes, cells, cells + 8)))) return false;
        for (Dword i = 0, n = std::min(x.memory.read<Dword>(cells), 64u); i < n; ++i) if (x.memory.read<Dword>(cells + 8 + 4 * i) == code) return true;
        return false;
    }
    std::optional<PictureReader> open(const Format& f) const {
        // For version 7 the header decides, for what has all of the colors in it.
        const auto v = VideoFormat::parse(f);
        if (nine || !v || v->bitmap.compression != bi_rgb || (v->bitmap.bits < 24 && (v->bitmap.bits || f.sub != null_guid)) || f.sub == rgb8) return open_kind(f);
        auto g = f;
        g.sub = v->bitmap.bits == 24 ? rgb24 : rgb32;
        return open_kind(g);
    }
    Dword ideal_size(Context& x, bool greatest, Long& width, Long& height) override {
        if (state == State::stopped) return e_wrong_state;
        width = height = 1;
        if (greatest) width += Long(x.user("GetSystemMetrics", 0)), height += Long(x.user("GetSystemMetrics", 1));
        return s_ok;
    }
    Dword taken(Context& x) override {
        if (mode == mode_renderless && !allocator) return e_no_presenter;
        reader = open(in->format);
        if (!reader) return e_type_not_accepted;
        const auto before = video;
        connected_as(x, in->format);
        remix = true;
        const bool same = before && before->bitmap.width == video->bitmap.width && rows(before->bitmap) == rows(video->bitmap);
        if (same) return s_ok;
        bits.clear(), shown = {}, stale = false;
        if (state != State::stopped) notify(x, ec_video_size, Dword(video_width()) | Dword(video_height()) << 16, 0);
        return s_ok;
    }
    void lost(Context& x) override {
        VideoRenderer::lost(x);
        bits.clear(), shown = {}, stale = false;
        terminate(x);
        staging.reset();
    }
    // The last picture stays until there is another.
    void forget() override { TimedRenderer::forget(); }
    Dword refused(Dword hr) const override { return hr; }

    Dword begin(Context& x) override {
        const auto hr = VideoRenderer::begin(x);
        if (presenter && !std::exchange(presenting, true)) x.invoke(presenter.get(), 3, cookie);
        return hr;
    }
    void end(Context& x) override {
        VideoRenderer::end(x);
        if (std::exchange(presenting, false) && presenter) x.invoke(presenter.get(), 4, cookie);
    }
    Dword arrived_sample(Context& x, SampleInfo& info) override {
        remix = true;
        return VideoRenderer::arrived_sample(x, info);
    }
    void present(Context& x, const SampleInfo& info) override {
        if (mode == mode_renderless) return present_surface(x, info);
        if (mode == mode_windowed) return draw(x);
        repaint(x);
    }

    // ---- The mixer ----

    Size aspect() const {
        if (!video) return {};
        const auto& t = video->target;
        if (video->aspect && video->aspect->first && video->aspect->second) return {Long(video->aspect->first), Long(video->aspect->second)};
        if (t[2] > t[0] && t[3] > t[1]) return {t[2] - t[0], t[3] - t[1]};
        return {video_width(), video_height()};
    }
    Area fitted(const Area& to) const override {
        const auto a = aspect();
        if (!aspect_mode || a.width <= 0 || a.height <= 0 || to.width <= 0 || to.height <= 0) return to;
        auto r = to;
        if (std::int64_t(to.width) * a.height > std::int64_t(to.height) * a.width) r.width = Long(std::int64_t(to.height) * a.width / a.height);
        else r.height = Long(std::int64_t(to.width) * a.height / a.width);
        r.x += (to.width - r.width) / 2, r.y += (to.height - r.height) / 2;
        return r;
    }
    // Draws `from` over `to`, where it is not of the key colour.
    static void blend(Picture& to, const Picture& from, const NormalRect& where, float alpha, std::optional<Dword> key) {
        const auto w = to.width, h = to.height;
        const auto left = Long(std::lround(where.left * float(w))), right = Long(std::lround(where.right * float(w)));
        const auto top = Long(std::lround(where.top * float(h))), bottom = Long(std::lround(where.bottom * float(h)));
        if (right <= left || bottom <= top || from.width <= 0) return;
        const auto weight = Dword(std::clamp(alpha, 0.0f, 1.0f) * 256);
        for (auto y = std::max(top, Long{}); y < std::min(bottom, h); ++y)
            for (auto x = std::max(left, Long{}); x < std::min(right, w); ++x) {
                const auto c = from.at(Long(std::int64_t(x - left) * from.width / (right - left)), Long(std::int64_t(y - top) * from.height / (bottom - top)));
                if (key && (c & 0xffffff) == *key) continue;
                auto& d = to.pixels[std::size_t(y) * w + x];
                Dword sum = 0;
                for (int i = 0; i < 24; i += 8) sum |= (((c >> i & 0xff) * weight + (d >> i & 0xff) * (256 - weight)) >> 8 & 0xff) << i;
                d = sum;
            }
    }
    static Dword swapped(Dword color) { return (color & 0xff) << 16 | (color & 0xff00) | (color >> 16 & 0xff); } // COLORREF
    const Picture* picture() override {
        const auto* p = VideoRenderer::picture();
        const auto& r = places[0];
        const bool plain = alphas[0] >= 1 && r.left == 0 && r.top == 0 && r.right == 1 && r.bottom == 1 && !over_picture.width;
        if (!p || !streams || plain) return p;
        if (!std::exchange(remix, false)) return &mixed;
        mixed = Picture(p->width, p->height);
        std::ranges::fill(mixed.pixels, swapped(background));
        blend(mixed, *p, r, alphas[0], {});
        if (over_picture.width) blend(mixed, over_picture, over.target, over.alpha, over.flags & 8 ? std::optional(swapped(over.key)) : std::nullopt);
        return &mixed;
    }
    // The picture as a bitmap of 32 bits, black when there was none.
    std::vector<Byte> image() {
        BitmapHeader h;
        h.width = video_width(), h.height = video_height();
        h.bits = 32;
        h.image_size = Dword(image_bytes(h));
        std::vector<Byte> out(sizeof h + h.image_size);
        std::memcpy(out.data(), &h, sizeof h);
        Dib format;
        format.h = h;
        if (const auto* p = picture()) p->store(format, std::span(out).subspan(sizeof h));
        return out;
    }
    Dword current_image(Context& x, Va size, Va out) override {
        const auto data = image();
        if (!out) return x.memory.write(size, Dword(data.size())), s_ok;
        // As much as there is room for.
        const auto count = std::min<std::size_t>(x.memory.read<Dword>(size), data.size());
        x.memory.write(size, Dword(count));
        x.memory.write(out, data.data(), count);
        return s_ok;
    }

    // ---- IVMRFilterConfig ----

    Va SetImageCompositor(Context&) { return e_not_impl; }
    void mix(Context& x, Dword n) {
        streams = n;
        for (Dword i = 1; i < n; ++i) spares.push_back(add_pin<VmrInput>(x, u"VMR Input" + std::u16string(i > 9 ? u"1" : u"") + char16_t(u'0' + i % 10), true));
    }
    Va SetNumberOfStreams(Context& x) {
        if (!x.u32(1) || x.u32(1) > max_streams) return e_invalid_arg;
        if (streams || in->connected()) return e_wrong_state;
        return mix(x, x.u32(1)), s_ok;
    }
    Va GetNumberOfStreams(Context& x) {
        if (!x.arg(1)) return e_pointer;
        if (!streams) return e_no_mixer;
        x.put(1, streams);
        return s_ok;
    }
    Va SetRenderingPrefs(Context& x) {
        if (x.u32(1) & ~(nine ? 1u : 0x3fu)) return e_invalid_arg;
        return prefs = x.u32(1), s_ok;
    }
    Va GetRenderingPrefs(Context& x) { return x.put(1, prefs) ? s_ok : e_pointer; }
    Va SetRenderingMode(Context& x) {
        const auto m = x.u32(1);
        if (m != mode_windowed && m != mode_windowless && m != mode_renderless) return e_invalid_arg;
        if (mode_chosen || in->connected()) return e_wrong_state;
        mode_chosen = true;
        mode = m;
        if (m != mode_windowed) destroy_window(x);
        return s_ok;
    }
    Va GetRenderingMode(Context& x) { return x.put(1, mode) ? s_ok : e_pointer; }

    // ---- IVMRMixerControl ----

    bool stream(Context& x) const { return x.u32(1) < streams; }
    void changed(Context& x) {
        remix = true;
        if (mode == mode_windowed) draw(x);
        else if (mode == mode_windowless) repaint(x);
    }
    Va SetAlpha(Context& x) {
        const auto a = x.call.fp<float>(2);
        if (!stream(x) || !(a >= 0 && a <= 1)) return e_invalid_arg;
        alphas[x.u32(1)] = a;
        return changed(x), s_ok;
    }
    template<class T> Va of_stream(Context& x, const std::array<T, max_streams>& all) {
        if (!stream(x)) return e_invalid_arg;
        return x.put(2, all[x.u32(1)]) ? s_ok : e_pointer;
    }
    Va GetAlpha(Context& x) { return of_stream(x, alphas); }
    Va SetZOrder(Context& x) { return stream(x) ? orders[x.u32(1)] = x.u32(2), s_ok : e_invalid_arg; }
    Va GetZOrder(Context& x) { return of_stream(x, orders); }
    Va SetOutputRect(Context& x) {
        if (!x.arg(2)) return e_pointer;
        if (!stream(x)) return e_invalid_arg;
        places[x.u32(1)] = x.memory.read<NormalRect>(x.arg(2));
        return changed(x), s_ok;
    }
    Va GetOutputRect(Context& x) { return of_stream(x, places); }
    Va SetBackgroundClr(Context& x) { return background = x.u32(1), changed(x), s_ok; }
    Va GetBackgroundClr(Context& x) { return x.put(1, background) ? s_ok : e_pointer; }
    Va SetMixingPrefs(Context& x) { return mixing_prefs = x.u32(1), s_ok; }
    Va GetMixingPrefs(Context& x) { return x.put(1, mixing_prefs) ? s_ok : e_pointer; }
    Va NoProcAmp(Context&) { return e_no_proc_amp; }

    // ---- IVMRMixerBitmap ----

    Va SetAlphaBitmap(Context& x) {
        if (!streams) return e_no_mixer;
        if (!x.arg(1)) return e_pointer;
        const auto b = x.memory.read<AlphaBitmap>(x.arg(1));
        if (Dword(b.flags) & 1) return over_picture = {}, over = {}, changed(x), s_ok;
        if (!(Dword(b.flags) & 2) || !b.dc) return e_not_impl; // surfaces are not read
        const auto width = b.source.right - b.source.left, height = b.source.bottom - b.source.top;
        if (width <= 0 || height <= 0 || width > 16384 || height > 16384) return e_invalid_arg;
        BitmapHeader h;
        h.width = width, h.height = -height;
        h.bits = 32;
        const Scratch s(x, sizeof h + 8);
        x.memory.write(s, h);
        const auto dc = x.gdi("CreateCompatibleDC", b.dc);
        const auto bitmap = x.gdi("CreateDIBSection", dc, s, 0, s + sizeof h, 0, 0);
        const auto data = bitmap ? x.memory.read<Va>(s + sizeof h) : 0;
        Picture p(width, height);
        if (data) {
            const auto old = x.gdi("SelectObject", dc, bitmap);
            x.gdi("BitBlt", dc, 0, 0, width, height, b.dc, b.source.left, b.source.top, 0x00cc0020);
            x.gdi("GdiFlush");
            x.memory.read(data, p.pixels.data(), 4 * p.pixels.size());
            x.gdi("SelectObject", dc, old);
        }
        if (bitmap) x.gdi("DeleteObject", bitmap);
        x.gdi("DeleteDC", dc);
        if (!data) return e_out_of_memory;
        over = b, over.dc = over.surface = 0;
        over_picture = std::move(p);
        return changed(x), s_ok;
    }
    Va UpdateAlphaBitmapParameters(Context& x) {
        if (!streams) return e_no_mixer;
        if (!x.arg(1)) return e_pointer;
        const auto b = x.memory.read<AlphaBitmap>(x.arg(1));
        if (Dword(b.flags) & 1) over_picture = {};
        over.target = b.target, over.alpha = b.alpha, over.key = b.key;
        over.flags = (over.flags & ~Va{8}) | (b.flags & 8);
        return changed(x), s_ok;
    }
    Va GetAlphaBitmapParameters(Context& x) {
        if (!streams) return e_no_mixer;
        return x.put(1, over) ? s_ok : e_pointer;
    }

    // ---- IVMRAspectRatioControl, IVMRDeinterlaceControl, IVMRMonitorConfig ----

    Va GetAspectRatioMode(Context& x) { return x.put(1, aspect_mode) ? s_ok : e_pointer; }
    Va SetAspectRatioMode(Context& x) {
        if (x.u32(1) > 1) return e_invalid_arg;
        aspect_mode = x.u32(1);
        return changed(x), s_ok;
    }
    Va GetNumberOfDeinterlaceModes(Context& x) {
        if (!x.arg(1) || !x.arg(2)) return e_pointer;
        x.put(2, Dword{});
        return e_no_deinterlace;
    }
    Va NoDeinterlacing(Context&) { return e_no_deinterlace; }
    Va GetDeinterlacePrefs(Context& x) { return x.put(1, deinterlacing) ? s_ok : e_pointer; }
    Va SetDeinterlacePrefs(Context& x) {
        if (!x.u32(1) || x.u32(1) & ~7u) return e_invalid_arg;
        return deinterlacing = x.u32(1), s_ok;
    }

    // There is one monitor. Version 7 names it by a GUID that may be missing.
    Va SetMonitor(Context& x) {
        if (nine) return x.u32(1) ? e_invalid_arg : s_ok;
        return !x.arg(1) ? e_pointer : x.memory.read<Va>(x.arg(1)) ? e_invalid_arg : s_ok;
    }
    Va GetMonitor(Context& x) {
        const bool good = nine ? x.put(1, Dword{}) : x.put(1, std::array<Va, 3>{});
        return good ? s_ok : e_pointer;
    }
    Va GetAvailableMonitors(Context& x) {
        const auto out = x.arg(1);
        if (!x.arg(3)) return e_pointer;
        x.put(3, Dword{1});
        if (!out) return s_ok;
        if (!x.u32(2)) return e_invalid_arg;
        const auto handle = x.user("MonitorFromPoint", 0, 1); // the primary one
        Scratch info(x, 104);
        x.memory.write(info, Dword{104});
        x.user("GetMonitorInfoW", handle, info);
        // The identifier, rectangle, handle and flags, then the name and a description.
        const auto rectangle = nine ? 4u : 24u, names = nine ? 36u : 52u, description = nine ? 1024u : 512u;
        const auto size = (names + 64 + description + 7) / 8 * 8 + 24;
        std::vector<Byte> data(size);
        std::array<Byte, 64> name;
        x.memory.read(info + 40, name.data(), name.size());
        const auto rect = x.memory.read<Rect>(info + 4);
        const auto flags = x.memory.read<Dword>(info + 36);
        const auto handle_at = nine ? 24u : 40u;
        std::memcpy(&data[rectangle], &rect, 16);
        std::memcpy(&data[handle_at], &handle, 8);
        std::memcpy(&data[handle_at + 8], &flags, 4);
        std::memcpy(&data[handle_at + 12], name.data(), name.size());
        std::memcpy(&data[handle_at + 76], u"Display", 14);
        x.memory.write(out, data.data(), data.size());
        return s_ok;
    }

    Va NoProtection(Context&) { return e_no_protection; }
    Va GetMiscFlags(Context&) { return 1; } // AM_FILTER_MISC_FLAGS_IS_RENDERER

    // ---- IVMRWindowlessControl ----

    void repaint(Context& x) {
        if (!clip || !Dword(x.user("IsWindowVisible", clip))) return;
        const auto dc = x.user("GetDC", clip);
        if (!dc) return;
        paint_at(x, dc);
        x.user("ReleaseDC", clip, dc);
    }
    void paint_at(Context& x, Va dc) {
        if (place.width > 0 && place.height > 0) draw(x, dc, place, place);
    }
    Va GetNativeVideoSize(Context& x) {
        if (!x.arg(1) || !x.arg(2)) return e_pointer;
        x.put(1, video_width()), x.put(2, video_height());
        x.put(3, aspect().width), x.put(4, aspect().height);
        return s_ok;
    }
    Va GetMinIdealVideoSize(Context& x) { return x.put(1, 1) && x.put(2, 1) ? s_ok : e_pointer; }
    Va GetMaxIdealVideoSize(Context& x) { return x.put(1, 16384) && x.put(2, 16384) ? s_ok : e_pointer; }
    Va SetVideoPosition(Context& x) {
        const auto area = [&](unsigned i) {
            const auto r = x.memory.read<Rect>(x.arg(i));
            return Area{r.left, r.top, r.right - r.left, r.bottom - r.top};
        };
        if (x.arg(1)) source = area(1);
        if (x.arg(2)) place = area(2);
        return repaint(x), s_ok;
    }
    Va GetVideoPosition(Context& x) {
        const auto rect = [](const Area& a) { return Rect{a.x, a.y, a.x + a.width, a.y + a.height}; };
        x.put(1, rect(source)), x.put(2, rect(place));
        return s_ok;
    }
    Va SetVideoClippingWindow(Context& x) {
        if (!x.arg(1) || !Dword(x.user("IsWindow", x.arg(1)))) return e_invalid_arg;
        if (in->connected()) return e_wrong_state;
        clip = x.arg(1);
        // Without a number of streams it is the mixer that shows them.
        if (!streams) mix(x, 4);
        return s_ok;
    }
    Va RepaintVideo(Context& x) {
        if (!x.arg(1) || !x.arg(2)) return e_invalid_arg;
        if (x.arg(1) != clip) return e_invalid_arg;
        return paint_at(x, x.arg(2)), s_ok;
    }
    Va DisplayModeChanged(Context&) { return s_ok; }
    Va GetCurrentDib(Context& x) {
        if (!x.arg(1)) return e_pointer;
        if (!video) return e_not_connected;
        const auto data = image();
        const auto out = x.task_alloc(data.size());
        x.memory.write(x.arg(1), out);
        if (!out) return e_out_of_memory;
        x.memory.write(out, data.data(), data.size());
        return s_ok;
    }
    Va SetFrameColor(Context& x) { return border = x.u32(1), repaint(x), s_ok; }
    Va GetFrameColor(Context& x) { return x.put(1, border) ? s_ok : e_pointer; }
    Va NoColorKey(Context&) { return e_not_impl; } // there is no overlay

    // ---- Surfaces of the program ----

    void terminate(Context& x) {
        if (std::exchange(terminated, true) || !allocator) return;
        surfaces.clear();
        x.settle();
        x.invoke(allocator.get(), 4, cookie);
    }
    // The properties of the samples are known.
    Dword sized(Context& x, const Properties& p) {
        if (mode != mode_renderless) return s_ok;
        if (!allocator || (nine && !device)) return e_no_presenter;
        wanted_buffers = streams ? 1 : p.count;
        return allocate(x);
    }
    Dword allocate(Context& x) {
        terminate(x);
        next = 0;
        return nine ? allocate9(x) : allocate7(x);
    }
    Dword allocate9(Context& x) {
        const auto* k = kind_of(in->format.sub);
        AllocationInfo9 info{0, Dword(video_width()), Dword(video_height()), streams || !k ? Dword(d3d_x8r8g8b8) : k->d3d, 0, Dword(wanted_buffers), aspect(), {video_width(), video_height()}};
        // Video in its own format fits a plain surface, the others a texture as well.
        const std::vector<Dword> choices = streams ? std::vector<Dword>{alloc_target} : k && k->compression > bi_bitfields ? std::vector<Dword>{alloc_plain, alloc_texture}
                                                                                                                         : std::vector<Dword>{alloc_texture, alloc_plain};
        const auto keep = Ptr::add(x, allocator.get());
        Scratch cells(x, 64);
        Dword hr = e_fail;
        for (const auto flags : choices) {
            info.flags = flags;
            x.memory.write(cells, info);
            x.memory.write(cells + 48, info.buffers);
            terminated = false;
            hr = Dword(x.invoke(keep.get(), 3, cookie, cells, cells + 48));
            if (!failed(hr)) break;
        }
        if (failed(hr)) return hr;
        surface_format = x.memory.read<AllocationInfo9>(cells).format;
        const auto count = std::min(x.memory.read<Dword>(cells + 48), 64u);
        for (Dword i = 0; i < count; ++i) {
            x.memory.write(cells + 56, Va{});
            hr = Dword(x.invoke(keep.get(), 5, cookie, i, 0, cells + 56));
            const auto s = x.memory.read<Va>(cells + 56);
            if (failed(hr) || !s) return terminate(x), failed(hr) ? hr : e_fail;
            surfaces.push_back(Ptr::take(s));
        }
        return surfaces.empty() ? terminate(x), e_fail : s_ok;
    }
    Dword allocate7(Context& x) {
        auto header = video->header();
        header.resize(std::max<std::size_t>(header.size(), 40));
        if (streams) { // the mixer has one format
            BitmapHeader h;
            h.width = video_width(), h.height = video_height(), h.bits = 32;
            std::memcpy(header.data(), &h, sizeof h);
        }
        constexpr Dword directed_flip = 0x10, allow_memory = 4;
        Scratch cells(x, 80 + header.size());
        x.memory.write(cells + 80, header.data(), header.size());
        AllocationInfo7 info{directed_flip | allow_memory, cells + 80, 0, aspect(), Dword(wanted_buffers), Dword(wanted_buffers), 0, {video_width(), video_height()}};
        x.memory.write(cells, info);
        x.memory.write(cells + 56, Dword(wanted_buffers));
        x.memory.write(cells + 64, Va{});
        const auto keep = Ptr::add(x, allocator.get());
        terminated = false;
        const auto hr = Dword(x.invoke(keep.get(), 3, cookie, cells, cells + 56, cells + 64));
        const auto front = x.memory.read<Va>(cells + 64);
        if (failed(hr) || !front) return terminated = true, failed(hr) ? hr : e_fail;
        // The buffers behind the first one. That one is on display, if any is.
        const auto count = std::min(x.memory.read<Dword>(cells + 56), 64u);
        surfaces.push_back(Ptr::add(x, front));
        for (Dword i = 1; i < count; ++i) {
            constexpr Dword flip = 0x10;
            x.memory.write(cells, std::array<Dword, 4>{flip});
            x.memory.write(cells + 64, Va{});
            if (failed(Dword(x.invoke(surfaces.back().get(), surface7_attached, cells, cells + 64)))) break;
            surfaces.push_back(Ptr::take(x.memory.read<Va>(cells + 64)));
        }
        return s_ok;
    }

    // Writes the picture, or the bits as they came, to locked memory.
    void fill(Context& x, Va to, std::ptrdiff_t pitch, bool converted) {
        if (!to) return;
        if (!converted && !streams) return copy_rows(x, *reader, bits, to, pitch);
        const auto* p = picture();
        if (!p) return;
        std::vector<Dword> row(std::size_t(p->width));
        for (Long y = 0; y < p->height; ++y) {
            for (Long i = 0; i < p->width; ++i) row[std::size_t(i)] = p->at(i, y) | 0xff000000;
            x.memory.write(to + pitch * y, row.data(), 4 * row.size());
        }
    }
    bool fill9(Context& x, Va surface, bool converted) {
        Scratch cell(x, 16);
        if (failed(Dword(x.invoke(surface, surface9_lock, cell, 0, 0)))) return false;
        fill(x, x.memory.read<Va>(cell + 8), x.memory.read<Long>(cell), converted);
        x.invoke(surface, surface9_unlock);
        return true;
    }
    // A render target cannot be written directly.
    bool fill_target(Context& x, Va surface) {
        if (!staging) {
            Scratch cell(x, 8);
            constexpr Dword system_memory = 2;
            if (failed(Dword(x.invoke(device.get(), device_create_plain, video_width(), video_height(), surface_format, system_memory, cell, 0)))) return false;
            staging = Ptr::take(x.memory.read<Va>(cell));
        }
        if (!fill9(x, staging.get(), true)) return false;
        return !failed(Dword(x.invoke(device.get(), device_update_surface, staging.get(), 0, surface, 0)));
    }
    bool fill7(Context& x, Va surface) {
        Scratch desc(x, sizeof(SurfaceDesc7));
        x.memory.write(desc, SurfaceDesc7{});
        constexpr Dword wait = 1;
        if (failed(Dword(x.invoke(surface, surface7_lock, 0, desc, wait, 0)))) return false;
        const auto d = x.memory.read<SurfaceDesc7>(desc);
        fill(x, d.bits, Long(d.pitch), false);
        x.invoke(surface, surface7_unlock, 0);
        return true;
    }
    void present_surface(Context& x, const SampleInfo& info) {
        if (surfaces.empty() || !presenter || !reader || bits.empty()) return;
        // DirectDraw's buffers are used from the last one on, and the first one is not.
        const auto n = surfaces.size();
        const auto index = nine || n == 1 ? next % n : n - 1 - next % (n - 1);
        ++next;
        const auto surface = Ptr::add(x, surfaces[index].get()), to = Ptr::add(x, presenter.get());
        if (!nine) x.invoke(allocator.get(), 5, cookie, surface.get(), 0);
        if (!(!nine ? fill7(x, surface.get()) : streams ? fill_target(x, surface.get()) : fill9(x, surface.get(), false))) return;
        PresentationInfo p;
        p.surface = surface.get();
        p.flags = info.sync ? sample_sync : 0;
        if (info.start) p.flags |= sample_time_valid, p.start = *info.start, p.stop = info.stop.value_or(*info.start);
        p.aspect = aspect();
        Scratch cell(x, sizeof p);
        x.memory.write(cell, p);
        x.invoke(to.get(), 5, cookie, cell);
    }

    // ---- IVMRSurfaceAllocatorNotify ----

    Va AdviseSurfaceAllocator(Context& x) {
        if (in->connected()) return e_wrong_state;
        const auto given = x.arg(2);
        const auto token = x.arg(1);
        terminate(x);
        allocator.reset(), presenter.reset();
        if (!given) return s_ok;
        auto a = Ptr::add(x, given);
        auto p = x.query(given, nine ? guid(0x69188c61, 0x12a3, 0x40f0, {0x8f, 0xfc, 0x34, 0x2e, 0x7b, 0x43, 0x3f, 0xd7})
                                     : guid(0xce704fe7, 0xe71e, 0x41fb, {0xba, 0xa2, 0xc4, 0x40, 0x3e, 0x11, 0x82, 0xf5}));
        if (!p) return e_no_interface;
        cookie = token;
        allocator = std::move(a), presenter = std::move(p);
        terminated = !nine;
        return s_ok;
    }
    Va SetDevice(Context& x) {
        if (!x.arg(1)) return e_fail;
        device = Ptr::add(x, x.arg(1));
        staging.reset();
        return s_ok;
    }
    Va ChangeDevice(Context& x) {
        const bool again = !surfaces.empty();
        const auto hr = SetDevice(x);
        return hr == s_ok && again ? allocate(x) : hr;
    }
    Va NotifyEvent(Context& x) { return notify(x, x.u32(1), x.arg(2), x.arg(3)), s_ok; }
    Va RestoreDDrawSurfaces(Context& x) { return surfaces.empty() ? s_ok : allocate(x); }
    Va SetBorderColor(Context& x) { return border = x.u32(1), s_ok; }

    Va AllocateSurfaceHelper(Context& x) {
        const auto info_at = x.arg(1), count_at = x.arg(2), out = x.arg(3);
        if (!info_at || !count_at || !out) return e_pointer;
        if (!device) return e_fail;
        auto info = x.memory.read<AllocationInfo9>(info_at);
        const auto wanted = x.memory.read<Dword>(count_at);
        const bool texture = info.flags & alloc_texture, target = info.flags & alloc_target;
        if ((info.flags & alloc_plain) && (texture || target)) return e_invalid_arg;
        x.memory.write(count_at, Dword{});
        if (wanted < info.buffers) return s_ok;
        if (wanted > 256) return e_invalid_arg;
        const auto d = Ptr::add(x, device.get());
        Scratch cells(x, 32);
        if (!info.format) {
            if (const auto hr = Dword(x.invoke(d.get(), device_display_mode, 0, cells)); failed(hr)) return hr;
            info.format = x.memory.read<Dword>(cells + 12);
            x.memory.write(info_at, info);
        }
        if (texture && info.format == d3d_r8g8b8) return d3d_invalid_call; // no adapter has these
        std::vector<Ptr> made;
        for (Dword i = 0; i < wanted; ++i) {
            x.memory.write(cells, Va{});
            Dword hr;
            if (texture) {
                constexpr Dword usage_target = 1, usage_dynamic = 0x200;
                hr = Dword(x.invoke(d.get(), device_create_texture, info.width, info.height, 1, target ? usage_target : usage_dynamic, info.format, info.pool, cells, 0));
                if (!failed(hr)) {
                    const auto t = Ptr::take(x.memory.read<Va>(cells));
                    x.memory.write(cells, Va{});
                    hr = Dword(x.invoke(t.get(), texture_level, 0, cells));
                }
            } else if (target) {
                hr = Dword(x.invoke(d.get(), device_create_target, info.width, info.height, info.format, 0, 0, 0, cells, 0));
            } else {
                hr = Dword(x.invoke(d.get(), device_create_plain, info.width, info.height, info.format, info.pool, cells, 0));
            }
            if (failed(hr)) return hr;
            made.push_back(Ptr::take(x.memory.read<Va>(cells)));
        }
        for (Dword i = 0; i < wanted; ++i) x.memory.write(out + 8 * i, made[i].detach());
        x.memory.write(count_at, wanted);
        return s_ok;
    }
};

Va VmrInput::GetAllocator(Context& x) {
    if (!x.arg(1)) return e_pointer;
    if (!connected()) return e_no_allocator;
    if (!allocator)
        allocator = Ptr::take(make_allocator(x, [f = filter().weak_from_this()](Context& c, const Properties& p) {
                                  const auto keep = std::static_pointer_cast<Vmr>(f.lock());
                                  return keep ? keep->sized(c, p) : s_ok;
                              })->pointer(allocator_type));
    x.add_ref(allocator.get());
    x.put(1, allocator.get());
    return s_ok;
}

template<Va (Vmr::*F)(Context&)> Va SurfaceNotify::pass(Context& x) {
    const auto f = std::static_pointer_cast<Vmr>(filter.lock());
    return f && f->references() ? (*f.*F)(x) : Va(e_fail);
}

#define NONE(name) {#name, bound<VmrInput, &VmrInput::NoAccelerator>}
constexpr Method accelerator_methods[] = {MEDIA_METHOD(VmrInput, GetVideoAcceleratorGUIDs), NONE(GetUncompFormatsSupported), NONE(GetInternalMemInfo), NONE(GetCompBufferInfo),
                                          NONE(GetInternalCompBufferInfo), NONE(BeginFrame), NONE(EndFrame), NONE(GetBuffer), NONE(ReleaseBuffer), NONE(Execute),
                                          NONE(QueryRenderStatus), NONE(DisplayFrame)};
#undef NONE
constexpr Interface accelerator_type{"IAMVideoAccelerator", guid(0x256a6a22, 0xfbad, 0x11d1, {0x82, 0xbf, 0x00, 0xa0, 0xc9, 0x69, 0x6c, 0x8f}), nullptr, accelerator_methods};

#define AS(name, method) {#name, bound<Vmr, &Vmr::method>}
constexpr Method protection_methods[] = {AS(KeyExchange, NoProtection), AS(SessionSequenceStart, NoProtection), AS(ProtectionCommand, NoProtection), AS(ProtectionStatus, NoProtection)};
constexpr Interface protection_type{"IAMCertifiedOutputProtection", guid(0x6feded3e, 0x0ff1, 0x4901, {0xa2, 0xf1, 0x43, 0xf7, 0x01, 0x2c, 0x85, 0x15}), nullptr, protection_methods};
constexpr Method flags_methods[] = {MEDIA_METHOD(Vmr, GetMiscFlags)};
constexpr Interface vmr_flags_type{"VmrMiscFlags", iid_misc_flags, nullptr, flags_methods};

constexpr Method aspect_methods[] = {MEDIA_METHOD(Vmr, GetAspectRatioMode), MEDIA_METHOD(Vmr, SetAspectRatioMode)};
constexpr Interface aspect7_type{"IVMRAspectRatioControl", guid(0xede80b5c, 0xbad6, 0x4623, {0xb5, 0x37, 0x65, 0x58, 0x6c, 0x9f, 0x8d, 0xfd}), nullptr, aspect_methods};
constexpr Interface aspect9_type{"IVMRAspectRatioControl9", guid(0x00d96c29, 0xbbde, 0x4efc, {0x99, 0x01, 0xbb, 0x50, 0x36, 0x39, 0x21, 0x46}), nullptr, aspect_methods};

constexpr Method deinterlace_methods[] = {MEDIA_METHOD(Vmr, GetNumberOfDeinterlaceModes), AS(GetDeinterlaceModeCaps, NoDeinterlacing), AS(GetDeinterlaceMode, NoDeinterlacing),
                                          AS(SetDeinterlaceMode, NoDeinterlacing), MEDIA_METHOD(Vmr, GetDeinterlacePrefs), MEDIA_METHOD(Vmr, SetDeinterlacePrefs),
                                          AS(GetActualDeinterlaceMode, NoDeinterlacing)};
constexpr Interface deinterlace7_type{"IVMRDeinterlaceControl", guid(0xbb057577, 0x0db8, 0x4e6a, {0x87, 0xa7, 0x1a, 0x8c, 0x9a, 0x50, 0x5a, 0x0f}), nullptr, deinterlace_methods};
constexpr Interface deinterlace9_type{"IVMRDeinterlaceControl9", guid(0xa215fb8d, 0x13c2, 0x4f7f, {0x99, 0x3c, 0x00, 0x3d, 0x62, 0x71, 0xa4, 0x59}), nullptr, deinterlace_methods};

constexpr Method config_methods[] = {MEDIA_METHOD(Vmr, SetImageCompositor), MEDIA_METHOD(Vmr, SetNumberOfStreams), MEDIA_METHOD(Vmr, GetNumberOfStreams),
                                     MEDIA_METHOD(Vmr, SetRenderingPrefs), MEDIA_METHOD(Vmr, GetRenderingPrefs), MEDIA_METHOD(Vmr, SetRenderingMode), MEDIA_METHOD(Vmr, GetRenderingMode)};
constexpr Interface config7_type{"IVMRFilterConfig", guid(0x9e5530c5, 0x7034, 0x48b4, {0xbb, 0x46, 0x0b, 0x8a, 0x6e, 0xfc, 0x8e, 0x36}), nullptr, config_methods};
constexpr Interface config9_type{"IVMRFilterConfig9", guid(0x5a804648, 0x4f66, 0x4867, {0x9c, 0x43, 0x4f, 0x5c, 0x82, 0x2c, 0xf1, 0xb8}), nullptr, config_methods};

constexpr Method bitmap_methods[] = {MEDIA_METHOD(Vmr, SetAlphaBitmap), MEDIA_METHOD(Vmr, UpdateAlphaBitmapParameters), MEDIA_METHOD(Vmr, GetAlphaBitmapParameters)};
constexpr Interface bitmap7_type{"IVMRMixerBitmap", guid(0x1e673275, 0x0257, 0x40aa, {0xaf, 0x20, 0x7c, 0x60, 0x8d, 0x4a, 0x04, 0x28}), nullptr, bitmap_methods};
constexpr Interface bitmap9_type{"IVMRMixerBitmap9", guid(0xced175e5, 0x1935, 0x4820, {0x81, 0xbd, 0xff, 0x6a, 0xd0, 0x0c, 0x91, 0x08}), nullptr, bitmap_methods};

constexpr Method monitor_methods[] = {MEDIA_METHOD(Vmr, SetMonitor), MEDIA_METHOD(Vmr, GetMonitor), AS(SetDefaultMonitor, SetMonitor), AS(GetDefaultMonitor, GetMonitor),
                                      MEDIA_METHOD(Vmr, GetAvailableMonitors)};
constexpr Interface monitor7_type{"IVMRMonitorConfig", guid(0x9cf0b1b6, 0xfbaa, 0x4b7f, {0x88, 0xcf, 0xcf, 0x1f, 0x13, 0x0a, 0x0d, 0xce}), nullptr, monitor_methods};
constexpr Interface monitor9_type{"IVMRMonitorConfig9", guid(0x46c2e457, 0x8ba0, 0x4eef, {0xb8, 0x0b, 0x06, 0x80, 0xf0, 0x97, 0x87, 0x49}), nullptr, monitor_methods};

constexpr Method mixer_methods[] = {MEDIA_METHOD(Vmr, SetAlpha), MEDIA_METHOD(Vmr, GetAlpha), MEDIA_METHOD(Vmr, SetZOrder), MEDIA_METHOD(Vmr, GetZOrder), MEDIA_METHOD(Vmr, SetOutputRect),
                                    MEDIA_METHOD(Vmr, GetOutputRect), MEDIA_METHOD(Vmr, SetBackgroundClr), MEDIA_METHOD(Vmr, GetBackgroundClr), MEDIA_METHOD(Vmr, SetMixingPrefs),
                                    MEDIA_METHOD(Vmr, GetMixingPrefs), AS(SetProcAmpControl, NoProcAmp), AS(GetProcAmpControl, NoProcAmp), AS(GetProcAmpControlRange, NoProcAmp)};
constexpr Interface mixer7_type{"IVMRMixerControl", guid(0x1c1a17b0, 0xbed0, 0x415d, {0x97, 0x4b, 0xdc, 0x66, 0x96, 0x13, 0x15, 0x99}), nullptr, std::span(mixer_methods).first(10)};
constexpr Interface mixer9_type{"IVMRMixerControl9", guid(0x1a777eaa, 0x47c8, 0x4930, {0xb2, 0xc9, 0x8f, 0xee, 0x1c, 0x1b, 0x0f, 0x3b}), nullptr, mixer_methods};

constexpr Method windowless_methods[] = {
    MEDIA_METHOD(Vmr, GetNativeVideoSize), MEDIA_METHOD(Vmr, GetMinIdealVideoSize), MEDIA_METHOD(Vmr, GetMaxIdealVideoSize), MEDIA_METHOD(Vmr, SetVideoPosition),
    MEDIA_METHOD(Vmr, GetVideoPosition), MEDIA_METHOD(Vmr, GetAspectRatioMode), MEDIA_METHOD(Vmr, SetAspectRatioMode), MEDIA_METHOD(Vmr, SetVideoClippingWindow),
    MEDIA_METHOD(Vmr, RepaintVideo), MEDIA_METHOD(Vmr, DisplayModeChanged), AS(GetCurrentImage, GetCurrentDib), AS(SetBorderColor, SetFrameColor), AS(GetBorderColor, GetFrameColor),
    AS(SetColorKey, NoColorKey), AS(GetColorKey, NoColorKey)};
constexpr Interface windowless7_type{"IVMRWindowlessControl", guid(0x0eb1088c, 0x4dcd, 0x46f0, {0x87, 0x8f, 0x39, 0xda, 0xe8, 0x6a, 0x51, 0xb7}), nullptr, windowless_methods};
constexpr Interface windowless9_type{"IVMRWindowlessControl9", guid(0x8f537d09, 0xf85e, 0x4414, {0xb2, 0x3b, 0x50, 0x2e, 0x54, 0xc7, 0x99, 0x27}), nullptr,
                                     std::span(windowless_methods).first(13)};
#undef AS

#define PASS(name, method) {#name, bound<SurfaceNotify, &SurfaceNotify::pass<&Vmr::method>>}
constexpr Method notify7_methods[] = {PASS(AdviseSurfaceAllocator, AdviseSurfaceAllocator), PASS(SetDDrawDevice, SetDevice), PASS(ChangeDDrawDevice, ChangeDevice),
                                      PASS(RestoreDDrawSurfaces, RestoreDDrawSurfaces), PASS(NotifyEvent, NotifyEvent), PASS(SetBorderColor, SetBorderColor)};
constexpr Interface notify7_type{"IVMRSurfaceAllocatorNotify", guid(0xaada05a8, 0x5a4e, 0x4729, {0xaf, 0x0b, 0xce, 0xa2, 0x7a, 0xed, 0x51, 0xe2}), nullptr, notify7_methods};
constexpr Method notify9_methods[] = {PASS(AdviseSurfaceAllocator, AdviseSurfaceAllocator), PASS(SetD3DDevice, SetDevice), PASS(ChangeD3DDevice, ChangeDevice),
                                      PASS(AllocateSurfaceHelper, AllocateSurfaceHelper), PASS(NotifyEvent, NotifyEvent)};
constexpr Interface notify9_type{"IVMRSurfaceAllocatorNotify9", guid(0xdca3f5df, 0xbb3a, 0x4d03, {0xbd, 0x81, 0x84, 0x61, 0x4b, 0xfb, 0xfa, 0x0c}), nullptr, notify9_methods};
#undef PASS

// ---- The allocator-presenter of version 7 ------------------------------

extern const Interface surface_allocator_type, image_presenter_type, presenter_window_type;

// Programs that only want to draw something on the video put theirs around this one.
struct AllocPresenter : Object {
    Ptr ddraw, surface;
    Size native, aspect;
    BitmapHeader header;
    Va clip{};
    Area source, place;
    Dword border{}, aspect_mode{};
    std::vector<const Interface*> interfaces() const override { return {&surface_allocator_type, &image_presenter_type, &presenter_window_type}; }

    Dword open(Context& x) {
        if (ddraw) return s_ok;
        Scratch cell(x, 8);
        const Scratch id(x, 16);
        x.memory.write(id, guid(0x15e65ec0, 0x3b9c, 0x11d2, {0xb9, 0x2f, 0x00, 0x60, 0x97, 0x97, 0xea, 0x5b}));
        if (const auto hr = Dword(x.system("ddraw.dll", "DirectDrawCreateEx", 0, cell, id, 0)); failed(hr)) return hr;
        ddraw = Ptr::take(x.memory.read<Va>(cell));
        constexpr Dword normal = 8;
        return Dword(x.invoke(ddraw.get(), ddraw_cooperate, 0, normal));
    }
    Va AllocateSurface(Context& x) {
        const auto info_at = x.arg(2), count_at = x.arg(3), out = x.arg(4);
        if (!info_at || !count_at || !out) return e_pointer;
        const auto info = x.memory.read<AllocationInfo7>(info_at);
        if (!info.header) return e_pointer;
        const auto h = x.memory.read<BitmapHeader>(info.header);
        const auto count = x.memory.read<Dword>(count_at);
        if (h.size != 40) return 0x88760091; // DDERR_INVALIDPIXELFORMAT
        if (!sane(h) || !count) return e_invalid_arg;
        const bool plain = h.compression == bi_rgb || h.compression == bi_bitfields;
        if (plain && h.bits != 32) return e_fail;
        if (const auto hr = open(x); failed(hr)) return hr;
        SurfaceDesc7 d;
        d.flags = 0x1027; // caps, height, width, back buffers, pixel format
        d.width = Dword(h.width), d.height = Dword(rows(h));
        d.back_buffers = count;
        d.caps[0] = 0x58; // complex, flip, off-screen plain
        d.pixel_flags = plain ? 0x40 : 4;
        if (plain) d.pixel_bits = 32, d.red = 0xff0000, d.green = 0xff00, d.blue = 0xff;
        else d.pixel_code = h.compression;
        Scratch cells(x, sizeof d + 8);
        x.memory.write(cells, d);
        x.memory.write(cells + sizeof d, Va{});
        if (failed(Dword(x.invoke(ddraw.get(), ddraw_create_surface, cells, cells + sizeof d, 0)))) return e_ddraw_caps;
        surface = Ptr::take(x.memory.read<Va>(cells + sizeof d));
        native = info.native, aspect = info.aspect;
        header = h;
        source = {0, 0, h.width, Long(rows(h))};
        x.memory.write(count_at, count + 1);
        x.memory.write(out, surface.get()); // without a reference
        return s_ok;
    }
    Va FreeSurface(Context&) { return surface.reset(), s_ok; }
    Va PrepareSurface(Context&) { return s_ok; }
    Va AdviseNotify(Context&) { return s_ok; }

    Va StartPresenting(Context&) { return s_ok; }
    Va StopPresenting(Context&) { return s_ok; }
    std::optional<Picture> read(Context& x, Va from) {
        Scratch desc(x, sizeof(SurfaceDesc7));
        x.memory.write(desc, SurfaceDesc7{});
        constexpr Dword wait_read_only = 0x11;
        if (failed(Dword(x.invoke(from, surface7_lock, 0, desc, wait_read_only, 0)))) return {};
        const auto d = x.memory.read<SurfaceDesc7>(desc);
        std::optional<Picture> p;
        if (d.bits && header.compression <= bi_bitfields) {
            p.emplace(header.width, Long(rows(header)));
            for (Long y = 0; y < p->height; ++y) x.memory.read(d.bits + std::ptrdiff_t(Long(d.pitch)) * y, &p->pixels[std::size_t(y) * p->width], 4 * std::size_t(p->width));
        } else if (d.bits) {
            PictureReader r;
            r.bitmap.h = header;
            r.sub = media_guid(header.compression);
            // Rows without the padding of the surface.
            const auto w = std::size_t(header.width), h = std::size_t(rows(header));
            std::vector<Byte> bits;
            auto plane = [&, at = d.bits](std::size_t row, std::size_t stride, std::size_t count, std::ptrdiff_t pitch) mutable {
                for (std::size_t y = 0; y < count; ++y, at += pitch) {
                    const auto start = bits.size();
                    bits.resize(start + stride);
                    x.memory.read(at, &bits[start], row);
                }
            };
            const auto pitch = std::ptrdiff_t(Long(d.pitch));
            if (header.bits == 16) plane(2 * w, row_bytes(header.width, 16), h, pitch);
            else if (header.compression == fourcc('N', 'V', '1', '2')) plane(w, w, h + h / 2, pitch);
            else plane(w, w, h, pitch), plane(w / 2, w / 2, h / 2 * 2, pitch / 2);
            p = r.read(bits);
        }
        x.invoke(from, surface7_unlock, 0);
        return p && p->width ? p : std::nullopt;
    }
    Va PresentImage(Context& x) {
        if (!x.arg(2)) return e_pointer;
        const auto from = x.memory.read<PresentationInfo>(x.arg(2)).surface;
        if (!from) return e_pointer;
        return show(x, from, 0), s_ok;
    }
    void show(Context& x, Va from, Va dc) {
        if (!clip || place.width <= 0 || place.height <= 0) return;
        const auto p = read(x, from);
        const auto own = dc ? 0 : x.user("GetDC", clip);
        if (p && (dc || own)) paint(x, dc ? dc : own, *p, source, place);
        if (own) x.user("ReleaseDC", clip, own);
    }

    Va GetNativeVideoSize(Context& x) {
        x.put(1, native.width), x.put(2, native.height), x.put(3, aspect.width), x.put(4, aspect.height);
        return s_ok;
    }
    Va GetMinIdealVideoSize(Context& x) { return x.put(1, 1) && x.put(2, 1) ? s_ok : e_pointer; }
    Va GetMaxIdealVideoSize(Context& x) { return x.put(1, 16384) && x.put(2, 16384) ? s_ok : e_pointer; }
    Va SetVideoPosition(Context& x) {
        for (auto [i, a] : {std::pair{1u, &source}, {2u, &place}})
            if (x.arg(i)) {
                const auto r = x.memory.read<Rect>(x.arg(i));
                *a = {r.left, r.top, r.right - r.left, r.bottom - r.top};
            }
        return s_ok;
    }
    Va GetVideoPosition(Context& x) {
        x.put(1, Rect{source.x, source.y, source.x + source.width, source.y + source.height});
        x.put(2, Rect{place.x, place.y, place.x + place.width, place.y + place.height});
        return s_ok;
    }
    Va GetAspectRatioMode(Context& x) { return x.put(1, aspect_mode) ? s_ok : e_pointer; }
    Va SetAspectRatioMode(Context& x) { return x.u32(1) > 1 ? e_invalid_arg : (aspect_mode = x.u32(1), s_ok); }
    Va SetVideoClippingWindow(Context& x) {
        if (!Dword(x.user("IsWindow", x.arg(1)))) return e_invalid_arg;
        return clip = x.arg(1), s_ok;
    }
    Va RepaintVideo(Context& x) {
        if (!x.arg(1) || !x.arg(2)) return e_invalid_arg;
        if (surface) show(x, surface.get(), x.arg(2));
        return s_ok;
    }
    Va DisplayModeChanged(Context&) { return s_ok; }
    Va SetBorderColor(Context& x) { return border = x.u32(1), s_ok; }
    Va GetBorderColor(Context& x) { return x.put(1, border) ? s_ok : e_pointer; }
};
constexpr Method allocate_methods[] = {MEDIA_METHOD(AllocPresenter, AllocateSurface), MEDIA_METHOD(AllocPresenter, FreeSurface), MEDIA_METHOD(AllocPresenter, PrepareSurface),
                                       MEDIA_METHOD(AllocPresenter, AdviseNotify)};
constexpr Interface surface_allocator_type{"IVMRSurfaceAllocator", guid(0x31ce832e, 0x4484, 0x458b, {0x8c, 0xca, 0xf4, 0xd7, 0xe3, 0xdb, 0x0b, 0x52}), nullptr, allocate_methods};
constexpr Method present_methods[] = {MEDIA_METHOD(AllocPresenter, StartPresenting), MEDIA_METHOD(AllocPresenter, StopPresenting), MEDIA_METHOD(AllocPresenter, PresentImage)};
constexpr Interface image_presenter_type{"IVMRImagePresenter", guid(0xce704fe7, 0xe71e, 0x41fb, {0xba, 0xa2, 0xc4, 0x40, 0x3e, 0x11, 0x82, 0xf5}), nullptr, present_methods};
constexpr Method presenter_window_methods[] = {
    MEDIA_METHOD(AllocPresenter, GetNativeVideoSize), MEDIA_METHOD(AllocPresenter, GetMinIdealVideoSize), MEDIA_METHOD(AllocPresenter, GetMaxIdealVideoSize),
    MEDIA_METHOD(AllocPresenter, SetVideoPosition), MEDIA_METHOD(AllocPresenter, GetVideoPosition), MEDIA_METHOD(AllocPresenter, GetAspectRatioMode),
    MEDIA_METHOD(AllocPresenter, SetAspectRatioMode), MEDIA_METHOD(AllocPresenter, SetVideoClippingWindow), MEDIA_METHOD(AllocPresenter, RepaintVideo),
    MEDIA_METHOD(AllocPresenter, DisplayModeChanged), MEDIA_MISSING(GetCurrentImage), MEDIA_METHOD(AllocPresenter, SetBorderColor), MEDIA_METHOD(AllocPresenter, GetBorderColor),
    MEDIA_MISSING(SetColorKey), MEDIA_MISSING(GetColorKey)};
constexpr Interface presenter_window_type{"PresenterWindowlessControl", windowless7_type.id, nullptr, presenter_window_methods};

} // namespace

std::span<const Class> ds_vmr_classes() {
    static constexpr Class classes[] = {{class_vmr7, [](Context& x) { return make_renderer<Vmr>(x, false); }},
                                        {class_default_video_renderer, [](Context& x) { return make_renderer<Vmr>(x, false); }},
                                        {class_vmr9, [](Context& x) { return make_renderer<Vmr>(x, true); }},
                                        {class_alloc_presenter, [](Context& x) -> std::shared_ptr<Object> { return x.core.make<AllocPresenter>(); }}};
    return classes;
}

} // namespace transmute::win64::media::ds
