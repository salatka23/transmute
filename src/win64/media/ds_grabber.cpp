#include "win64/media/ds_device.hpp"
#include "win64/media/ds_render.hpp"
#include "win64/media/ds_window.hpp"
#include "win64/media/registry.hpp"

#include <algorithm>
#include <bit>
#include <cmath>

// qedit.dll: the filter that shows a program the samples passing through, the
// renderer that throws them away, and the object that looks into media files.
namespace transmute::win64::media::ds {
namespace {

constexpr Guid iid_grabber = guid(0x6b652fff, 0x11fe, 0x4fce, {0x92, 0xad, 0x02, 0x66, 0xb5, 0xd7, 0xc7, 0x8f});
constexpr Guid iid_detector = guid(0x65bd0710, 0x24d2, 0x4ff7, {0x93, 0x24, 0xed, 0x2e, 0x5d, 0x3a, 0xba, 0xfa});

// ---- The sample grabber ------------------------------------------------

struct Grabber;

// What goes in comes out unchanged. The filters on both sides use the same type and allocator.
struct GrabberInput : InputPin {
    GrabberInput() : InputPin(u"Input", u"In") {}
    Grabber& grabber() const;
    Dword accept(Context& x, const Format& f) override;
    Va EnumMediaTypes(Context& x) override;
    Dword activate(Context& x) override { return allocator ? Dword(x.invoke(allocator.get(), 5)) : Dword(s_ok); }
    Va QualityNotify(Context&) override { return s_ok; }
    Va Receive(Context& x) override;
    Va EndOfStream(Context& x) override;
    Va BeginFlush(Context& x) override;
    Va EndFlush(Context& x) override;
    void new_segment(Context& x) override;
    Va GetAllocator(Context& x) override;
    Va NotifyAllocator(Context& x) override;
    Va GetAllocatorRequirements(Context& x) override;
};

struct GrabberOutput : OutputPin, Passing {
    GrabberOutput() : OutputPin(u"Output", u"Out") {}
    Grabber& grabber() const;
    std::vector<const Interface*> interfaces() const override { return {&pin_type, &quality_type, &passing_seeking_type, &position_type}; }
    Va passing_pin() override;
    Va QualityNotify(Context& x) override;
    Dword accept(Context& x, const Format& f) override;
    std::vector<Format> formats(Context& x) override;
    Va EnumMediaTypes(Context& x) override;
    Dword agree(Context& x) override;
    void buffers(Properties&) override {}
    Dword activate(Context&) override { return s_ok; }
    void deactivate(Context&) override {}
};

extern const Interface grabber_type;
struct Grabber : Filter {
    std::shared_ptr<GrabberInput> in;
    std::shared_ptr<GrabberOutput> out;
    Format wanted;
    bool one_shot{}, keeps{}, done{};
    std::optional<std::vector<Byte>> last;
    Ptr callback;
    bool with_buffer{};

    void setup(Context& x) {
        class_id = class_sample_grabber;
        in = add_pin<GrabberInput>(x);
        out = add_pin<GrabberOutput>(x);
    }
    std::vector<const Interface*> interfaces() const override { return {&filter_type, &grabber_type}; }
    void closing(Context& x) override {
        callback.reset();
        Filter::closing(x);
    }
    void stopping(Context&) override { done = false; }

    // Each part of the pattern counts only when those before it are given.
    bool fits(const Format& f) const {
        if (wanted.major == null_guid) return true;
        if (f.major != wanted.major) return false;
        if (wanted.sub == null_guid) return true;
        if (f.sub != wanted.sub) return false;
        if (wanted.kind == null_guid) return true;
        return f.kind == wanted.kind;
    }
    Dword receive(Context& x, Va sample) {
        if (state == State::stopped && in->connected()) return e_wrong_state;
        if (done) return s_false;
        const auto keep = shared_from_this();
        const auto info = read_sample(x, sample);
        if (info.format && in->connected()) in->format = *info.format;
        if (keeps) last = read_array<Byte>(x.memory, info.data, info.size);
        if (callback) {
            const auto to = Ptr::add(x, callback.get());
            const auto time = std::bit_cast<Va>(double(info.start.value_or(0)) / double(second));
            if (with_buffer) x.invoke_fp(to.get(), 4, {time, info.data, info.size}, {{0, 8, 0, 0}, 0});
            else x.invoke_fp(to.get(), 3, {time, sample}, {{0, 8, 0}, 0});
        }
        const auto hr = out->connected() ? out->deliver(x, sample) : Dword(s_ok);
        if (!one_shot) return hr;
        done = true;
        out->deliver_end(x);
        return s_false;
    }

