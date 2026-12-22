#include "win64/media/evr.hpp"

#include <algorithm>
#include <cmath>
#include <numeric>

// The video mixer: up to sixteen streams of pictures drawn over each other
// onto a Direct3D 9 surface. The first stream leads: its samples say when
// there is something to show.
namespace transmute::win64::media::mf {
namespace {

constexpr Guid required_samples = guid(0x18802c61, 0x324b, 0x4952, {0xab, 0xd0, 0x17, 0x6f, 0xf5, 0xc6, 0x96, 0xff});
constexpr Guid iid_quality_advise = guid(0xec15e2e9, 0xe36b, 0x4f7c, {0x87, 0x58, 0x77, 0xd4, 0x52, 0xef, 0x4c, 0xe7});
constexpr Guid iid_mixer_control = guid(0xa5c6c53f, 0xc202, 0x4aa5, {0x96, 0x95, 0x17, 0x5b, 0xa8, 0xc5, 0x08, 0xa5});
constexpr Guid iid_mixer_control2 = guid(0x8459616d, 0x966e, 0x4930, {0xb6, 0x58, 0x54, 0xfa, 0x7e, 0x5a, 0x16, 0xd3});
constexpr Dword most_streams = 16, test_only = 1; // MFT_SET_TYPE_TEST_ONLY
constexpr std::array output_formats{&video_rgb32, &video_argb32};

struct Input {
    Dword id{};
    Share place;
    Ptr type;       // the object of the program
    Items items;    // as they were when the type was set
    Ptr sample;     // the last one it got
    bool fresh{};   // which was not shown yet
    std::shared_ptr<PlainAttributes> attributes;
};

extern const Interface mixer_transform_type, mixer_client_type, mixer_clock_type, mixer_quality_type, mixer_device_type, mixer_service_type, stream_control_type, stream_mapper_type;

struct Mixer : Object, Attributes, Mixing {
    std::vector<std::shared_ptr<Input>> inputs; // in the order they are drawn; the leading one comes first
    std::shared_ptr<PlainAttributes> settings;
    Ptr output, manager, host;
    Items output_items;
    Va device{}; // a handle of the manager
    bool streaming{}, processed{};

    std::vector<const Interface*> interfaces() const override {
        return {&mixer_transform_type, &attributes_type, &mixer_quality_type, &mixer_clock_type, &mixer_client_type, &mixer_service_type, &mixer_bitmap_type,
                &stream_mapper_type, &processor_type, &stream_control_type, &mixer_device_type};
    }
    void setup(Context& x) {
        items.set(sa_d3d_aware, 1);
        settings = x.core.make<PlainAttributes>();
        const Share all;
        std::vector<Byte> bytes(sizeof all);
        std::memcpy(bytes.data(), &all, sizeof all);
        settings->items.set(zoom_rect, Value::bytes(std::move(bytes)));
        add(x, 0);
    }
    void closing(Context& x) override {
        for (const auto& i : std::exchange(inputs, {})) drop(x, *i);
        x.core.release(x, *settings);
        output.reset(), host.reset();
        forget_manager(x);
    }

    // ---- Streams ----

    void add(Context& x, Dword id) {
        const auto i = std::make_shared<Input>();
        i->id = id;
        i->attributes = x.core.make<PlainAttributes>();
        i->attributes->items.set(required_samples, 1);
        inputs.push_back(i);
    }
    void drop(Context& x, Input& i) {
        i.sample.reset(), i.type.reset();
        x.core.release(x, *i.attributes);
    }
    std::shared_ptr<Input> input(Dword id) const {
        const auto it = std::ranges::find(inputs, id, [](const auto& i) { return i->id; });
        return it == inputs.end() ? nullptr : *it;
    }
    Input& lead() const { return *inputs.front(); }
    bool typed() const override { return lead().type && output; }
    bool mode_chosen() const override { return processed; }
    void repaint(Context&) override {} // the presenter asks when it wants to
    void flush() {
        for (const auto& i : inputs) i->sample.reset(), i->fresh = false;
    }

