#include "win64/media/am.hpp"

#include <algorithm>
#include <cstdlib>
#include <cstring>

// Streams of pictures: IDirectDrawMediaStream and its samples, which are
// surfaces. The pin offers an allocator whose buffers are the surfaces that
// wait to be updated, so that a decoder draws into them directly.
namespace transmute::win64::media::am {
namespace {

constexpr Dword invalid_surface_type = 0x88760250; // DDERR_INVALIDSURFACETYPE
constexpr Dword invalid_rect = 0x88760096;         // DDERR_INVALIDRECT
constexpr Guid iid_direct_draw = guid(0x6c14db80, 0xa733, 0x11ce, {0xa5, 0x21, 0x00, 0x20, 0xaf, 0x0b, 0xe5, 0x60});

struct Pixel { // DDPIXELFORMAT
    enum : Dword { alpha_pixels = 1, four_cc = 4, indexed4 = 8, indexed_to8 = 0x10, indexed8 = 0x20, rgb = 0x40, yuv = 0x200, indexed1 = 0x800, indexed2 = 0x1000 };
    Dword size{32}, flags{}, code{}, bits{}, red{}, green{}, blue{}, alpha{};
    bool operator==(const Pixel&) const = default;
};
struct Desc { // DDSURFACEDESC
    enum : Dword { with_caps = 1, with_height = 2, with_width = 4, with_pixel = 0x1000 };
    Dword size{120}, flags{}, height{}, width{};
    Long pitch{};
    Dword back_buffers{}, mip_maps{}, alpha_bits{}, reserved{}, gap{};
    Va surface{};
    std::array<Dword, 8> color_keys{};
    Pixel pixel{};
    Dword caps{}, gap2{};
};
static_assert(sizeof(Desc) == 120 && offsetof(Desc, surface) == 40 && offsetof(Desc, pixel) == 80 && offsetof(Desc, caps) == 112);
constexpr Dword caps_offscreen = 0x40, caps_system = 0x800;
struct Rect { Long left{}, top{}, right{}, bottom{}; };

struct Known { Guid sub; Dword bits, red, green, blue; };
constexpr Known known[] = {{rgb8, 8, 0, 0, 0}, {rgb555, 16, 0x7c00, 0x03e0, 0x001f}, {rgb565, 16, 0xf800, 0x07e0, 0x001f}, {rgb24, 24, 0xff0000, 0xff00, 0xff},
                           {rgb32, 32, 0xff0000, 0xff00, 0xff}};
Pixel pixel_of(const Known& k) { return {32, Pixel::rgb | (k.bits == 8 ? Pixel::indexed8 : 0u), 0, k.bits, k.red, k.green, k.blue, 0}; }
const Known* known_type(const Guid& sub) {
    const auto k = std::ranges::find(known, sub, &Known::sub);
    return k == std::end(known) ? nullptr : k;
}
// The type of video that such a surface takes, if any does.
const Known* known_pixel(const Pixel& p) {
    if (p.flags & Pixel::four_cc) return nullptr;
    const bool indexed = p.flags & Pixel::indexed8;
    const auto k = std::ranges::find_if(known, [&](const Known& k) {
        return k.bits == p.bits && (k.bits == 8 ? indexed : !indexed && k.red == p.red && k.green == p.green && k.blue == p.blue);
    });
    return k == std::end(known) ? nullptr : k;
}
Dword check_pixel(const Pixel& p) {
    if (p.size != sizeof(Pixel)) return invalid_surface_type;
    if (p.flags & Pixel::four_cc) return p.bits ? s_ok : e_invalid_arg;
    constexpr Dword unknown = Pixel::yuv | Pixel::indexed1 | Pixel::indexed2 | Pixel::indexed4 | Pixel::indexed_to8;
    return p.flags & Pixel::rgb && !(p.flags & unknown) && known_pixel(p) ? s_ok : invalid_surface_type;
}
bool alike(const Pixel& a, const Pixel& b) {
    const auto x = known_pixel(a), y = known_pixel(b);
    return x && y ? x == y : a == b;
}

// A top-down type with all of VIDEOINFO, `stride` pixels wide.
Format picture_type(const Known& k, Rect source, Rect target, Dword stride, Dword height, Dword size, std::span<const Byte> colors) {
    constexpr std::size_t header = 88, bytes = 1128; // VIDEOINFO, whose longest end is three masks before 256 colors
    Format f{major_video, k.sub, format_video, 1, 0, size, std::vector<Byte>(bytes), {}};
    const auto put = [&](std::size_t at, const auto& v) { std::memcpy(f.block.data() + at, &v, sizeof v); };
    put(0, source), put(16, target);
    put(48, std::array<Dword, 3>{40, stride, Dword(-Long(height))});
    put(60, std::array<Word, 2>{1, Word(k.bits)});
    put(64, std::array<Dword, 2>{k.sub == rgb565 ? bi_bitfields : bi_rgb, size});
    if (k.sub == rgb565) put(header, std::array{k.red, k.green, k.blue});
    if (k.bits == 8) {
        put(80, Dword{256});
        std::ranges::copy(colors.first(std::min<std::size_t>(colors.size(), 1024)), f.block.begin() + header);
    }
    return f;
}

extern const Interface draw_stream_type, draw_sample_type, draw_allocator_type, mapped_type;

struct DrawStream;

struct DrawSample : Sample {
    Ptr surface, parent;
    Rect rect;
    // Of the buffer that an allocator made of it.
    bool sync{}, gap{}, preroll{};
    std::vector<const Interface*> interfaces() const override { return {&draw_sample_type}; }
    DrawStream& of() const;
    void closing(Context& x) override;

