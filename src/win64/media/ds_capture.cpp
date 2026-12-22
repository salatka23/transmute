#include "win64/media/ds_capture.hpp"
#include "win64/media/guest_file.hpp"

#include <algorithm>
#include <cstring>

// The object that builds graphs for capturing, and the filter that makes a
// preview of what is captured.
namespace transmute::win64::media::ds {

// ---- Stream control ----------------------------------------------------

bool StreamControl::passes(Context& x, Filter& filter, Va pin, std::optional<Time> time) {
    constexpr Dword ec_stopped = 0x1a, ec_started = 0x1b;
    const auto due = [&](const std::optional<Time>& t) { return t && (*t == at_once || (time && *t <= *time)); };
    for (;;) {
        if (due(start_) && !(due(stop_) && *stop_ < *start_)) {
            start_.reset();
            flowing_ = true;
            filter.notify(x, ec_started, pin, start_cookie_);
        } else if (due(stop_)) {
            stop_.reset();
            flowing_ = false;
            filter.notify(x, ec_stopped, pin, stop_cookie_);
        } else {
            break;
        }
    }
    // Before a start that was asked for nothing passes.
    if (start_ && !(stop_ && *stop_ < *start_)) return false;
    return flowing_;
}
Va StreamControl::StartAt(Context& x) {
    start_ = x.arg(1) ? x.memory.read<Time>(x.arg(1)) : at_once;
    if (*start_ == endless) start_.reset(); // takes an earlier call back
    start_cookie_ = x.u32(2);
    return s_ok;
}
Va StreamControl::StopAt(Context& x) {
    stop_ = x.arg(1) ? x.memory.read<Time>(x.arg(1)) : at_once;
    if (*stop_ == endless) stop_.reset();
    extra_ = x.u32(2);
    stop_cookie_ = x.u32(3);
    return s_ok;
}
Va StreamControl::GetInfo(Context& x) {
    struct { Time start, stop; Dword start_cookie, stop_cookie, flags, gap; } info{};
    info.start = start_.value_or(0), info.stop = stop_.value_or(0);
    info.start_cookie = start_cookie_, info.stop_cookie = stop_cookie_;
    info.flags = (start_ ? 1 : 0) | (stop_ ? 2 : 0) | (flowing_ ? 0 : 4) | (extra_ ? 0x10 : 0);
    return x.put(1, info) ? s_ok : e_pointer;
}
namespace {
constexpr Method stream_control_methods[] = {MEDIA_METHOD(StreamControl, StartAt), MEDIA_METHOD(StreamControl, StopAt), MEDIA_METHOD(StreamControl, GetInfo)};
}
constexpr Interface stream_control_type{"IAMStreamControl", guid(0x36b73881, 0xc2c8, 0x11cf, {0x8b, 0x46, 0x00, 0x80, 0x5f, 0x6c, 0xef, 0x60}), nullptr,
                                        stream_control_methods};

namespace {

// ---- The smart tee -----------------------------------------------------

struct Tee;

struct TeeInput : InputPin {
    Tee& tee() const;
    Dword receive(Context& x, Va sample, SampleInfo& info) override;
    Va EndOfStream(Context& x) override;
    void begin_flush(Context& x) override;
    void end_flush(Context& x) override;
    void new_segment(Context& x) override;
    Dword activate(Context& x) override {
        if (allocator) if (const auto hr = Dword(x.invoke(allocator.get(), 5)); failed(hr)) return hr;
        return InputPin::activate(x);
    }
};

// Both give out what comes in: one the samples themselves, the other copies
// without times, and only as fast as they are shown.
struct TeeOutput : OutputPin, StreamControl {
    explicit TeeOutput(std::u16string name) : OutputPin(std::move(name)) {}
    Tee& tee() const;
    bool captures() const;
    std::vector<const Interface*> interfaces() const override { return {&pin_type, &quality_type, &stream_control_type}; }
    Dword accept(Context& x, const Format& f) override;
    std::vector<Format> formats(Context& x) override;
    Va EnumMediaTypes(Context& x) override;
    Dword agree(Context& x) override;
    void buffers(Properties& p) override { p.count = std::max(p.count, Long(1)), p.size = std::max(p.size, size); }
    Dword activate(Context& x) override { return captures() ? Dword(s_ok) : OutputPin::activate(x); }
    void deactivate(Context& x) override { if (!captures()) OutputPin::deactivate(x); }
    Long size{};
};

struct Tee : Filter {
    std::shared_ptr<TeeInput> in;
    std::shared_ptr<TeeOutput> capture, preview;
    void setup(Context& x) {
        class_id = class_smart_tee;
        in = add_pin<TeeInput>(x);
        capture = add_pin<TeeOutput>(x, u"Capture");
        preview = add_pin<TeeOutput>(x, u"Preview");
    }
    // Nothing arrives before the graph runs.
    Dword settled(Context&, Dword) override { return state == State::paused ? s_cant_cue : s_ok; }