    Va GetStreamLimits(Context& x) {
        if (!x.arg(1) || !x.arg(2) || !x.arg(3) || !x.arg(4)) return e_pointer;
        x.put(1, 1u), x.put(2, most_streams), x.put(3, 1u), x.put(4, 1u);
        return s_ok;
    }
    Va GetStreamCount(Context& x) {
        if (!x.arg(1) || !x.arg(2)) return e_pointer;
        x.put(1, Dword(inputs.size())), x.put(2, 1u);
        return s_ok;
    }
    Va GetStreamIDs(Context& x) {
        if (!x.arg(2) || !x.arg(4)) return e_pointer;
        if (x.u32(1) < inputs.size() || !x.u32(3)) return e_buffer_small;
        std::vector<Dword> ids;
        for (const auto& i : inputs) ids.push_back(i->id);
        std::ranges::sort(ids);
        x.memory.write(x.arg(2), ids.data(), 4 * ids.size());
        x.put(4, Dword{});
        return s_ok;
    }
    struct StreamInfo { Dword flags, size, more, alignment; };
    Va GetInputStreamInfo(Context& x) {
        if (!x.arg(2)) return e_pointer;
        if (!input(x.u32(1))) return e_stream_number;
        const Dword removable = 0x200, optional = 0x400;
        x.put(2, Time{});
        x.memory.write(x.arg(2) + 8, StreamInfo{x.u32(1) ? removable | optional : 0, 0, 0, 0});
        return s_ok;
    }
    Va GetOutputStreamInfo(Context& x) {
        if (!x.arg(2)) return e_pointer;
        if (x.u32(1)) return e_stream_number;
        x.put(2, std::array<Dword, 3>{7, 0, 0}); // whole samples of one size with one buffer each
        return s_ok;
    }
    Va give(Context& x, unsigned out, PlainAttributes& a) {
        if (!x.arg(out)) return e_pointer;
        a.add_ref();
        x.put(out, a.pointer(attributes_type));
        return s_ok;
    }
    Va GetAttributes(Context& x) { return give(x, 1, *settings); }
    Va GetInputStreamAttributes(Context& x) {
        const auto i = input(x.u32(1));
        return i ? give(x, 2, *i->attributes) : Va{e_stream_number};
    }
    Va DeleteInputStream(Context& x) {
        const auto i = input(x.u32(1));
        if (!i || !i->id) return e_stream_number;
        std::erase(inputs, i);
        drop(x, *i);
        return s_ok;
    }
    Va AddInputStreams(Context& x) {
        if (!x.arg(2)) return e_pointer;
        if (!x.u32(1) || x.u32(1) > most_streams - inputs.size()) return e_invalid_arg;
        const auto ids = read_array<Dword>(x.memory, x.arg(2), x.u32(1));
        for (auto i = ids.begin(); i != ids.end(); ++i)
            if (input(*i) || std::find(ids.begin(), i, *i) != i) return e_invalid_arg;
        for (const auto id : ids) add(x, id);
        return s_ok;
    }

    // ---- Types ----