    Va GetSurface(Context& x) {
        x.put(2, rect);
        if (x.put(1, surface.get())) x.add_ref(surface.get());
        return s_ok;
    }
    Va SetRect(Context& x) {
        if (!x.arg(1)) return e_pointer;
        const auto r = x.memory.read<Rect>(x.arg(1));
        // The size is part of the format, only the place can change.
        if (r.left < 0 || r.top < 0 || r.right - r.left != rect.right - rect.left || r.bottom - r.top != rect.bottom - rect.top) return invalid_rect;
        rect = r;
        return s_ok;
    }
};
constexpr Method sample_methods[] = {MEDIA_METHOD(DrawSample, GetSurface), MEDIA_METHOD(DrawSample, SetRect)};
constexpr Interface draw_sample_type{"IDirectDrawStreamSample", iid_draw_sample, &stream_sample_type, sample_methods};

struct DrawStream : Stream {
    Ptr draw, palette; // IDirectDraw and the colors of indexed surfaces
    Pixel pixel = pixel_of(*known_type(rgb32));
    Dword width{100}, height{100};
    bool pixel_chosen{}, size_chosen{}; // by the program, so that a connection must have them
    int samples{};
    bool own_allocator{};
    Properties properties{1, 0, 1, 0}; // the size follows from the format
    bool committed{};
    Va changed{}; // set when a sample is waiting, or none is worth waiting for

    std::vector<const Interface*> interfaces() const override {
        return {&media_stream_type, &draw_stream_type, &stream_pin_type, &stream_input_type, &draw_allocator_type};
    }
    void closing(Context& x) override {
        Stream::closing(x);
        palette.reset(), draw.reset();
        x.close(std::exchange(changed, 0));
    }

    // ---- Formats

    Dword picture_bytes() const {
        const auto bits = peer || pixel_chosen ? pixel.bits : 8;
        return width * height * bits / 8;
    }
    Format proposed() override {
        Format f{major_video, rgb8, null_guid, 1, 0, 10000, {}, {}};
        return f;
    }
    Va QueryAccept(Context& x) override {
        if (!x.arg(1)) return e_pointer;
        const auto f = Format::read(x.memory, x.arg(1));
        return f.major == major_video && f.sub == rgb8 && f.kind == format_video ? s_ok : e_type_not_accepted;
    }
    Dword accept(Context&, const Format& f) override {
        const auto k = known_type(f.sub);
        const auto v = f.major == major_video && f.kind == format_video ? VideoFormat::parse(f) : std::nullopt;
        if (!k || !v) return e_type_not_accepted;
        if (pixel_chosen && known_pixel(pixel) != k) return e_type_not_accepted;
        if (size_chosen && (Dword(v->bitmap.width) != width || Dword(std::abs(v->bitmap.height)) != height)) return e_type_not_accepted;
        return s_ok;
    }
    void joined(Context&) override {
        const auto v = VideoFormat::parse(format);
        width = Dword(v->bitmap.width), height = Dword(std::abs(v->bitmap.height));
        if (!pixel_chosen) pixel = pixel_of(*known_type(format.sub));
    }
    void parted(Context&) override {
        own_allocator = committed = false;
        if (!pixel_chosen) pixel = pixel_of(*known_type(rgb32));
    }