    // ---- ISampleGrabber ----

    Va SetOneShot(Context& x) { return one_shot = x.u32(1), done = false, s_ok; }
    Va SetMediaType(Context& x) {
        wanted = x.arg(1) ? Format::read(x.memory, x.arg(1)) : Format{};
        return s_ok;
    }
    Va GetConnectedMediaType(Context& x) {
        if (!x.arg(1)) return e_pointer;
        if (!in->connected()) return e_not_connected;
        in->format.write(x, x.arg(1));
        return s_ok;
    }
    Va SetBufferSamples(Context& x) {
        keeps = x.u32(1);
        if (!keeps) last.reset();
        return s_ok;
    }
    Va GetCurrentBuffer(Context& x) {
        if (!keeps) return e_invalid_arg;
        if (!in->connected()) return e_not_connected;
        if (!x.arg(1)) return e_pointer;
        if (!last) return e_wrong_state;
        const auto size = Dword(last->size());
        if (x.arg(2)) {
            if (x.memory.read<Dword>(x.arg(1)) < size) return e_out_of_memory;
            x.memory.write(x.arg(2), last->data(), size);
        }
        x.put(1, size);
        return s_ok;
    }
    Va GetCurrentSample(Context&) { return e_not_impl; } // like in the original
    Va SetCallback(Context& x) {
        if (x.u32(2) > 1) return e_invalid_arg;
        callback = Ptr::add(x, x.arg(1));
        with_buffer = x.u32(2);
        return s_ok;
    }
};
constexpr Method grabber_methods[] = {MEDIA_METHOD(Grabber, SetOneShot), MEDIA_METHOD(Grabber, SetMediaType), MEDIA_METHOD(Grabber, GetConnectedMediaType),
                                      MEDIA_METHOD(Grabber, SetBufferSamples), MEDIA_METHOD(Grabber, GetCurrentBuffer), MEDIA_METHOD(Grabber, GetCurrentSample),
                                      MEDIA_METHOD(Grabber, SetCallback)};
constexpr Interface grabber_type{"ISampleGrabber", iid_grabber, nullptr, grabber_methods};

Grabber& GrabberInput::grabber() const { return static_cast<Grabber&>(filter()); }
Grabber& GrabberOutput::grabber() const { return static_cast<Grabber&>(filter()); }

Dword GrabberInput::accept(Context& x, const Format& f) {
    auto& g = grabber();
    if (!g.fits(f)) return s_false;
    return g.out->connected() ? ask_pin(x, g.out->peer.get(), f) : Dword(s_ok);
}
Va GrabberInput::EnumMediaTypes(Context& x) {
    const auto& o = *grabber().out;
    return o.connected() ? Dword(x.invoke(o.peer.get(), 12, x.arg(1))) : e_not_connected;
}
Va GrabberInput::Receive(Context& x) { return x.arg(1) ? grabber().receive(x, x.arg(1)) : e_pointer; }
Va GrabberInput::EndOfStream(Context& x) {
    if (!grabber().done) grabber().out->deliver_end(x);
    return s_ok;
}
Va GrabberInput::BeginFlush(Context& x) { return grabber().out->deliver_begin_flush(x), s_ok; }
Va GrabberInput::EndFlush(Context& x) {
    grabber().done = false;
    grabber().out->deliver_end_flush(x);
    return s_ok;
}
void GrabberInput::new_segment(Context& x) { grabber().out->deliver_segment(x, segment); }
Va GrabberInput::GetAllocator(Context& x) {
    if (const auto& next = grabber().out->sink; x.arg(1) && !allocator && next)
        if (const auto hr = Dword(x.invoke(next.get(), 3, x.arg(1))); !failed(hr)) return hr;
    return InputPin::GetAllocator(x);
}
Va GrabberInput::NotifyAllocator(Context& x) {
    const auto hr = InputPin::NotifyAllocator(x);
    const auto& next = grabber().out->sink;
    return hr == s_ok && next ? Dword(x.invoke(next.get(), 4, x.arg(1), x.arg(2))) : hr;
}
Va GrabberInput::GetAllocatorRequirements(Context& x) {
    const auto& next = grabber().out->sink;
    return next ? Dword(x.invoke(next.get(), 5, x.arg(1))) : e_not_impl;
}

Va GrabberOutput::passing_pin() { return grabber().in->Object::pointer(pin_type); }
Va GrabberOutput::QualityNotify(Context& x) {
    const auto& in = *grabber().in;
    const auto self = grabber().Object::pointer(filter_type);
    if (in.quality) return Dword(x.invoke(in.quality, 3, self, x.arg(2)));
    if (in.peer) if (const auto to = x.query(in.peer.get(), iid_quality)) return Dword(x.invoke(to.get(), 3, self, x.arg(2)));
    return e_not_found;
}
Dword GrabberOutput::accept(Context& x, const Format& f) {
    auto& g = grabber();
    if (!g.fits(f)) return s_false;
    return g.in->connected() ? ask_pin(x, g.in->peer.get(), f) : Dword(s_ok);
}
Va GrabberOutput::EnumMediaTypes(Context& x) {
    const auto& i = *grabber().in;
    return i.connected() ? Dword(x.invoke(i.peer.get(), 12, x.arg(1))) : e_not_connected;
}
std::vector<Format> GrabberOutput::formats(Context& x) {
    const auto& i = *grabber().in;
    return i.connected() ? formats_of(x, i.peer.get()) : std::vector<Format>();
}
Dword GrabberOutput::agree(Context& x) {
    auto& i = *grabber().in;
    if (!i.connected()) return s_ok;
    if (i.format != format) if (const auto hr = reconnect(x, i, format); failed(hr)) return hr;
    return i.allocator ? Dword(x.invoke(sink.get(), 4, i.allocator.get(), i.read_only)) : Dword(s_ok);
}

// ---- The renderer that shows nothing -----------------------------------

struct NullRenderer : TimedRenderer {
    NullRenderer() { class_id = class_null_renderer; }
    std::vector<const Interface*> interfaces() const override { return {&filter_type, &passing_seeking_type, &position_type}; }
    void setup(Context& x) { TimedRenderer::setup(x, u"In", u"In"); }
    Dword takes(Context&, const Format&) override { return s_ok; }
};

// ---- The media detector ------------------------------------------------

Va make_bstr(Context& x, std::u16string_view text) {
    Scratch copy(x, 2 * text.size() + 2);
    x.memory.write(copy, text.data(), 2 * text.size());
    return x.system("oleaut32.dll", "SysAllocStringLen", copy, text.size());
}

extern const Interface detector_type;
struct Detector : Object {
    Ptr graph, source, splitter, grabber, sink;
    std::vector<Ptr> streams;
    std::u16string file;
    Dword current{};
    std::optional<Dword> grabbing; // the stream that is connected to the grabber
    std::vector<const Interface*> interfaces() const override { return {&detector_type}; }