    Dword receive(Context& x, Va sample, const SampleInfo& info) {
        const auto keep = shared_from_this();
        Dword hr = s_ok;
        const bool captured = capture->connected();
        if (captured && capture->passes(x, *this, capture->Object::pointer(pin_type), info.start)) hr = capture->deliver(x, sample);
        if (!preview->connected() || !preview->passes(x, *this, preview->Object::pointer(pin_type), info.start)) return hr;
        Ptr copy;
        // A picture for which there is no room is not shown.
        if (failed(preview->get_buffer(x, copy, OutputPin::no_wait))) return hr;
        if (Dword(x.invoke(copy.get(), 4)) < info.size) return captured ? hr : Dword(e_overflow);
        Scratch cell(x, 8);
        x.invoke(copy.get(), 3, cell);
        const auto data = read_array<Byte>(x.memory, info.data, info.size);
        x.memory.write(x.memory.read<Va>(cell), data.data(), data.size());
        x.invoke(copy.get(), 12, info.size);
        SampleInfo o;
        o.sync = info.sync, o.preroll = info.preroll, o.format = info.format;
        describe_sample(x, copy.get(), o);
        const auto shown = preview->deliver(x, copy.get());
        return captured ? hr : shown;
    }
};
Tee& TeeInput::tee() const { return static_cast<Tee&>(filter()); }
Tee& TeeOutput::tee() const { return static_cast<Tee&>(filter()); }
bool TeeOutput::captures() const { return tee().capture.get() == this; }

Dword TeeInput::receive(Context& x, Va sample, SampleInfo& info) { return tee().receive(x, sample, info); }
Va TeeInput::EndOfStream(Context& x) {
    if (const auto hr = ready(x)) return hr == e_not_connected ? hr : Dword(s_ok);
    for (const auto& o : {tee().capture, tee().preview}) o->deliver_end(x);
    return s_ok;
}
void TeeInput::begin_flush(Context& x) { for (const auto& o : {tee().capture, tee().preview}) o->deliver_begin_flush(x); }
void TeeInput::end_flush(Context& x) { for (const auto& o : {tee().capture, tee().preview}) o->deliver_end_flush(x); }
void TeeInput::new_segment(Context& x) { for (const auto& o : {tee().capture, tee().preview}) o->deliver_segment(x, segment); }

Va TeeOutput::EnumMediaTypes(Context& x) { return tee().in->connected() ? OutputPin::EnumMediaTypes(x) : Va(e_not_connected); }
std::vector<Format> TeeOutput::formats(Context& x) {
    const auto& in = *tee().in;
    if (!in.connected()) return {};
    auto list = formats_of(x, in.peer.get());
    list.insert(list.begin(), in.format);
    return list;
}
bool same_kind(const Format& a, const Format& b) { return a.major == b.major && a.sub == b.sub && a.kind == b.kind && a.block == b.block; }
Dword TeeOutput::accept(Context& x, const Format& f) {
    const auto& in = *tee().in;
    if (!in.connected()) return s_false;
    return same_kind(f, in.format) ? Dword(s_ok) : ask_pin(x, in.peer.get(), f);
}
Dword TeeOutput::agree(Context& x) {
    auto& in = *tee().in;
    if (!in.connected()) return e_not_connected;
    if (!same_kind(in.format, format)) if (const auto hr = reconnect(x, in, format); failed(hr)) return hr;
    if (!in.allocator) return e_no_allocator;
    // The preview reads the samples after those who capture have seen them.
    if (captures()) return Dword(x.invoke(sink.get(), 4, in.allocator.get(), 1));
    Scratch cell(x, sizeof(Properties));
    if (const auto hr = Dword(x.invoke(in.allocator.get(), 4, cell)); failed(hr)) return hr;
    size = x.memory.read<Properties>(cell).size;
    return OutputPin::agree(x);
}

// ---- The graph builder -------------------------------------------------

// {fb6c428x-0353-11d1-905f-0000c0cc16ba}
constexpr Guid pin_category(Dword n) { return guid(0xfb6c4280 | n, 0x0353, 0x11d1, {0x90, 0x5f, 0x00, 0x00, 0xc0, 0xcc, 0x16, 0xba}); }
constexpr Guid category_capture = pin_category(1), category_preview = pin_category(2);
constexpr Guid look_upstream = guid(0xac798be0, 0x98e3, 0x11d1, {0xb3, 0xf1, 0x00, 0xaa, 0x00, 0x37, 0x61, 0xc5});
constexpr Guid look_downstream = guid(0xac798be1, 0x98e3, 0x11d1, {0xb3, 0xf1, 0x00, 0xaa, 0x00, 0x37, 0x61, 0xc5});
constexpr Guid pin_properties = guid(0x9b00f101, 0x1567, 0x11d1, {0xb3, 0xf1, 0x00, 0xaa, 0x00, 0x37, 0x61, 0xc5});
constexpr Guid iid_property_set = guid(0x31efac30, 0x515c, 0x11d0, {0xa9, 0xaa, 0x00, 0xaa, 0x00, 0x61, 0xbe, 0x93});
constexpr Guid iid_graph_builder = old_guid(0x56a868a9);
constexpr Guid iid_file_sink = guid(0xa2104830, 0x7c70, 0x11cf, {0x8b, 0xce, 0x00, 0xaa, 0x00, 0xa3, 0xf1, 0xa6});
constexpr Dword s_no_preview_pin = 0x4027e;

std::optional<Guid> category_of(Context& x, Va pin) {
    const auto set = x.query(pin, iid_property_set);
    if (!set) return {};
    Scratch cells(x, 40);
    x.memory.write(cells, pin_properties);
    if (failed(Dword(x.invoke(set.get(), 4, cells, 0, 0, 0, cells + 16, 16, cells + 32)))) return {};
    return x.memory.read<Guid>(cells + 16);
}

struct Search {
    std::optional<Guid> category, major;
    bool unconnected{};
    bool fits(Context& x, Va pin) const {
        if (unconnected && connected_to(x, pin)) return false;
        if (category && category_of(x, pin) != category) return false;
        return !major || std::ranges::any_of(formats_of(x, pin), [&](const Format& f) { return f.major == *major; });
    }
};

extern const Interface builder_type;
struct CaptureBuilder : Object {
    Ptr graph;
    std::vector<const Interface*> interfaces() const override { return {&builder_type}; }
    void closing(Context&) override { graph.reset(); }