    std::vector<Byte> colors(Context& x, Va from) {
        std::vector<Byte> out(1024);
        if (!from) return out;
        Scratch cells(x, 1024);
        if (failed(Dword(x.invoke(from, 4, 0, 0, 256, cells)))) return out;
        out = read_array<Byte>(x.memory, cells, 1024);
        for (std::size_t i = 0; i < out.size(); i += 4) std::swap(out[i], out[i + 2]), out[i + 3] = 0; // PALETTEENTRY is red first
        return out;
    }

    // What SetFormat asks for, or a surface does. Zero sizes in `asked` are what the program left out.
    Dword change(Context& x, const Desc& d, Va new_palette) {
        if (const auto hr = d.flags & Desc::with_pixel ? check_pixel(d.pixel) : s_ok; failed(hr)) return hr;
        const bool with_size = d.flags & (Desc::with_width | Desc::with_height);
        const auto wanted = d.flags & Desc::with_pixel ? d.pixel : pixel;
        const auto w = with_size ? d.width : width, h = with_size ? d.height : height;
        const bool same = alike(wanted, pixel) && w == width && h == height;
        if (!same && samples) return e_sample_alloc;
        const auto before = std::tuple(pixel, width, height, pixel_chosen, size_chosen);
        pixel = wanted, width = w, height = h;
        pixel_chosen = d.flags & Desc::with_pixel;
        size_chosen = d.flags & Desc::with_height; // the width alone does not limit connections
        if (peer && !same && !(own_allocator && state != State::stopped && offered(x, d, new_palette)) && !connect_again(x)) {
            std::tie(pixel, width, height, pixel_chosen, size_chosen) = before;
            return invalid_surface_type;
        }
        palette = Ptr::add(x, new_palette);
        return s_ok;
    }
    // While it runs the source can change with the next buffer. It is asked with the size the program gave, even none.
    bool offered(Context& x, const Desc& d, Va new_palette) {
        const auto k = known_pixel(pixel);
        if (!k) return false;
        const Rect all{0, 0, Long(d.width), Long(d.height)};
        const auto to = Ptr::add(x, peer.get());
        return ask_pin(x, to.get(), picture_type(*k, all, all, d.width, d.height, d.width * d.height * k->bits / 8, k->bits == 8 ? colors(x, new_palette) : std::vector<Byte>())) == s_ok;
    }
    // The source looks for a type itself. When it finds none the old connection is restored.
    bool connect_again(Context& x) {
        const auto source = Ptr::add(x, peer.get());
        const auto old = format;
        const auto old_pixel = pixel;
        if (failed(Dword(x.invoke(source.get(), 5)))) return false;
        const auto w = width, h = height;
        disconnect(x);
        pixel = old_pixel, width = w, height = h;
        const auto pin = pointer(stream_pin_type);
        if (!failed(Dword(x.invoke(source.get(), 3, pin, 0)))) return true;
        pixel_chosen = size_chosen = false;
        Scratch type(x, Format::bytes);
        old.write(x, type);
        x.invoke(source.get(), 3, pin, type);
        free_format(x, type, false);
        return false;
    }

    Va GetFormat(Context& x) {
        if (!peer) return e_no_stream;
        for (const unsigned i : {1u, 3u}) {
            const auto out = x.arg(i);
            if (!out) continue;
            const Dword flags = Desc::with_width | Desc::with_height | (i == 1 ? Desc::with_caps | (pixel_chosen ? Desc::with_pixel : 0u) : 0u);
            x.memory.write(out + offsetof(Desc, flags), std::array{flags, height, width});
            x.memory.write(out + offsetof(Desc, pixel), pixel);
            x.memory.write(out + offsetof(Desc, caps), caps_offscreen | caps_system);
        }
        if (x.put(2, palette.get()) && palette) x.add_ref(palette.get());
        x.put(4, Dword{});
        return s_ok;
    }
    Va SetFormat(Context& x) {
        if (!x.arg(1)) return e_pointer;
        const auto d = x.memory.read<Desc>(x.arg(1));
        if (d.size != sizeof(Desc)) return e_invalid_arg;
        const auto keep = shared_from_this();
        return change(x, d, x.arg(2));
    }
    Va GetTimePerFrame(Context& x) {
        if (!x.arg(1)) return e_pointer;
        if (!peer) return e_no_stream;
        x.put(1, VideoFormat::parse(format)->frame_time);
        return s_ok;
    }