    void forget_manager(Context& x) {
        if (manager && device) x.invoke(manager.get(), 5, std::exchange(device, 0)); // CloseDeviceHandle
        device = 0;
        manager.reset();
    }
    // Whether there is a device to work with.
    Dword ready(Context& x) {
        if (!manager) return e_not_initialized;
        if (device && !Dword(x.invoke(manager.get(), 6, device))) return s_ok; // TestDevice
        if (device) x.invoke(manager.get(), 5, std::exchange(device, 0));
        const Scratch cell(x, 8);
        if (const auto hr = Dword(x.invoke(manager.get(), 4, cell)); failed(hr)) return hr; // OpenDeviceHandle
        device = x.memory.read<Va>(cell);
        return s_ok;
    }
    Va SetInputType(Context& x) {
        const auto i = input(x.u32(1));
        if (!i) return e_stream_number;
        const bool test = x.u32(3) & test_only;
        if (!x.arg(2)) {
            if (test) return e_invalid_arg;
            i->type.reset(), i->sample.reset(), i->fresh = false;
            i->items = {};
            if (!i->id) output.reset(), output_items = {};
            return s_ok;
        }
        if (const auto hr = ready(x); failed(hr)) return hr;
        if (i->id && !lead().type) return e_invalid_request;
        auto next = read_items(x, x.arg(2));
        if (next.id(mt_major_type) != major_video || !next.u32(mt_independent, 0) || !plane_of(next, true)) return e_media_type;
        if (test) return s_ok;
        i->type = Ptr::add(x, x.arg(2));
        i->items = std::move(next);
        return s_ok;
    }
    Va SetOutputType(Context& x) {
        if (x.u32(1)) return e_stream_number;
        const bool test = x.u32(3) & test_only;
        if (!x.arg(2)) {
            if (test) return e_invalid_arg;
            output.reset(), output_items = {};
            return s_ok;
        }
        if (!lead().type) return e_media_type;
        auto next = read_items(x, x.arg(2));
        const auto subtype = next.id(mt_subtype);
        if (next.id(mt_major_type) != major_video || !next.u32(mt_independent, 0) || !subtype || !convertible(*subtype)) return e_media_type;
        if (test) return s_ok;
        output = Ptr::add(x, x.arg(2));
        output_items = std::move(next);
        return s_ok;
    }
    Va current_type(Context& x, unsigned out, const Ptr& type) {
        if (!x.arg(out)) return e_pointer;
        if (!type) return e_type_not_set;
        x.put(out, Ptr::add(x, type.get()).detach());
        return s_ok;
    }
    Va GetInputCurrentType(Context& x) {
        const auto i = input(x.u32(1));
        return i ? current_type(x, 2, i->type) : Va{e_stream_number};
    }
    Va GetOutputCurrentType(Context& x) { return x.u32(1) ? e_stream_number : current_type(x, 2, output); }
    // The same picture in each of the formats: what is shown of the leading stream.
    Va GetOutputAvailableType(Context& x) {
        if (!x.arg(3)) return e_pointer;
        if (x.u32(1)) return e_stream_number;
        if (!lead().type) return e_type_not_set;
        if (x.u32(2) >= output_formats.size()) return e_no_more_types;
        const auto part = shown_of(lead().items).part;
        struct { Dword x{}, y{}; Long width, height; } area{0, 0, Long(part.width), Long(part.height)}; // MFVideoArea
        const auto bytes = [&] {
            std::vector<Byte> b(sizeof area);
            std::memcpy(b.data(), &area, sizeof area);
            return Value::bytes(std::move(b));
        };
        Items t;
        t.set(mt_major_type, Value::id(major_video));
        t.set(mt_subtype, Value::id(*output_formats[x.u32(2)]));
        t.set(mt_frame_size, Value::u64(ratio(part.width, part.height)));
        t.set(mt_aspect, Value::u64(lead().items.u64(mt_aspect).value_or(ratio(1, 1))));
        if (const auto rate = lead().items.u64(mt_frame_rate)) t.set(mt_frame_rate, Value::u64(*rate));
        t.set(mt_geometric_aperture, bytes());
        t.set(mt_minimum_aperture, bytes());
        t.set(mt_interlace, 2); // progressive
        t.set(mt_independent, 1);
        t.set(mt_fixed_size, 1);
        t.set(mt_sample_size, part.width * part.height * 4);
        const auto type = make_media_type(x, std::move(t));
        x.put(3, type->pointer(media_type_type));
        return s_ok;
    }

    // ---- Pictures ----

    Va GetInputStatus(Context& x) {
        if (!x.arg(2)) return e_pointer;
        if (!typed()) return e_type_not_set;
        const auto i = input(x.u32(1));
        if (!i) return e_stream_number;
        x.put(2, Dword(!i->fresh));
        return s_ok;
    }
    Va GetOutputStatus(Context& x) {
        if (!x.arg(1)) return e_pointer;
        if (!typed()) return e_type_not_set;
        x.put(1, Dword(lead().fresh));
        return s_ok;
    }
    Va SetOutputBounds(Context&) { return s_ok; }
    Va ProcessMessage(Context& x) {
        switch (x.u32(1)) {
        case 0: flush(); return s_ok;                         // MFT_MESSAGE_COMMAND_FLUSH
        case 1: return s_ok;                                  // MFT_MESSAGE_COMMAND_DRAIN
        case 2:                                               // MFT_MESSAGE_SET_D3D_MANAGER
            forget_manager(x);
            if (!x.arg(2)) return s_ok;
            manager = x.query(x.arg(2), iid_manager9);
            return manager ? s_ok : e_no_interface;
        case 0x10000000: streaming = true; return s_ok;       // MFT_MESSAGE_NOTIFY_BEGIN_STREAMING
        case 0x10000001: streaming = false; flush(); return s_ok;
        case 0x10000002: case 0x10000003: return s_ok;        // the end and the start of a stream
        default: return e_not_impl;
        }
    }
    Va ProcessInput(Context& x) {
        if (!x.arg(2)) return e_pointer;
        const auto i = input(x.u32(1));
        if (!i) return e_stream_number;
        if (!typed() || !i->type) return e_type_not_set;
        if (i->fresh) return e_not_accepting;
        i->sample = Ptr::add(x, x.arg(2));
        i->fresh = true;
        return s_ok;
    }