    static std::vector<Ptr> pins(Context& x, Va filter, bool output) {
        std::vector<Ptr> list;
        for (auto& p : enumerate_pins(x, filter)) if (is_output(x, p.get()) == output) list.push_back(std::move(p));
        return list;
    }
    static std::optional<Guid> given(Context& x, unsigned i) { return x.arg(i) ? std::optional(x.id(i)) : std::nullopt; }
    Dword need_graph(Context& x) { return graph ? Dword(s_ok) : create_object(x, class_graph, iid_graph_builder, graph); }
    Dword add(Context& x, Va filter, const std::u16string& name) {
        const auto text = x.task_string(name);
        const auto hr = Dword(x.invoke(graph.get(), 3, filter, text));
        x.task_free(text);
        return hr;
    }

    Va SetFiltergraph(Context& x) {
        if (!x.arg(1)) return e_pointer;
        if (graph) return e_unexpected;
        graph = Ptr::add(x, x.arg(1));
        return s_ok;
    }
    Va GetFiltergraph(Context& x) {
        if (!x.arg(1)) return e_pointer;
        x.put(1, graph.get());
        if (!graph) return e_unexpected;
        x.add_ref(graph.get());
        return s_ok;
    }

    // ---- Finding things ----

    // The n-th pin of a filter that fits, or the pin itself.
    static Ptr find(Context& x, Va source, bool output, const Search& s, Dword n = 0) {
        if (auto pin = x.query(source, iid_pin)) return !n && is_output(x, pin.get()) == output && s.fits(x, pin.get()) ? std::move(pin) : Ptr();
        const auto filter = x.query(source, iid_filter);
        if (!filter) return {};
        for (auto& p : pins(x, filter.get(), output)) if (s.fits(x, p.get()) && !n--) return std::move(p);
        return {};
    }
    // A pin that is free, at the source or behind what is connected to it.
    static Ptr find_free(Context& x, Va source, const Search& s, int depth = 0) {
        if (depth > 64) return {};
        std::vector<Ptr> outputs;
        if (auto pin = x.query(source, iid_pin)) outputs.push_back(std::move(pin));
        else if (const auto filter = x.query(source, iid_filter)) outputs = pins(x, filter.get(), true);
        for (auto& p : outputs) if (s.fits(x, p.get())) return std::move(p);
        for (const auto& p : outputs)
            if (const auto peer = connected_to(x, p.get()))
                if (const auto info = pin_info(x, peer.get()); info.filter)
                    if (auto found = find_free(x, info.filter.get(), s, depth + 1)) return found;
        return {};
    }
    Va FindPin(Context& x) {
        const auto out = x.arg(7);
        if (!x.arg(1) || !out) return e_pointer;
        x.memory.write(out, Va{});
        auto pin = find(x, x.arg(1), x.u32(2), {given(x, 3), given(x, 4), bool(x.u32(5))}, x.u32(6));
        if (!pin) return e_fail;
        x.memory.write(out, pin.detach());
        return s_ok;
    }