    // ---- DirectDraw

    Dword need_draw(Context& x) {
        if (draw) return s_ok;
        Scratch cell(x, 8);
        const auto hr = Dword(x.system("ddraw.dll", "DirectDrawCreate", 0, cell, 0));
        if (failed(hr)) return hr;
        draw = Ptr::take(x.memory.read<Va>(cell));
        constexpr Dword normal = 8; // DDSCL_NORMAL
        return Dword(x.invoke(draw.get(), 20, 0, normal));
    }
    Va Initialize(Context& x) override {
        if (x.arg(1)) {
            Ptr given;
            if (const auto hr = x.query(x.arg(1), iid_direct_draw, given); failed(hr)) return hr;
            draw = std::move(given);
        } else if (const auto hr = need_draw(x); failed(hr)) {
            return hr;
        }
        return Stream::Initialize(x);
    }
    Va GetDirectDraw(Context& x) {
        if (!x.put(1, draw.get())) return e_pointer;
        if (draw) x.add_ref(draw.get());
        return s_ok;
    }
    Va SetDirectDraw(Context& x) {
        if (x.arg(1) == draw.get()) return s_ok;
        if (samples) return e_sample_alloc;
        draw = Ptr::add(x, x.arg(1));
        return s_ok;
    }

    // ---- Samples

    Va CreateSample(Context& x) { return create_sample(x, x.arg(1), x.arg(2), x.arg(4)); }
    Va AllocateSample(Context& x) override { return create_sample(x, 0, 0, x.arg(2)); }
    Dword create_sample(Context& x, Va given, Va given_rect, Va out) {
        if (!out) return e_pointer;
        x.memory.write(out, Va{});
        if (!given && given_rect) return e_invalid_arg;
        const auto keep = shared_from_this();
        Scratch cells(x, sizeof(Desc) + 8);
        auto surface = Ptr::add(x, given);
        Rect rect{0, 0, Long(width), Long(height)};
        if (given) {
            x.memory.write(cells, Desc{});
            if (const auto hr = Dword(x.invoke(given, 22, cells)); failed(hr)) return hr;
            auto d = x.memory.read<Desc>(cells);
            rect = given_rect ? x.memory.read<Rect>(given_rect) : Rect{0, 0, Long(d.width), Long(d.height)};
            if (rect.left < 0 || rect.top < 0 || rect.right <= rect.left || rect.bottom <= rect.top || Dword(rect.right) > d.width || Dword(rect.bottom) > d.height)
                return invalid_rect;
            d.width = Dword(rect.right - rect.left), d.height = Dword(rect.bottom - rect.top);
            d.flags = Desc::with_width | Desc::with_height | Desc::with_pixel;
            if (const auto hr = change(x, d, palette.get()); failed(hr)) return hr;
        } else {
            if (const auto hr = need_draw(x); failed(hr)) return hr;
            Desc d;
            d.flags = Desc::with_caps | Desc::with_height | Desc::with_width | Desc::with_pixel;
            d.width = width, d.height = height, d.pixel = pixel, d.caps = caps_offscreen | caps_system;
            x.memory.write(cells, d);
            if (const auto hr = Dword(x.invoke(draw.get(), 6, cells, cells + sizeof(Desc), 0)); failed(hr)) return hr;
            surface = Ptr::take(x.memory.read<Va>(cells + sizeof(Desc)));
            if (palette) x.invoke(surface.get(), 31, palette.get());
        }
        const auto s = x.core.make<DrawSample>();
        s->stream = std::static_pointer_cast<Stream>(shared_from_this());
        s->held = Ptr::add(x, face());
        if (x.core.find(parent)) s->parent = Ptr::add(x, parent);
        s->surface = std::move(surface);
        s->rect = rect;
        ++samples;
        return Dword(x.give(out, s, draw_sample_type));
    }