    Share zoom() const {
        Share s;
        if (const auto* b = settings->items.blob(zoom_rect); b && b->size() >= sizeof s) std::memcpy(&s, b->data(), sizeof s);
        return s.valid() && s.left < s.right && s.top < s.bottom ? s : Share{};
    }
    // Draws one stream where it belongs, with the proportions it has.
    Dword draw(Context& x, const Input& i, Picture& out) {
        const auto sample = Ptr::add(x, i.sample.get());
        auto shown = shown_of(i.items);
        const auto colors = colors_of(i.items);
        const auto place = i.place;
        auto part = i.id ? Share{} : zoom();
        const auto target = shown_of(output_items);
        auto plane = plane_of(i.items, true);
        if (!plane) return e_media_type;
        Surface source;
        if (const auto surface = surface_of(x, sample.get())) {
            if (const auto hr = load_surface(x, surface.get(), source); failed(hr)) return hr;
        } else {
            if (const auto hr = read_sample(x, sample.get(), source.bytes); failed(hr)) return hr;
            source.plane = *plane;
        }
        if (part.left > 0 || part.top > 0 || part.right < 1 || part.bottom < 1) {
            const auto w = float(shown.part.width), h = float(shown.part.height);
            const Box inner{shown.part.x + Dword(part.left * w), shown.part.y + Dword(part.top * h), std::max(1u, Dword(std::lround((part.right - part.left) * w))),
                            std::max(1u, Dword(std::lround((part.bottom - part.top) * h)))};
            shown.across = Dword(std::lround(double(shown.across) * 1024 * (part.right - part.left)));
            shown.down = Dword(std::lround(double(shown.down) * 1024 * (part.bottom - part.top)));
            shown.part = inner;
        }
        shown.part.width = std::min(shown.part.width, source.plane.width - std::min(source.plane.width, shown.part.x));
        shown.part.height = std::min(shown.part.height, source.plane.height - std::min(source.plane.height, shown.part.y));
        // The sides of the output count as its type says, whatever its pixels are.
        const auto left = std::lround(place.left * float(out.width)), top = std::lround(place.top * float(out.height));
        auto w = double(std::lround(place.right * float(out.width)) - left), h = double(std::lround(place.bottom * float(out.height)) - top);
        auto dx = 0., dy = 0.;
        if (shown.across && shown.down && target.across && target.down && w > 0 && h > 0) {
            const auto pixel = double(target.across) * out.height / (double(target.down) * out.width); // width of one over its height
            const auto wanted = double(shown.across) / shown.down / pixel;                              // width over height, in pixels
            if (w / h > wanted) dx = w - h * wanted;
            else dy = h - w / wanted;
            if (dx < 1) dx = 0;
            if (dy < 1) dy = 0;
        }
        const Box box{Dword(left + std::lround(dx / 2)), Dword(top + std::lround(dy / 2)), Dword(std::lround(w - dx)), Dword(std::lround(h - dy))};
        if (!box.width || !box.height || !shown.part.width || !shown.part.height) return s_ok;
        const Plane to{video_rgb32, Dword(out.width), Dword(out.height), out.width * 4, 0, {}};
        const std::span bytes(reinterpret_cast<Byte*>(out.pixels.data()), 4 * out.pixels.size());
        return convert_picture(source.plane, shown.part, colors, source.bytes, to, box, {}, bytes) ? s_ok : e_stream_data;
    }
    // What the streams have now, or with `again` what was shown last.
    Dword compose(Context& x, bool again, Picture& out, std::optional<Time>& time, std::optional<Time>& duration) {
        if (!lead().sample) {
            if (!again) return e_need_input;
            std::ranges::fill(out.pixels, streaming ? 0xff000000 | swapped_color(background) : 0);
            return s_ok;
        }
        if (!again && !lead().fresh) return e_need_input;
        const Scratch cell(x, 8);
        const auto sample = Ptr::add(x, lead().sample.get());
        if (!failed(Dword(x.invoke(sample.get(), 35, cell)))) time = x.memory.read<Time>(cell);
        if (!failed(Dword(x.invoke(sample.get(), 37, cell)))) duration = x.memory.read<Time>(cell);
        std::ranges::fill(out.pixels, 0xff000000 | swapped_color(background));
        std::vector<Dword> used;
        for (const auto list = inputs; const auto& i : list) {
            if (!i->sample || !i->type) continue;
            if (const auto hr = draw(x, *i, out); failed(hr)) return hr;
            if (!again && std::exchange(i->fresh, false)) used.push_back(i->id);
        }
        processed = true;
        if (changes_picture()) out = Mixing::compose(out, Share{}, out.width, out.height);
        if (host) {
            const auto events = Ptr::add(x, host.get());
            for (const auto id : used) x.invoke(events.get(), 3, ec_sample_needed, id, 0);
        }
        return s_ok;
    }
    static Dword swapped_color(Dword c) { return (c & 0xff) << 16 | (c & 0xff00) | (c >> 16 & 0xff); }