    void clear(Context& x) {
        if (graph && grabbing) if (const auto control = x.query(graph.get(), iid_control)) x.invoke(control.get(), 9);
        streams.clear();
        for (auto* p : {&sink, &grabber, &splitter, &source, &graph}) p->reset();
        file.clear();
        current = 0;
        grabbing.reset();
        x.settle();
    }
    void closing(Context& x) override { clear(x); }

    Dword add(Context& x, Va filter, std::u16string_view name) {
        const auto text = x.task_string(std::u16string(name));
        const auto hr = Dword(x.invoke(graph.get(), 3, filter, text));
        x.task_free(text);
        return hr;
    }
    static std::vector<Ptr> outputs(Context& x, Va filter) {
        std::vector<Ptr> list;
        for (auto& p : enumerate_pins(x, filter)) if (is_output(x, p.get())) list.push_back(std::move(p));
        return list;
    }
    // Finds the streams of the source. A stream of bytes gets a splitter.
    Dword open(Context& x) {
        streams = outputs(x, source.get());
        if (streams.empty()) return e_fail;
        Wanted w;
        w.merit = merit_do_not_use + 1, w.input = true;
        for (const auto& f : formats_of(x, streams[0].get())) w.input_types.push_back({f.major, f.sub});
        if (w.input_types.empty() || w.input_types[0][0] != major_stream) return s_ok;
        const auto bytes = std::move(streams[0]);
        streams.clear();
        for (const auto& found : find_filters(x, w)) {
            Scratch cells(x, 24);
            x.memory.write(cells, iid_filter);
            x.memory.write(cells + 16, Va{});
            if (failed(Dword(x.invoke(found.moniker.get(), 8, 0, 0, cells, cells + 16)))) continue;
            auto filter = Ptr::take(x.memory.read<Va>(cells + 16));
            if (failed(add(x, filter.get(), u"Splitter"))) continue;
            for (const auto& pin : enumerate_pins(x, filter.get())) {
                if (is_output(x, pin.get()) || failed(Dword(x.invoke(graph.get(), 7, bytes.get(), pin.get(), 0)))) continue;
                streams = outputs(x, filter.get());
                splitter = std::move(filter);
                return streams.empty() ? Dword(e_bad_media_type) : Dword(s_ok);
            }
            x.invoke(graph.get(), 4, filter.get());
        }
        return e_bad_media_type;
    }

