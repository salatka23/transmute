#include "win64/media/am.hpp"

#include <algorithm>

// AMMultiMediaStream: the graph that plays a file into the streams of a
// program, and what amstream.dll exports.
namespace transmute::win64::media::am {
namespace {

// Flags of AddMediaStream and of OpenFile.
enum : Dword { add_default_renderer = 1 };
enum : Dword { render_existing, render_all, render_none, render_kind = 3, open_no_clock = 4, open_run = 8 };
constexpr Dword init_no_thread = 1;

constexpr Guid class_dsound = class_dsound_renderer;
constexpr Guid iid_graph_builder = old_guid(0x56a868a9);

extern const Interface multimedia_type;

struct MultiMedia : Object {
    std::shared_ptr<StreamFilter> filter;
    std::vector<Ptr> held; // references on it as a filter and as itself
    Ptr graph, control, settings; // the last two are its IMediaControl and IMediaFilter
    Dword type{}, flags{}, state{};
    bool typed{};
    Va end_event{};

    std::vector<const Interface*> interfaces() const override { return {&multimedia_type}; }

    static std::shared_ptr<Object> create(Context& x) {
        const auto m = x.core.make<MultiMedia>();
        m->filter = x.core.make<StreamFilter>();
        m->held.push_back(Ptr::take(m->filter->Object::pointer(stream_filter_type)));
        m->held.push_back(Ptr::add(x, m->held.front().get()));
        m->end_event = m->filter->finished = x.make_event(true);
        return m;
    }
    void closing(Context& x) override {
        for (const auto& s : filter->streams)
            if (const auto own = x.core.as<Stream>(s.get()); own && own->parent == pointer(multimedia_type)) own->parent = 0;
        filter->finished = 0;
        held.clear();
        settings.reset(), control.reset(), graph.reset();
        x.close(std::exchange(end_event, 0));
    }

    Dword take_graph(Context& x, Ptr g) {
        if (const auto hr = x.query(g.get(), iid_control, control); failed(hr)) return hr;
        if (const auto hr = x.query(g.get(), iid_media_filter, settings); failed(hr)) return hr;
        graph = std::move(g);
        Scratch name(x, 40);
        put_text(x.memory, name, 20, u"MediaStreamFilter", true);
        return Dword(x.invoke(graph.get(), 3, held.front().get(), name));
    }
    Dword need_graph(Context& x) {
        if (graph) return s_ok;
        Ptr g;
        if (const auto hr = create_object(x, flags & init_no_thread ? class_graph_no_thread : class_graph, iid_graph_builder, g); failed(hr)) return hr;
        return take_graph(x, std::move(g));
    }

    // ---- IMultiMediaStream

    Va GetInformation(Context& x) {
        constexpr Dword has_seeking = 4, clock_supported = 1; // MMSSF_SUPPORTSEEK, MMSSF_HASCLOCK
        x.put(1, (filter->seekable ? has_seeking : 0) | (filter->clock ? clock_supported : 0));
        x.put(2, type);
        return s_ok;
    }
    Va GetMediaStream(Context& x) { return filter->GetMediaStream(x); }
    Va EnumMediaStreams(Context& x) { return filter->EnumMediaStreams(x); }
    Va GetState(Context& x) { return x.put(1, state) ? s_ok : e_pointer; }
    Va SetState(Context& x) { return set_state(x, x.u32(1)); }
    Dword set_state(Context& x, Dword to) {
        if (to > 1) return e_invalid_arg;
        if (const auto hr = need_graph(x); failed(hr)) return hr;
        const auto keep = shared_from_this();
        Dword hr = s_ok;
        if (to) {
            x.reset_event(end_event);
            hr = Dword(x.invoke(control.get(), 7));
            if (failed(hr)) return hr;
            Scratch cell(x, 8);
            x.invoke(control.get(), 10, infinite, cell);
            hr = s_ok;
        } else {
            hr = Dword(x.invoke(control.get(), 9));
            if (failed(hr)) return hr;
        }
        state = to;
        return hr;
    }
    Va GetTime(Context& x) { return filter->now(x, x.arg(1)); }
    Va GetDuration(Context& x) {
        if (!x.arg(1)) return e_pointer;
        if (!graph) return e_no_interface;
        const auto seeking = x.query(graph.get(), iid_seeking);
        if (!seeking) return e_no_interface;
        x.put(1, Time{});
        return failed(Dword(x.invoke(seeking.get(), 10, x.arg(1)))) ? (x.put(1, Time{}), s_false) : s_ok;
    }
    Va Seek(Context& x) {
        const auto seeking = graph ? x.query(graph.get(), iid_seeking) : Ptr();
        if (!seeking) return ms_error(4); // MS_E_NOSEEKING
        Scratch cell(x, 8);
        x.memory.write(cell, x.arg(1));
        return Dword(x.invoke(seeking.get(), 14, cell, position_absolute, 0, position_none));
    }
    Va GetEndOfStreamEventHandle(Context& x) { return x.put(1, end_event) ? s_ok : e_pointer; }