    // ---- Data

    void wake(Context& x) { if (changed) x.set_event(changed); }
    void serve(Context& x) override {
        while (ended && !waiting.empty()) {
            const auto s = waiting.front();
            waiting.pop_front();
            s->complete(x, ms_end_of_stream);
        }
        wake(x);
    }
    bool blocks() const override { return true; }
    // Waits until a sample does or `leave` says that it is over.
    template<class F> std::shared_ptr<DrawSample> next_sample(Context& x, F leave) {
        const auto keep = shared_from_this();
        for (;;) {
            if (leave()) return {};
            if (!waiting.empty()) {
                auto s = std::static_pointer_cast<DrawSample>(waiting.front());
                waiting.pop_front();
                return s;
            }
            if (!changed) {
                const auto made = x.make_event(true);
                if (changed) x.close(made);
                else changed = made;
                continue;
            }
            x.reset_event(changed);
            if (waiting.empty() && !leave()) x.wait(changed, infinite);
        }
    }
    bool over() const { return state == State::stopped || flushing; }

    // S_OK once it is time to show what starts at `t`.
    Dword wait_for(Context& x, std::optional<Time> t) {
        const auto f = own_filter(x);
        if (!f || !t) return s_ok;
        Scratch cell(x, 8);
        constexpr Time close_enough = 10000; // 1 ms
        if (f->now(x, cell) != s_ok || *t - x.memory.read<Time>(cell) < close_enough) return s_ok;
        return f->wait_until(x, *t);
    }
    void tell_quality(Context& x, std::optional<Time> t) {
        const auto f = own_filter(x);
        if (!f || !t || !peer) return;
        struct { Dword type, proportion; Time late, at; } message{0, 1000, 0, *t}; // famine, at the usual speed
        Scratch cell(x, sizeof message);
        if (f->now(x, cell) != s_ok) return;
        message.late = x.memory.read<Time>(cell) - *t;
        const auto to = x.query(peer.get(), iid_quality);
        if (!to) return;
        x.memory.write(cell, message);
        x.invoke(to.get(), 3, f->pointer(stream_filter_type), cell);
    }

    Va Receive(Context& x) override;

    // Copies a picture as the source describes it into the surface.
    Dword draw_picture(Context& x, const DrawSample& s, const SampleInfo& info) {
        const auto v = VideoFormat::parse(format);
        if (!v) return e_unexpected;
        const auto surface = Ptr::add(x, s.surface.get());
        Scratch cells(x, sizeof(Desc) + sizeof(Rect));
        x.memory.write(cells, Desc{});
        x.memory.write(cells + sizeof(Desc), s.rect);
        constexpr Dword wait = 1; // DDLOCK_WAIT
        if (const auto hr = Dword(x.invoke(surface.get(), 25, cells + sizeof(Desc), cells, wait, 0)); failed(hr)) return hr;
        const auto d = x.memory.read<Desc>(cells);
        const auto stride = (Dword(v->bitmap.width) * v->bitmap.bits + 31) / 32 * 4;
        const auto rows = std::min(Dword(std::abs(v->bitmap.height)), Dword(s.rect.bottom - s.rect.top));
        std::vector<Byte> line(std::min(Dword(v->bitmap.width), Dword(s.rect.right - s.rect.left)) * v->bitmap.bits / 8);
        for (Dword y = 0; y < rows; ++y) {
            const auto from = std::uint64_t(v->bitmap.height > 0 ? Dword(v->bitmap.height) - 1 - y : y) * stride;
            if (from + line.size() > info.size) continue;
            x.memory.read(info.data + from, line.data(), line.size());
            x.memory.write(d.surface + Va(y) * d.pitch, line.data(), line.size());
        }
        return Dword(x.invoke(surface.get(), 32, d.surface));
    }

    // ---- IMemAllocator