    // Asks the pins of one direction, what they are connected to, and so on.
    static Dword look(Context& x, Va filter, bool downstream, const Guid& id, Va out, int depth = 0) {
        if (depth > 64) return e_fail;
        for (const auto& p : pins(x, filter, downstream)) {
            if (!failed(ask(x, p.get(), id, out)) || !failed(look_behind(x, p.get(), downstream, id, out, depth))) return s_ok;
        }
        return e_fail;
    }
    static Dword look_behind(Context& x, Va pin, bool downstream, const Guid& id, Va out, int depth) {
        const auto peer = connected_to(x, pin);
        if (!peer) return e_fail;
        if (!failed(ask(x, peer.get(), id, out))) return s_ok;
        const auto info = pin_info(x, peer.get());
        if (!info.filter) return e_fail;
        if (!failed(ask(x, info.filter.get(), id, out))) return s_ok;
        return look(x, info.filter.get(), downstream, id, out, depth + 1);
    }
    static Dword ask(Context& x, Va object, const Guid& id, Va out) {
        Ptr found;
        const auto hr = x.query(object, id, found);
        if (!failed(hr)) x.memory.write(out, found.detach());
        return hr;
    }
    static Dword find_interface(Context& x, const std::optional<Guid>& category, const std::optional<Guid>& major, Va source, const Guid& id, Va out) {
        if (category == look_upstream) return look(x, source, false, id, out);
        if (category == look_downstream) return look(x, source, true, id, out);
        if (!failed(ask(x, source, id, out))) return s_ok;
        if (!category) {
            if (!failed(look(x, source, true, id, out))) return s_ok;
            return look(x, source, false, id, out);
        }
        const auto pin = find(x, source, true, {category, major, false});
        if (!pin) return e_no_interface;
        if (!failed(ask(x, pin.get(), id, out)) || !failed(look_behind(x, pin.get(), true, id, out, 0))) return s_ok;
        return look(x, source, false, id, out);
    }
    Va FindInterface(Context& x) {
        const auto out = x.arg(5);
        if (!out || !x.arg(3) || !x.arg(4)) return e_pointer;
        x.memory.write(out, Va{});
        const auto filter = x.query(x.arg(3), iid_filter);
        if (!filter) return e_no_interface;
        return find_interface(x, given(x, 1), given(x, 2), filter.get(), x.id(4), out);
    }

    // ---- Connecting ----

    Dword connect(Context& x, Va pin, Va filter) {
        Dword hr = e_fail;
        for (const auto& in : pins(x, filter, false)) {
            if (connected_to(x, in.get())) continue;
            hr = Dword(x.invoke(graph.get(), 11, pin, in.get()));
            if (!failed(hr)) return s_ok; // other outputs of a filter in between do not matter
        }
        return hr;
    }
    static bool is_tee(Context& x, Va filter) {
        Scratch cell(x, 16);
        return !failed(Dword(x.invoke(filter, 3, cell))) && x.memory.read<Guid>(cell) == class_smart_tee;
    }
    // The pin of the tee behind a pin that captures. It is put there if need be.
    Dword through_tee(Context& x, Ptr& pin, bool preview) {
        Ptr tee;
        if (const auto peer = connected_to(x, pin.get())) {
            tee = pin_info(x, peer.get()).filter;
            if (!tee || !is_tee(x, tee.get())) return e_invalid_arg;
        } else {
            if (const auto hr = create_object(x, class_smart_tee, iid_filter, tee); failed(hr)) return hr;
            if (const auto hr = add(x, tee.get(), u"Smart Tee"); failed(hr)) return hr;
            if (const auto hr = connect(x, pin.get(), tee.get()); failed(hr)) return x.invoke(graph.get(), 4, tee.get()), hr;
        }
        auto outputs = pins(x, tee.get(), true);
        if (outputs.size() != 2) return e_fail;
        pin = std::move(outputs[preview]);
        return connected_to(x, pin.get()) ? e_invalid_arg : Dword(s_ok);
    }