    Va ProcessOutput(Context& x) {
        struct OutputBuffer { Dword stream, pad; Va sample; Dword status, pad2; Va events; };
        if (x.u32(2) != 1 || !x.arg(3)) return e_invalid_arg;
        const auto b = x.memory.read<OutputBuffer>(x.arg(3));
        if (b.stream) return e_stream_number;
        if (!typed()) return e_type_not_set;
        if (!b.sample) return e_invalid_arg;
        const auto surface = surface_of(x, b.sample);
        if (!surface) return e_invalid_arg;
        const auto layout = surface_layout(x, surface.get());
        if (!layout) return e_invalid_arg;
        bool again = false;
        if (const auto desired = x.query(b.sample, iid_desired_sample)) {
            const Scratch cells(x, 16);
            again = !failed(Dword(x.invoke(desired.get(), 3, cells, cells + 8)));
        }
        if (!again && !lead().fresh) return e_need_input;
        Picture picture(Long(layout->width), Long(layout->height));
        std::optional<Time> time, duration;
        if (const auto hr = compose(x, again, picture, time, duration); failed(hr)) return hr;
        Surface out{*layout, std::vector<Byte>(4 * picture.pixels.size())};
        out.plane.stride = std::ptrdiff_t(layout->width) * 4;
        if (layout->subtype == video_rgb32 || layout->subtype == video_argb32) std::memcpy(out.bytes.data(), picture.pixels.data(), out.bytes.size());
        else {
            Items t; // in the format of the surface
            t.set(mt_subtype, Value::id(layout->subtype));
            t.set(mt_frame_size, Value::u64(ratio(layout->width, layout->height)));
            const auto plane = plane_of(t, false);
            const Plane from{video_rgb32, layout->width, layout->height, out.plane.stride, 0, {}};
            const Box all{0, 0, layout->width, layout->height};
            const auto pixels = std::exchange(out.bytes, std::vector<Byte>(picture_size(layout->subtype, layout->width, layout->height).value_or(0)));
            if (!plane || !convert_picture(from, all, {}, pixels, *plane, all, colors_of(output_items), out.bytes)) return e_media_type;
            out.plane = *plane;
        }
        if (const auto hr = store_surface(x, surface.get(), out); failed(hr)) return hr;
        if (time) x.invoke(b.sample, 36, Va(*time));
        if (duration) x.invoke(b.sample, 38, Va(*duration));
        x.put(4, Dword{});
        return s_ok;
    }

    // ---- Order and places of the streams ----