    Va GetAllocator(Context& x) override {
        if (!x.arg(1)) return e_pointer;
        const auto own = pointer(draw_allocator_type);
        x.put(1, own);
        x.add_ref(own);
        return s_ok;
    }
    Va NotifyAllocator(Context& x) override {
        if (!x.arg(1)) return e_pointer;
        own_allocator = x.arg(1) == pointer(draw_allocator_type);
        allocator = own_allocator ? Ptr() : Ptr::add(x, x.arg(1)); // it is no part of itself
        return s_ok;
    }
    Properties current_properties() const {
        auto p = properties;
        p.size = Long(picture_bytes());
        return p;
    }
    Va SetProperties(Context& x) {
        if (!x.arg(1) || !x.arg(2)) return e_pointer;
        const auto wanted = x.memory.read<Properties>(x.arg(1));
        if (wanted.align <= 0) return e_bad_align;
        if (committed) return ds::e_committed;
        properties.count = std::max(wanted.count, 1);
        x.put(2, current_properties());
        return s_ok;
    }
    Va GetProperties(Context& x) { return x.put(1, current_properties()) ? s_ok : e_pointer; }
    Va Commit(Context&) { return committed = true, s_ok; }
    Va Decommit(Context& x) {
        committed = false;
        wake(x);
        return s_ok;
    }
    Va GetBuffer(Context& x);
    Va ReleaseBuffer(Context&) { return s_ok; }
};
DrawStream& DrawSample::of() const { return static_cast<DrawStream&>(*stream); }
void DrawSample::closing(Context& x) {
    --of().samples;
    Sample::closing(x);
}

// A surface that waits for a picture, as a buffer of the allocator.
struct Mapped : Object {
    std::shared_ptr<DrawSample> sample;
    Ptr held; // the reference on it
    Va data{};
    Dword size{};
    Format format;
    bool received{};
    std::vector<const Interface*> interfaces() const override { return {&mapped_type}; }

    void closing(Context& x) override {
        auto& s = *sample;
        x.invoke(s.surface.get(), 32, data);
        if (received) return s.complete(x, s_ok);
        s.touched = true;
        s.stream->waiting.push_front(sample); // unused, so it is still the next
        s.of().wake(x);
    }