    Va RenderStream(Context& x) {
        const auto source = x.arg(3), compressor = x.arg(4), renderer = x.arg(5);
        if (!source) return e_pointer;
        if (const auto hr = need_graph(x); failed(hr)) return hr;
        const auto category = given(x, 1), major = given(x, 2);
        Dword good = s_ok;
        Ptr pin;
        if (!category) {
            pin = find_free(x, source, {{}, major, true});
            if (!pin) return major ? s_ok : e_fail; // a stream that is not there needs nothing
        } else if (*category == category_preview && find(x, source, true, {category, major, false})) {
            pin = find(x, source, true, {category, major, true});
            if (!pin) return e_fail;
        } else if (*category == category_preview || *category == category_capture) {
            const bool preview = *category == category_preview;
            pin = find(x, source, true, {category_capture, major, false});
            if (!pin) return e_invalid_arg;
            const bool one_pin = bool(x.query(source, iid_pin));
            if (preview || one_pin || !find(x, source, true, {category_preview, major, false})) {
                if (const auto hr = through_tee(x, pin, preview); failed(hr)) return hr;
            } else if (connected_to(x, pin.get())) {
                return e_invalid_arg;
            }
            if (preview) good = s_no_preview_pin;
        } else {
            pin = find(x, source, true, {category, major, true});
            if (!pin) return e_invalid_arg;
        }
        if (compressor) {
            if (failed(connect(x, pin.get(), compressor))) return e_fail;
            pin = find(x, compressor, true, {{}, {}, true});
            if (!pin) return e_fail;
        }
        const auto hr = renderer ? connect(x, pin.get(), renderer) : Dword(x.invoke(graph.get(), 12, pin.get()));
        return hr == s_ok ? good : hr;
    }

    Va SetOutputFileName(Context& x) {
        const auto type = x.arg(1), path = x.arg(2), out_mux = x.arg(3), out_sink = x.arg(4);
        if (!type || !path || !out_mux) return e_pointer;
        x.memory.write(out_mux, Va{});
        if (out_sink) x.memory.write(out_sink, Va{});
        const auto kind = x.id(1);
        if (kind == stream_asf) return e_invalid_arg; // there is no writer for these
        if (const auto hr = need_graph(x); failed(hr)) return hr;
        const bool avi = kind == stream_avi;
        Ptr mux, writer;
        // Other types are classes of filters that write a file themselves.
        if (const auto hr = create_object(x, avi ? class_file_writer : kind, iid_filter, writer); failed(hr)) return hr;
        auto sink = x.query(writer.get(), iid_file_sink);
        if (!sink) return e_no_interface;
        auto hr = Dword(x.invoke(sink.get(), 3, path, 0));
        if (!failed(hr)) hr = add(x, writer.get(), avi ? u"File Writer" : u"File Sink");
        if (failed(hr)) return hr;
        if (avi) {
            hr = create_object(x, class_avi_mux, iid_filter, mux);
            if (!failed(hr)) hr = add(x, mux.get(), u"Mux");
            if (!failed(hr)) hr = connect(x, pins(x, mux.get(), true).at(0).get(), writer.get());
            if (failed(hr)) {
                if (mux) x.invoke(graph.get(), 4, mux.get());
                x.invoke(graph.get(), 4, writer.get());
                return hr;
            }
        }
        x.memory.write(out_mux, (avi ? mux : writer).detach());
        if (out_sink) x.memory.write(out_sink, sink.detach());
        return s_ok;
    }