    Va Filter(Context& x) {
        if (!x.arg(1)) return e_pointer;
        x.put(1, source.get());
        if (!source) return s_false;
        x.add_ref(source.get());
        return s_ok;
    }
    Va SetFilter(Context& x) {
        if (!x.arg(1)) return e_pointer;
        Ptr filter;
        if (const auto hr = x.query(x.arg(1), iid_filter, filter); failed(hr)) return hr;
        clear(x);
        auto hr = create_object(x, class_graph, iid_graph2, graph);
        if (!failed(hr)) hr = add(x, filter.get(), u"Source");
        if (!failed(hr)) source = std::move(filter), hr = open(x);
        if (failed(hr)) clear(x);
        return hr;
    }
    Va SetFilename(Context& x) {
        if (!x.arg(1)) return e_pointer;
        const auto path = x.text(x.arg(1), true);
        clear(x);
        auto hr = create_object(x, class_graph, iid_graph2, graph);
        if (!failed(hr)) {
            Scratch cell(x, 8);
            const auto name = x.task_string(u"Source"), text = x.task_string(path);
            hr = Dword(x.invoke(graph.get(), 14, text, name, cell));
            x.task_free(name);
            x.task_free(text);
            if (!failed(hr)) source = Ptr::take(x.memory.read<Va>(cell)), hr = open(x);
        }
        if (failed(hr)) return clear(x), hr;
        file = path;
        return s_ok;
    }
    Va Filename(Context& x) {
        if (!x.arg(1)) return e_pointer;
        x.put(1, file.empty() ? Va{} : make_bstr(x, file));
        return s_ok;
    }
    Va OutputStreams(Context& x) {
        if (!graph) return e_invalid_arg;
        return x.put(1, Dword(streams.size())) ? s_ok : e_pointer;
    }
    Va CurrentStream(Context& x) { return x.put(1, current) ? s_ok : e_pointer; }
    Va SetCurrentStream(Context& x) {
        if (x.u32(1) >= streams.size()) return e_invalid_arg;
        current = x.u32(1);
        return s_ok;
    }
    std::optional<Format> format(Context& x) {
        if (current >= streams.size()) return {};
        const auto list = formats_of(x, streams[current].get());
        return list.empty() ? std::nullopt : std::optional(list[0]);
    }
    Va StreamType(Context& x) {
        if (!x.arg(1)) return e_pointer;
        const auto f = format(x);
        return f ? x.put(1, f->major), s_ok : e_invalid_arg;
    }
    Va StreamTypeB(Context& x) {
        const auto f = format(x);
        if (!f) return e_invalid_arg;
        if (!x.arg(1)) return e_pointer;
        x.put(1, make_bstr(x, guid_text(f->major)));
        return s_ok;
    }
    Va StreamMediaType(Context& x) {
        if (!x.arg(1)) return e_pointer;
        const auto f = format(x);
        return f ? f->write(x, x.arg(1)), s_ok : e_invalid_arg;
    }
    Va StreamLength(Context& x) {
        if (!x.arg(1)) return e_pointer;
        if (current >= streams.size()) return e_invalid_arg;
        const auto seeking = x.query(streams[current].get(), iid_seeking);
        if (!seeking) return e_no_interface;
        Scratch cell(x, 8);
        const auto hr = Dword(x.invoke(seeking.get(), 10, cell));
        if (!failed(hr)) x.put(1, double(x.memory.read<Time>(cell)) / double(second));
        return hr;
    }
    Va FrameRate(Context& x) {
        if (!x.arg(1)) return e_pointer;
        const auto f = format(x);
        if (!f) return e_invalid_arg;
        const auto v = f->major == major_video ? VideoFormat::parse(*f) : std::nullopt;
        if (!v) return e_bad_media_type;
        x.put(1, v->frame_time ? double(second) / double(v->frame_time) : 0.0);
        return s_ok;
    }