    Va SetStreamZOrder(Context& x) {
        const auto z = x.u32(2);
        if (z >= inputs.size()) return e_invalid_arg;
        const auto i = input(x.u32(1));
        if (!i) return e_stream_number;
        if (!z != !i->id) return e_invalid_request; // the bottom belongs to the leading stream
        std::erase(inputs, i);
        inputs.insert(inputs.begin() + z, i);
        return s_ok;
    }
    Va GetStreamZOrder(Context& x) {
        if (!x.arg(2)) return e_pointer;
        const auto i = input(x.u32(1));
        if (!i) return e_stream_number;
        x.put(2, Dword(std::ranges::find(inputs, i) - inputs.begin()));
        return s_ok;
    }
    Va SetStreamOutputRect(Context& x) {
        if (!x.arg(2)) return e_pointer;
        const auto i = input(x.u32(1));
        if (!i) return e_stream_number;
        const auto r = x.memory.read<Share>(x.arg(2));
        if (!r.valid()) return e_invalid_arg;
        i->place = r;
        return s_ok;
    }
    Va GetStreamOutputRect(Context& x) {
        if (!x.arg(2)) return e_pointer;
        const auto i = input(x.u32(1));
        if (!i) return e_stream_number;
        x.put(2, i->place);
        return s_ok;
    }
    Va MapOutputCoordinateToInputStream(Context& x) {
        if (!x.arg(5) || !x.arg(6)) return e_pointer;
        const auto i = input(x.u32(4));
        if (x.u32(3) || !i) return e_stream_number;
        if (!typed()) return e_type_not_set;
        const auto w = i->place.right - i->place.left, h = i->place.bottom - i->place.top;
        if (!(w > 0) || !(h > 0)) return e_invalid_arg;
        x.put(5, (x.call.fp<float>(1) - i->place.left) / w);
        x.put(6, (x.call.fp<float>(2) - i->place.top) / h);
        return s_ok;
    }

    // ---- The rest ----