    // ---- IAMMultiMediaStream

    Va Initialize(Context& x) {
        const auto wanted = x.u32(1);
        if (wanted > type_transform || (typed && wanted != type)) return e_invalid_arg;
        if (x.arg(3)) {
            if (graph) return e_invalid_arg;
            if (const auto hr = take_graph(x, Ptr::add(x, x.arg(3))); failed(hr)) return hr;
        }
        type = wanted, typed = true;
        flags = x.u32(2);
        return s_ok;
    }
    Va GetFilterGraph(Context& x) {
        if (!x.put(1, graph.get())) return e_pointer;
        if (graph) x.add_ref(graph.get());
        return s_ok;
    }
    Va GetFilter(Context& x) {
        if (!x.put(1, held.front().get())) return e_pointer;
        x.add_ref(held.front().get());
        return s_ok;
    }

    bool has_stream(Context& x, const Guid& purpose) {
        Scratch cells(x, 24);
        x.memory.write(cells, purpose);
        const auto hr = Dword(x.invoke(held.front().get(), 16, cells, cells + 16));
        if (hr == s_ok) x.release(x.memory.read<Va>(cells + 16));
        return hr == s_ok;
    }
    Va AddMediaStream(Context& x) {
        const auto object = x.arg(1), out = x.arg(4);
        const auto keep = shared_from_this();
        const bool renderer = x.u32(3) & add_default_renderer;
        if (renderer && out) return e_invalid_arg;
        if (out) x.memory.write(out, Va{});
        const auto purpose = x.arg(2) ? x.id(2) : null_guid;
        if (renderer) {
            if (purpose != primary_audio) return e_purpose;
            if (const auto hr = need_graph(x); failed(hr)) return hr;
            Ptr sound;
            if (const auto hr = create_object(x, class_dsound, iid_filter, sound); failed(hr)) return hr;
            return Dword(x.invoke(graph.get(), 3, sound.get(), 0));
        }

        Ptr stream;
        if (object) {
            if (auto own = x.query(object, iid_am_stream)) {
                Scratch id(x, 16);
                if (failed(Dword(x.invoke(own.get(), 4, id, 0))) || x.memory.read<Guid>(id) != purpose) return e_purpose;
                stream = std::move(own);
            }
        }
        if ((!stream && purpose != primary_video && purpose != primary_audio) || has_stream(x, purpose)) return e_purpose;
        if (const auto hr = need_graph(x); failed(hr)) return hr;
        if (!stream) {
            const auto made = purpose == primary_video ? make_draw_stream(x) : make_audio_stream(x);
            stream = Ptr::take(made->face());
            Scratch id(x, 16);
            x.memory.write(id, purpose);
            if (const auto hr = Dword(x.invoke(stream.get(), 9, object, x.u32(3), id, type)); failed(hr)) return hr;
        }
        if (const auto hr = Dword(x.invoke(stream.get(), 11, pointer(multimedia_type))); failed(hr)) return hr;
        if (const auto hr = Dword(x.invoke(held.front().get(), 15, stream.get())); failed(hr)) return hr;
        if (out) x.memory.write(out, stream.detach());
        return s_ok;
    }