    // ---- Pictures ----

    Dword connect_grabber(Context& x) {
        if (current >= streams.size()) return e_invalid_arg;
        if (grabbing == current) return s_ok;
        if (grabbing) return e_unexpected;
        const auto f = format(x);
        if (!f || f->major != major_video) return e_bad_media_type;
        if (const auto hr = create_object(x, class_sample_grabber, iid_filter, grabber); failed(hr)) return hr;
        if (const auto hr = create_object(x, class_null_renderer, iid_filter, sink); failed(hr)) return hr;
        const auto g = x.query(grabber.get(), iid_grabber);
        Format wanted;
        wanted.major = major_video, wanted.sub = rgb24, wanted.kind = format_video;
        Scratch type(x, Format::bytes);
        wanted.write(x, type);
        x.invoke(g.get(), 4, type);
        x.invoke(g.get(), 6, 1);
        if (const auto hr = add(x, grabber.get(), u"Grabber"); failed(hr)) return hr;
        if (const auto hr = add(x, sink.get(), u"Null renderer"); failed(hr)) return hr;
        const auto ends = enumerate_pins(x, grabber.get()), last = enumerate_pins(x, sink.get());
        if (const auto hr = Dword(x.invoke(graph.get(), 11, streams[current].get(), ends.at(0).get())); failed(hr)) return hr;
        if (const auto hr = Dword(x.invoke(graph.get(), 7, ends.at(1).get(), last.at(0).get(), 0)); failed(hr)) return hr;
        grabbing = current;
        return s_ok;
    }
    Dword picture(Context& x, double at, Picture& out) {
        if (const auto hr = connect_grabber(x); failed(hr)) return hr;
        const auto control = x.query(graph.get(), iid_control), seeking = x.query(graph.get(), iid_seeking), g = x.query(grabber.get(), iid_grabber);
        Scratch cells(x, 16);
        x.invoke(control.get(), 9);
        x.memory.write(cells, Time(std::llround(at * double(second))));
        if (const auto hr = Dword(x.invoke(seeking.get(), 14, cells, position_absolute, 0, position_none)); failed(hr)) return hr;
        if (const auto hr = Dword(x.invoke(control.get(), 8)); failed(hr)) return hr;
        if (const auto hr = Dword(x.invoke(control.get(), 10, 10'000, cells)); hr != s_ok) return failed(hr) ? hr : Dword(e_fail);
        const auto ours = x.core.as<Grabber>(grabber.get());
        if (!ours || !ours->last) return e_fail;
        const auto reader = PictureReader::open(ours->in->format);
        if (!reader) return e_bad_media_type;
        out = reader->read(*ours->last);
        return out.width ? s_ok : e_fail;
    }
    // A BITMAPINFOHEADER and the bits, 24 for each pixel.
    Dword bitmap(Context& x, double at, Long width, Long height, std::vector<Byte>& out) {
        Picture p;
        if (const auto hr = picture(x, at, p); failed(hr)) return hr;
        Dib d;
        d.h.width = width, d.h.height = height, d.h.planes = 1, d.h.bits = 24;
        out.resize(40 + image_bytes(d.h));
        d.h.image_size = Dword(out.size() - 40);
        std::memcpy(out.data(), &d.h, 40);
        p.store(d, std::span(out).subspan(40));
        return s_ok;
    }
    Va GetBitmapBits(Context& x) {
        const auto at = x.call.fp<double>(1);
        const auto size = x.arg(2), to = x.arg(3);
        const auto width = x.i32(4), height = x.i32(5);
        if (!size && !to) return e_pointer;
        if (width <= 0 || height <= 0 || width > 16384 || height > 16384) return e_invalid_arg;
        if (!to) return x.memory.write(size, Dword(40 + (Dword(width) * 3 + 3) / 4 * 4 * Dword(height))), s_ok;
        std::vector<Byte> bits;
        if (const auto hr = bitmap(x, at, width, height, bits); failed(hr)) return hr;
        x.memory.write(to, bits.data(), bits.size());
        return s_ok;
    }
    Va WriteBitmapBits(Context& x) {
        const auto at = x.call.fp<double>(1);
        const auto width = x.i32(2), height = x.i32(3);
        if (!x.arg(4)) return e_pointer;
        if (width <= 0 || height <= 0 || width > 16384 || height > 16384) return e_invalid_arg;
        const auto path = x.text(x.arg(4), true);
        std::vector<Byte> bits;
        if (const auto hr = bitmap(x, at, width, height, bits); failed(hr)) return hr;
        const Dword total = Dword(bits.size()) + 14, start = 54;
        const std::array<Byte, 14> head{'B', 'M', Byte(total), Byte(total >> 8), Byte(total >> 16), Byte(total >> 24), 0, 0, 0, 0, Byte(start)};
        bits.insert(bits.begin(), head.begin(), head.end());
        const auto text = x.task_string(path);
        const auto handle = x.kernel("CreateFileW", text, 0x40000000, 0, 0, 2, 0x80, 0);
        x.task_free(text);
        const auto error = [&] { return 0x80070000u | (Dword(x.kernel("GetLastError")) & 0xffff); };
        if (handle == ~Va{}) return error();
        Scratch data(x, bits.size() + 8);
        x.memory.write(data + 8, bits.data(), bits.size());
        const auto hr = Dword(x.kernel("WriteFile", handle, data + 8, bits.size(), data, 0)) ? Dword(s_ok) : error();
        x.close(handle);
        return hr;
    }
    Va EnterBitmapGrabMode(Context& x) {
        Picture p;
        return picture(x, x.call.fp<double>(1), p);
    }
    Va GetSampleGrabber(Context& x) {
        if (!x.arg(1)) return e_pointer;
        x.put(1, Va{});
        if (!grabber) return e_no_interface;
        auto g = x.query(grabber.get(), iid_grabber);
        x.put(1, g.detach());
        return s_ok;
    }
};
#define GET(name) {"get_" #name, bound<Detector, &Detector::name>}
#define PUT(name) {"put_" #name, bound<Detector, &Detector::Set##name>}
constexpr Method detector_methods[] = {GET(Filter), PUT(Filter), GET(OutputStreams), GET(CurrentStream), PUT(CurrentStream), GET(StreamType), GET(StreamTypeB), GET(StreamLength),
                                       GET(Filename), PUT(Filename), MEDIA_METHOD(Detector, GetBitmapBits), MEDIA_METHOD(Detector, WriteBitmapBits), GET(StreamMediaType),
                                       MEDIA_METHOD(Detector, GetSampleGrabber), GET(FrameRate), MEDIA_METHOD(Detector, EnterBitmapGrabMode)};
#undef GET
#undef PUT
constexpr Interface detector_type{"IMediaDet", iid_detector, nullptr, detector_methods};

} // namespace

std::span<const Class> ds_grabber_classes() {
    static constexpr Class classes[] = {{class_sample_grabber,
                                         [](Context& x) -> std::shared_ptr<Object> {
                                             auto g = x.core.make<Grabber>();
                                             g->setup(x);
                                             return g;
                                         }},
                                        {class_null_renderer, [](Context& x) { return make_renderer<NullRenderer>(x); }},
                                        {class_media_detector, [](Context& x) -> std::shared_ptr<Object> { return x.core.make<Detector>(); }}};
    return classes;
}

} // namespace transmute::win64::media::ds