    Va GetPointer(Context& x) { return x.put(1, data) ? s_ok : e_pointer; }
    Va GetSize(Context&) { return size; }
    Va GetTime(Context& x) {
        if (!x.put(1, sample->start)) return e_pointer;
        x.put(2, sample->stop);
        return s_ok;
    }
    Va SetTime(Context& x) { // what is not given stays
        if (x.arg(1)) sample->start = x.memory.read<Time>(x.arg(1));
        if (x.arg(2)) sample->stop = x.memory.read<Time>(x.arg(2));
        return s_ok;
    }
    Va IsSyncPoint(Context&) { return sample->sync ? s_ok : s_false; }
    Va SetSyncPoint(Context& x) { return sample->sync = x.u32(1), s_ok; }
    Va IsPreroll(Context&) { return sample->preroll ? s_ok : s_false; }
    Va SetPreroll(Context& x) { return sample->preroll = x.u32(1), s_ok; }
    Va GetActualDataLength(Context&) { return size; }
    Va SetActualDataLength(Context& x) { return x.u32(1) == size ? s_ok : e_fail; }
    Va GetMediaType(Context& x) {
        if (!x.arg(1)) return e_pointer;
        x.put(1, format.allocate(x));
        return s_ok;
    }
    // The type is that of the surface, whatever the source would like.
    Va SetMediaType(Context& x) {
        if (!x.arg(1)) return s_ok;
        const auto f = Format::read(x.memory, x.arg(1));
        return f.major == format.major && f.sub == format.sub && f.kind == format.kind && f.block == format.block ? s_ok : e_type_not_accepted;
    }
    Va IsDiscontinuity(Context&) { return sample->gap ? s_ok : s_false; }
    Va SetDiscontinuity(Context& x) { return sample->gap = x.u32(1), s_ok; }
};
constexpr Method mapped_methods[] = {
    MEDIA_METHOD(Mapped, GetPointer), MEDIA_METHOD(Mapped, GetSize), MEDIA_METHOD(Mapped, GetTime), MEDIA_METHOD(Mapped, SetTime), MEDIA_METHOD(Mapped, IsSyncPoint),
    MEDIA_METHOD(Mapped, SetSyncPoint), MEDIA_METHOD(Mapped, IsPreroll), MEDIA_METHOD(Mapped, SetPreroll), MEDIA_METHOD(Mapped, GetActualDataLength),
    MEDIA_METHOD(Mapped, SetActualDataLength), MEDIA_METHOD(Mapped, GetMediaType), MEDIA_METHOD(Mapped, SetMediaType), MEDIA_METHOD(Mapped, IsDiscontinuity),
    MEDIA_METHOD(Mapped, SetDiscontinuity), MEDIA_MISSING(GetMediaTime), MEDIA_MISSING(SetMediaTime)};
constexpr Interface mapped_type{"SurfaceMediaSample", iid_media_sample, nullptr, mapped_methods};

Va DrawStream::GetBuffer(Context& x) {
    if (!x.arg(1)) return e_pointer;
    x.put(1, Va{});
    if (!committed) return e_not_committed;
    const auto s = next_sample(x, [&] { return !committed || flushing; });
    if (!s) return committed ? e_timeout : e_not_committed;
    const auto surface = Ptr::add(x, s->surface.get());
    Scratch cells(x, sizeof(Desc));
    x.memory.write(cells, Desc{});
    constexpr Dword wait = 1; // DDLOCK_WAIT
    if (const auto hr = Dword(x.invoke(surface.get(), 25, 0, cells, wait, 0)); failed(hr)) {
        s->complete(x, hr);
        return hr;
    }
    const auto d = x.memory.read<Desc>(cells);
    const auto k = known_pixel(pixel);
    const auto m = x.core.make<Mapped>();
    m->sample = s;
    m->held = Ptr::add(x, s->pointer(draw_sample_type));
    m->data = d.surface;
    m->size = Dword(d.pitch) * d.height;
    const auto& r = s->rect;
    if (k) m->format = picture_type(*k, {0, 0, r.right - r.left, r.bottom - r.top}, r, Dword(d.pitch) * 8 / k->bits, d.height, m->size, k->bits == 8 ? colors(x, palette.get()) : std::vector<Byte>());
    s->sync = true, s->gap = false;
    return x.give(x.arg(1), m, mapped_type);
}

Va DrawStream::Receive(Context& x) {
    const auto given = x.arg(1);
    if (!given) return e_pointer;
    if (state == State::stopped) return s_ok;
    if (flushing) return s_false;
    const auto keep = shared_from_this();
    const auto over_now = [&] { return state == State::stopped ? s_ok : s_false; };
    if (const auto mine = x.core.as<Mapped>(given)) {
        const auto t = mine->sample->start;
        wait_for(x, t);
        if (over()) return over_now();
        mine->received = true;
        mine->sample->start += segment.start, mine->sample->stop += segment.start;
        tell_quality(x, t);
        return s_ok;
    }
    const auto info = read_sample(x, given);
    if (info.format && known_type(info.format->sub) && VideoFormat::parse(*info.format)) format = *info.format;
    wait_for(x, info.start);
    const auto s = next_sample(x, [&] { return over(); });
    if (!s) return over_now();
    const auto hr = draw_picture(x, *s, info);
    if (info.start) s->start = segment.start + *info.start, s->stop = segment.start + info.stop.value_or(*info.start);
    s->complete(x, failed(hr) ? hr : s_ok);
    tell_quality(x, info.start);
    return s_ok;
}

constexpr Method stream_methods[] = {MEDIA_METHOD(DrawStream, GetFormat), MEDIA_METHOD(DrawStream, SetFormat), MEDIA_METHOD(DrawStream, GetDirectDraw),
                                     MEDIA_METHOD(DrawStream, SetDirectDraw), MEDIA_METHOD(DrawStream, CreateSample), MEDIA_METHOD(DrawStream, GetTimePerFrame)};
constexpr Interface draw_stream_type{"IDirectDrawMediaStream", iid_draw_stream, &stream_base_type, stream_methods};
constexpr Method allocator_methods[] = {
    MEDIA_METHOD(DrawStream, SetProperties), MEDIA_METHOD(DrawStream, GetProperties), MEDIA_METHOD(DrawStream, Commit), MEDIA_METHOD(DrawStream, Decommit),
    MEDIA_METHOD(DrawStream, GetBuffer), MEDIA_METHOD(DrawStream, ReleaseBuffer)};
constexpr Interface draw_allocator_type{"SurfaceAllocator", iid_allocator, nullptr, allocator_methods};

} // namespace

std::shared_ptr<Stream> make_draw_stream(Context& x) { return x.core.make<DrawStream>(); }

} // namespace transmute::win64::media::am
