#pragma once

#include "win64/media/ds_render.hpp"
#include "win64/media/ds_window.hpp"

#include <algorithm>

// A renderer that converts samples to pictures and shows them in its window with GDI.
namespace transmute::win64::media::ds {

extern const Interface overlay_type, pin_connection_type, quality_properties_type, draw_video_type, property_set_type;

// For the formats that surfaces can have, by the subtype alone.
std::optional<PictureReader> open_kind(const Format& f);

struct VideoInput : RendererInput {
    using RendererInput::RendererInput;
    std::vector<const Interface*> interfaces() const override { return {&pin_type, &input_type, &quality_type, &overlay_type, &pin_connection_type}; }

    // IOverlay: there is a window, but no overlay in it.
    Va GetWindowHandle(Context& x) {
        const auto window = dynamic_cast<VideoWindow&>(renderer()).window;
        if (!x.arg(1)) return e_pointer;
        return window && x.put(1, window) ? s_ok : e_wrong_state;
    }
    Va NoOverlay(Context&) { return e_not_impl; }

    Va NotifyEndOfStream(Context&) { return e_not_impl; }
    Va IsEndPin(Context&) { return s_ok; }
};

struct VideoRenderer : TimedRenderer, VideoWindow {
    std::optional<PictureReader> reader;
    std::vector<Byte> bits; // of the last sample
    Picture shown;          // the same as a picture
    bool stale{};           // not yet converted
    bool aborted{}, still{}; // closed by the user; drawn before it ran
    Dword drawn{}, dropped{}, first_drawn{}, last_drawn{};

    VideoRenderer() { class_id = class_video_renderer; }
    std::vector<const Interface*> interfaces() const override {
        return {&filter_type, &basic_video2_type, &video_window_type, &passing_seeking_type, &position_type, &filter_quality_type, &quality_properties_type, &draw_video_type,
                &property_set_type};
    }
    void setup(Context& x) {
        in = add_pin<VideoInput>(x, u"Input", u"In");
        arrival = x.make_event(true);
        change = x.make_event(false);
        create_window(x, shared_from_this());
    }
    void closing(Context& x) override {
        TimedRenderer::closing(x);
        destroy_window(x);
    }

    Dword takes(Context&, const Format& f) override {
        if (f.kind != format_video) return s_false;
        const Guid known[] = {rgb8, rgb565, rgb555, rgb24, rgb32, media_guid(fourcc('Y', 'U', 'Y', '2')), media_guid(fourcc('U', 'Y', 'V', 'Y')), media_guid(fourcc('Y', 'V', '1', '2'))};
        if (std::ranges::find(known, f.sub) == std::end(known)) return s_false;
        return PictureReader::open(f) ? s_ok : s_false;
    }
    Dword taken(Context& x) override {
        reader = PictureReader::open(in->format);
        if (!reader) return e_type_not_accepted;
        const auto before = video;
        connected_as(x, in->format);
        if (before && before->bitmap.width == video->bitmap.width && rows(before->bitmap) == rows(video->bitmap)) return s_ok;
        if (state != State::stopped) notify(x, ec_video_size, Dword(video_width()) | Dword(video_height()) << 16, 0);
        return s_ok;
    }
    void lost(Context&) override {
        video.reset();
        forget();
    }

    // ---- Streaming ----

    void forget() override {
        TimedRenderer::forget();
        bits.clear();
        shown = {};
        stale = false;
    }
    Dword begin(Context& x) override {
        aborted = false;
        TimedRenderer::begin(x);
        show(x);
        return s_ok;
    }
    void run(Context& x) override {
        first_drawn = last_drawn = 0, drawn = dropped = 0;
        show(x);
        TimedRenderer::run(x);
    }
    Dword arrived_sample(Context& x, SampleInfo& info) override {
        if (aborted) return arrive(x), e_unexpected;
        bits = read_array<Byte>(x.memory, info.data, info.size);
        stale = true;
        still = state == State::paused;
        if (still) present(x, info);
        return s_ok;
    }
    void due(Context& x, SampleInfo& info, std::optional<Time> late) override {
        // Pictures that come too late are left out, but not many in a row.
        if (late && *late > second / 10 && now_ms() - last_drawn < 200) return void(++dropped);
        if (!still || drawn) present(x, info);
        last_drawn = now_ms();
        if (!drawn++) first_drawn = last_drawn;
    }

    virtual void present(Context& x, const SampleInfo&) { draw(x); }

    const Picture* picture() override {
        if (stale && reader) shown = reader->read(bits);
        stale = false;
        return shown.width ? &shown : nullptr;
    }
    void user_closed(Context& x) override {
        aborted = true;
        ++generation;
        x.set_event(change);
        notify(x, ec_user_abort);
    }
    Dword current_image(Context& x, Va size, Va out) override {
        auto h = video->bitmap;
        const auto header = video->header();
        const auto room = Dword(header.size() + (h.image_size ? h.image_size : image_bytes(h)));
        if (!out) return x.memory.write(size, room), s_ok;
        if (state != State::paused) return vfw_error(0x225); // VFW_E_NOT_PAUSED
        if (bits.empty()) return e_unexpected;
        if (x.memory.read<Dword>(size) < room) return e_out_of_memory;
        x.memory.write(size, room);
        x.memory.write(out, header.data(), header.size());
        x.memory.write(out + header.size(), bits.data(), std::min<std::size_t>(bits.size(), room - header.size()));
        return s_ok;
    }

    // ---- IQualProp ----

    Va FramesDroppedInRenderer(Context& x) { return x.put(1, dropped) ? s_ok : e_pointer; }
    Va FramesDrawn(Context& x) { return x.put(1, drawn) ? s_ok : e_pointer; }
    Va AvgFrameRate(Context& x) {
        const auto span = last_drawn - first_drawn;
        return x.put(1, drawn > 1 && span ? Dword(100'000ull * (drawn - 1) / span) : 0u) ? s_ok : e_pointer; // in hundredths
    }
    Va Unmeasured(Context& x) { return x.arg(1) ? e_not_impl : e_pointer; }

    // ---- IDirectDrawVideo, IKsPropertySet: no surfaces are used ----

    Dword switches{};
    Va GetSwitches(Context& x) { return x.put(1, switches) ? s_ok : e_pointer; }
    Va SetSwitches(Context& x) { return switches = x.u32(1), s_ok; }
    Va GetSurfaceType(Context& x) { return x.put(1, 0u) ? s_ok : e_pointer; }
    Va NoDraw(Context&) { return e_not_impl; }
    Va NoProperty(Context&) { return 0x80070492; } // E_PROP_SET_UNSUPPORTED
};

} // namespace transmute::win64::media::ds