    // Connects the free outputs of a filter. That some of them lead nowhere is fine, as a
    // program need not want both the sound and the pictures of a file.
    Dword render(Context& x, Va source, Dword kind) {
        const auto graph2 = x.query(graph.get(), iid_graph2);
        if (!graph2) return e_no_interface;
        Dword error = e_cannot_connect;
        bool any = false;
        for (const auto& pin : enumerate_pins(x, source)) {
            if (!is_output(x, pin.get()) || connected_to(x, pin.get())) continue;
            const auto hr = Dword(x.invoke(graph2.get(), 20, pin.get(), kind == render_existing, 0));
            if (failed(hr)) error = hr;
            else any = true;
        }
        if (kind == render_existing) x.invoke(held.front().get(), 18, 1);
        return any ? s_ok : error == e_cannot_render ? e_cannot_connect : error;
    }
    Dword opened(Context& x, Va source, Dword how) {
        if ((how & render_kind) != render_none)
            if (const auto hr = render(x, source, how & render_kind); failed(hr)) return hr;
        if (how & open_no_clock) x.invoke(settings.get(), 8, 0);
        return how & open_run ? set_state(x, 1) : s_ok;
    }
    Va OpenFile(Context& x) {
        if (!x.arg(1)) return e_pointer;
        const auto keep = shared_from_this();
        if (const auto hr = need_graph(x); failed(hr)) return hr;
        Scratch cells(x, 32);
        put_text(x.memory, cells + 8, 8, u"Source", true);
        x.memory.write(cells, Va{});
        if (const auto hr = Dword(x.invoke(graph.get(), 14, x.arg(1), cells + 8, cells)); failed(hr)) return hr;
        const auto source = Ptr::take(x.memory.read<Va>(cells));
        return opened(x, source.get(), x.u32(2));
    }
    Va OpenMoniker(Context& x) {
        if (!x.arg(2)) return e_pointer;
        const auto keep = shared_from_this();
        if (const auto hr = need_graph(x); failed(hr)) return hr;
        const auto graph2 = x.query(graph.get(), iid_graph2);
        if (!graph2) return e_no_interface;
        Scratch cells(x, 32);
        put_text(x.memory, cells + 8, 8, u"Source", true);
        x.memory.write(cells, Va{});
        if (const auto hr = Dword(x.invoke(graph2.get(), 18, x.arg(2), x.arg(1), cells + 8, cells)); failed(hr)) return hr;
        const auto source = Ptr::take(x.memory.read<Va>(cells));
        return opened(x, source.get(), x.u32(3));
    }
    // What was opened without rendering it.
    Va Render(Context& x) {
        if ((x.u32(1) & render_kind) == render_none) return e_invalid_arg;
        if (!graph) return e_unexpected;
        const auto keep = shared_from_this();
        Scratch cell(x, 16);
        if (const auto hr = Dword(x.invoke(graph.get(), 5, cell)); failed(hr)) return hr;
        const auto list = Ptr::take(x.memory.read<Va>(cell));
        std::vector<Ptr> all;
        while (Dword(x.invoke(list.get(), 3, 1, cell, cell + 8)) == s_ok) all.push_back(Ptr::take(x.memory.read<Va>(cell)));
        Dword error = e_unexpected;
        bool any = false;
        for (const auto& f : all) {
            const auto pins = enumerate_pins(x, f.get());
            if (std::ranges::any_of(pins, [&](const Ptr& p) { return !is_output(x, p.get()); })) continue;
            const auto hr = render(x, f.get(), x.u32(1) & render_kind);
            if (failed(hr)) error = hr;
            else any = true;
        }
        if (!any) return error;
        return opened(x, 0, (x.u32(1) & ~render_kind) | render_none);
    }
};
constexpr Method base_methods[] = {
    MEDIA_METHOD(MultiMedia, GetInformation), MEDIA_METHOD(MultiMedia, GetMediaStream), MEDIA_METHOD(MultiMedia, EnumMediaStreams), MEDIA_METHOD(MultiMedia, GetState),
    MEDIA_METHOD(MultiMedia, SetState), MEDIA_METHOD(MultiMedia, GetTime), MEDIA_METHOD(MultiMedia, GetDuration), MEDIA_METHOD(MultiMedia, Seek),
    MEDIA_METHOD(MultiMedia, GetEndOfStreamEventHandle)};
constexpr Interface base_type{"IMultiMediaStream", iid_multimedia, nullptr, base_methods};
constexpr Method multimedia_methods[] = {
    MEDIA_METHOD(MultiMedia, Initialize), MEDIA_METHOD(MultiMedia, GetFilterGraph), MEDIA_METHOD(MultiMedia, GetFilter), MEDIA_METHOD(MultiMedia, AddMediaStream),
    MEDIA_METHOD(MultiMedia, OpenFile), MEDIA_METHOD(MultiMedia, OpenMoniker), MEDIA_METHOD(MultiMedia, Render)};
constexpr Interface multimedia_type{"IAMMultiMediaStream", iid_am_multimedia, &base_type, multimedia_methods};

Va DllGetClassObject(Context& x) { return class_object(x, am_classes()); }
Va DllCanUnloadNow(Context&) { return s_false; }

constexpr Export exports[] = {{"amstream.dll", "DllCanUnloadNow", DllCanUnloadNow}, {"amstream.dll", "DllGetClassObject", DllGetClassObject}};

} // namespace

std::span<const Export> am_exports() { return exports; }

std::span<const Class> am_classes() {
    static constexpr Class classes[] = {
        {class_multimedia, MultiMedia::create},
        {class_stream_filter, [](Context& x) -> std::shared_ptr<Object> { return x.core.make<StreamFilter>(); }},
        {class_audio_stream, [](Context& x) -> std::shared_ptr<Object> { return make_audio_stream(x); }},
        {class_draw_stream, [](Context& x) -> std::shared_ptr<Object> { return make_draw_stream(x); }},
        {class_audio_data, make_audio_data}};
    return classes;
}

} // namespace transmute::win64::media::am