    Va InitServicePointers(Context& x) {
        if (!x.arg(1)) return e_pointer;
        host = look_up(x, x.arg(1), service_render, iid_events);
        return s_ok;
    }
    Va ReleaseServicePointers(Context&) { return host.reset(), s_ok; }
    Va GetDeviceID(Context& x) { return x.put(1, iid_device9) ? s_ok : e_pointer; }
    Va GetService(Context& x) {
        if (!x.arg(1) || !x.arg(2) || !x.arg(3)) return e_pointer;
        x.put(3, Va{});
        if (x.id(1) != service_mixer) return e_service;
        const auto wanted = x.id(2);
        for (const auto* f : {&mixer_bitmap_type, &processor_type, &stream_control_type, &stream_mapper_type})
            if (wanted == f->id || (f->base && wanted == f->base->id)) return query(x, wanted, x.arg(3));
        return e_no_interface;
    }
    Va Fine(Context&) { return s_ok; }
    Va SetDropMode(Context& x) { return x.u32(1) ? mf_error(0xa028) : Dword(s_ok); }
    Va SetQualityLevel(Context& x) { return x.u32(1) ? mf_error(0xa029) : Dword(s_ok); }
    Va GetZero(Context& x) { return x.put(1, Dword{}) ? s_ok : e_pointer; }
    Va DropTime(Context&) { return mf_error(0xa02a); }
};

constexpr Method transform_methods[] = {
    MEDIA_METHOD(Mixer, GetStreamLimits), MEDIA_METHOD(Mixer, GetStreamCount), MEDIA_METHOD(Mixer, GetStreamIDs), MEDIA_METHOD(Mixer, GetInputStreamInfo),
    MEDIA_METHOD(Mixer, GetOutputStreamInfo), MEDIA_METHOD(Mixer, GetAttributes), MEDIA_METHOD(Mixer, GetInputStreamAttributes), MEDIA_MISSING(GetOutputStreamAttributes),
    MEDIA_METHOD(Mixer, DeleteInputStream), MEDIA_METHOD(Mixer, AddInputStreams), MEDIA_MISSING(GetInputAvailableType), MEDIA_METHOD(Mixer, GetOutputAvailableType),
    MEDIA_METHOD(Mixer, SetInputType), MEDIA_METHOD(Mixer, SetOutputType), MEDIA_METHOD(Mixer, GetInputCurrentType), MEDIA_METHOD(Mixer, GetOutputCurrentType),
    MEDIA_METHOD(Mixer, GetInputStatus), MEDIA_METHOD(Mixer, GetOutputStatus), MEDIA_METHOD(Mixer, SetOutputBounds), MEDIA_MISSING(ProcessEvent),
    MEDIA_METHOD(Mixer, ProcessMessage), MEDIA_METHOD(Mixer, ProcessInput), MEDIA_METHOD(Mixer, ProcessOutput),
};
constexpr Interface mixer_transform_type{"IMFTransform.Mixer", iid_transform, nullptr, transform_methods};
constexpr Method client_methods[] = {MEDIA_METHOD(Mixer, InitServicePointers), MEDIA_METHOD(Mixer, ReleaseServicePointers)};
constexpr Interface mixer_client_type{"IMFTopologyServiceLookupClient.Mixer", iid_service_client, nullptr, client_methods};
constexpr Method clock_methods[] = {{"OnClockStart", bound<Mixer, &Mixer::Fine>}, {"OnClockStop", bound<Mixer, &Mixer::Fine>}, {"OnClockPause", bound<Mixer, &Mixer::Fine>},
                                    {"OnClockRestart", bound<Mixer, &Mixer::Fine>}, {"OnClockSetRate", bound<Mixer, &Mixer::Fine>}};
constexpr Interface mixer_clock_type{"IMFClockStateSink.Mixer", iid_clock_sink, nullptr, clock_methods};
constexpr Method quality_methods[] = {MEDIA_METHOD(Mixer, SetDropMode), MEDIA_METHOD(Mixer, SetQualityLevel), {"GetDropMode", bound<Mixer, &Mixer::GetZero>},
                                      {"GetQualityLevel", bound<Mixer, &Mixer::GetZero>}, MEDIA_METHOD(Mixer, DropTime)};
constexpr Interface mixer_quality_type{"IMFQualityAdvise.Mixer", iid_quality_advise, nullptr, quality_methods};
constexpr Method device_methods[] = {MEDIA_METHOD(Mixer, GetDeviceID)};
constexpr Interface mixer_device_type{"IMFVideoDeviceID.Mixer", iid_video_device_id, nullptr, device_methods};
constexpr Method service_methods[] = {MEDIA_METHOD(Mixer, GetService)};
constexpr Interface mixer_service_type{"IMFGetService.Mixer", iid_get_service, nullptr, service_methods};
constexpr Method order_methods[] = {MEDIA_METHOD(Mixer, SetStreamZOrder), MEDIA_METHOD(Mixer, GetStreamZOrder), MEDIA_METHOD(Mixer, SetStreamOutputRect),
                                    MEDIA_METHOD(Mixer, GetStreamOutputRect)};
constexpr Interface order_type{"IMFVideoMixerControl.Mixer", iid_mixer_control, nullptr, order_methods};
constexpr Method preference_methods[] = {MEDIA_METHOD(Mixing, SetMixingPrefs), MEDIA_METHOD(Mixing, GetMixingPrefs)};
constexpr Interface stream_control_type{"IMFVideoMixerControl2.Mixer", iid_mixer_control2, &order_type, preference_methods};
constexpr Method mapper_methods[] = {MEDIA_METHOD(Mixer, MapOutputCoordinateToInputStream)};
constexpr Interface stream_mapper_type{"IMFVideoPositionMapper.Mixer", iid_position_mapper, nullptr, mapper_methods};

} // namespace

std::shared_ptr<Object> make_mixer(Context& x) {
    auto m = x.core.make<Mixer>();
    m->setup(x);
    return m;
}
bool is_own_mixer(Context& x, Va mixer) { return bool(x.core.as<Mixer>(mixer)); }
Dword mix_picture(Context& x, Va mixer, bool again, Long width, Long height, Picture& out, std::optional<Time>& time) {
    const auto m = x.core.as<Mixer>(mixer);
    if (!m) return e_invalid_arg;
    if (!m->typed()) return e_type_not_set;
    out = Picture(width, height);
    std::optional<Time> duration;
    return m->compose(x, again, out, time, duration);
}

} // namespace transmute::win64::media::mf