    Va ControlStream(Context& x) {
        const auto category = given(x, 1), major = given(x, 2);
        const auto start = x.arg(4), stop = x.arg(5);
        const auto start_cookie = x.u32(6) & 0xffff, stop_cookie = x.u32(7) & 0xffff;
        std::vector<Ptr> filters;
        if (x.arg(3)) {
            if (auto f = x.query(x.arg(3), iid_filter)) filters.push_back(std::move(f));
        } else if (graph) {
            Scratch cell(x, 16);
            if (failed(Dword(x.invoke(graph.get(), 5, cell)))) return e_fail;
            const auto list = Ptr::take(x.memory.read<Va>(cell));
            while (Dword(x.invoke(list.get(), 3, 1, cell, 0)) == s_ok) filters.push_back(Ptr::take(x.memory.read<Va>(cell)));
        }
        Dword result = e_fail;
        for (const auto& f : filters) {
            Scratch cell(x, 8);
            if (failed(find_interface(x, category, major, f.get(), stream_control_type.id, cell))) continue;
            const auto control = Ptr::take(x.memory.read<Va>(cell));
            auto hr = Dword(x.invoke(control.get(), 3, start, start_cookie));
            if (!failed(hr)) hr = Dword(x.invoke(control.get(), 4, stop, 0, stop_cookie));
            if (failed(result) || failed(hr)) result = hr;
            if (failed(hr)) break;
        }
        return result;
    }

    // ---- Files made before they are filled ----

    Va AllocCapFile(Context& x) {
        if (!x.arg(1)) return e_pointer;
        GuestFile f;
        if (!f.open(x, x.text(x.arg(1), true), GuestFile::write, 0, GuestFile::open_always)) return 0x80070000 | f.error();
        const auto size = x.arg(2);
        const bool done = !size || f.size(x) >= size || f.write_at(x, size - 1, std::array<Byte, 1>{});
        f.close(x);
        return done ? s_ok : e_fail;
    }
    // Copies the part of a file that holds data.
    Va CopyCaptureFile(Context& x) {
        if (!x.arg(1) || !x.arg(2)) return e_pointer;
        const auto progress = Ptr::add(x, x.arg(4));
        const bool may_stop = x.u32(3);
        const auto to = x.text(x.arg(2), true);
        GuestFile in, out;
        if (!in.open(x, x.text(x.arg(1), true), GuestFile::read, 1, GuestFile::open_existing)) return 0x80070000 | in.error();
        std::uint64_t end = 0;
        for (const auto size = in.size(x); end + 8 <= size;) {
            const auto head = in.bytes(x, end, 8);
            std::array<Dword, 2> riff{};
            if (head.size() == 8) std::memcpy(riff.data(), head.data(), 8);
            if (riff[0] != fourcc('R', 'I', 'F', 'F')) break;
            end = std::min<std::uint64_t>(size, end + 8 + (std::uint64_t(riff[1]) + 1) / 2 * 2);
        }
        if (!end) end = in.size(x);
        Dword hr = s_ok;
        if (!out.open(x, to, GuestFile::write, 0, GuestFile::create_always)) hr = 0x80070000 | out.error();
        for (std::uint64_t at = 0; hr == s_ok && at < end;) {
            const auto part = in.bytes(x, at, std::size_t(std::min<std::uint64_t>(end - at, 1 << 20)));
            if (part.empty() || !out.write_at(x, at, part)) hr = e_fail;
            at += part.size();
            if (hr == s_ok && progress && Dword(x.invoke(progress.get(), 3, at * 100 / end)) == s_false && may_stop) hr = s_false;
        }
        in.close(x);
        out.close(x);
        return hr;
    }
};
constexpr Method builder_methods[] = {
    MEDIA_METHOD(CaptureBuilder, SetFiltergraph), MEDIA_METHOD(CaptureBuilder, GetFiltergraph), MEDIA_METHOD(CaptureBuilder, SetOutputFileName),
    MEDIA_METHOD(CaptureBuilder, FindInterface), MEDIA_METHOD(CaptureBuilder, RenderStream), MEDIA_METHOD(CaptureBuilder, ControlStream),
    MEDIA_METHOD(CaptureBuilder, AllocCapFile), MEDIA_METHOD(CaptureBuilder, CopyCaptureFile), MEDIA_METHOD(CaptureBuilder, FindPin)};
constexpr Interface builder_type{"ICaptureGraphBuilder2", guid(0x93e5a4e0, 0x2d50, 0x11d2, {0xab, 0xfa, 0x00, 0xa0, 0xc9, 0xc6, 0xe3, 0x8d}), nullptr, builder_methods};

} // namespace

std::span<const Class> ds_capture_classes() {
    static constexpr Class classes[] = {{class_smart_tee,
                                         [](Context& x) -> std::shared_ptr<Object> {
                                             auto t = x.core.make<Tee>();
                                             t->setup(x);
                                             return t;
                                         }},
                                        {class_capture_builder2, [](Context& x) -> std::shared_ptr<Object> { return x.core.make<CaptureBuilder>(); }}};
    return classes;
}

} // namespace transmute::win64::media::ds
