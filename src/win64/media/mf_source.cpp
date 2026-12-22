#include "win64/media/container.hpp"
#include "win64/media/mf_stream.hpp"
#include "win64/media/registry.hpp"

#include <algorithm>

// The media source for files, and the resolver that finds a source for a URL.
namespace transmute::win64::media::mf {

// ---- Callbacks ---------------------------------------------------------

Va Callback::GetParameters(Context& x) {
    x.put(1, Dword(0));
    x.put(2, queue);
    return s_ok;
}
Va Callback::Invoke(Context& x) {
    if (const auto run = invoked) run(x, x.arg(1));
    return s_ok;
}
namespace {
constexpr Method callback_methods[] = {MEDIA_METHOD(Callback, GetParameters), MEDIA_METHOD(Callback, Invoke)};
constexpr Interface callback_type{"IMFAsyncCallback", iid_async_callback, nullptr, callback_methods};
} // namespace
std::vector<const Interface*> Callback::interfaces() const { return {&callback_type}; }
Ptr make_callback(Context& x, std::function<void(Context&, Va)> invoked, Dword queue) {
    const auto c = x.core.make<Callback>();
    c->invoked = std::move(invoked);
    c->queue = queue;
    return Ptr::take(c->pointer(callback_type));
}

namespace {

constexpr Dword io_queue = multithreaded_queue;

// ---- Media source ------------------------------------------------------

struct MediaSource;

struct MediaStream : Object, Events {
    std::weak_ptr<MediaSource> source;
    Ptr descriptor;
    std::size_t track{};
    bool selected{}, known{};     // known: the program has heard of it
    bool ended{}, told{};         // told: that it has ended
    bool jumped{true};            // the next sample does not follow the last
    struct Request { Ptr token; bool thin; };
    std::deque<Request> requests; // samples to deliver, some with a token
    bool thin{};                  // the program knows that only key frames come
    std::vector<const Interface*> interfaces() const override;
    void closing(Context& x) override { dispose(x); }

    Va GetMediaSource(Context& x);
    Va GetStreamDescriptor(Context& x) {
        if (down()) return e_shutdown;
        if (!x.arg(1)) return e_pointer;
        x.add_ref(descriptor.get());
        x.put(1, descriptor.get());
        return s_ok;
    }
    Va RequestSample(Context& x);
};
constexpr Method stream_methods[] = {
    MEDIA_METHOD(MediaStream, GetMediaSource), MEDIA_METHOD(MediaStream, GetStreamDescriptor), MEDIA_METHOD(MediaStream, RequestSample),
};
constexpr Interface stream_type{"IMFMediaStream", iid_media_stream, &event_generator_type, stream_methods};
std::vector<const Interface*> MediaStream::interfaces() const { return {&stream_type}; }

struct MediaSource : Object, Events {
    enum class State { stopped, started, paused } state{};
    Ptr bytes, presentation;
    std::unique_ptr<Container> container;
    std::vector<std::shared_ptr<MediaStream>> streams; // each with a reference
    float rate{1};
    bool thin{};
    bool ended{};
    bool seekable{true};
    Dword work{}; // the queue that reads the file, in order
    std::vector<const Interface*> interfaces() const override;

    void drop(Context& x) {
        for (const auto& s : std::exchange(streams, {})) x.core.release(x, *s);
        presentation.reset();
        if (work) free_queue(x, std::exchange(work, 0));
    }
    void closing(Context& x) override {
        for (const auto& s : streams) s->shut_down(x);
        drop(x);
        dispose(x);
    }

    Va GetCharacteristics(Context& x) {
        if (down()) return e_shutdown;
        return x.put(1, Dword(seekable ? 2 | 4 : 4)) ? s_ok : e_pointer; // it can seek and pause
    }
    Va CreatePresentationDescriptor(Context& x) {
        if (down()) return e_shutdown;
        if (!x.arg(1)) return e_pointer;
        return Dword(x.invoke(presentation.get(), 37, x.arg(1)));
    }

    // Which of the streams a descriptor selects.
    Dword selection(Context& x, Va descriptor, std::vector<bool>& out) {
        const Scratch s(x, 24);
        if (const auto hr = Dword(x.invoke(descriptor, 33, s)); failed(hr)) return hr;
        out.assign(streams.size(), false);
        const auto count = x.memory.read<Dword>(s);
        for (Dword i = 0; i < count; ++i) {
            if (const auto hr = Dword(x.invoke(descriptor, 34, i, s, s + 8)); failed(hr)) return hr;
            const auto stream = Ptr::take(x.memory.read<Va>(s + 8));
            const bool on = x.memory.read<Dword>(s);
            x.invoke(stream.get(), 33, s + 16);
            const auto id = x.memory.read<Dword>(s + 16);
            for (std::size_t t = 0; t < container->tracks.size() && t < out.size(); ++t)
                if (container->tracks[t].id == id && on) out[t] = true;
        }
        return s_ok;
    }

    Va Start(Context& x) {
        if (down()) return e_shutdown;
        if (!x.arg(1) || !x.arg(3)) return e_invalid_arg;
        if (x.arg(2) && x.id(2) != null_guid) return e_time_format;
        auto from = read_variant(x, x.arg(3));
        if (from.type != vt_empty && from.type != vt_i8) return e_time_format;
        std::vector<bool> wanted;
        if (const auto hr = selection(x, x.arg(1), wanted); failed(hr)) return hr;
        const auto before = state;
        const bool seeked = from.type == vt_i8 && before != State::stopped;
        const auto position = from.type == vt_i8 ? std::max<Time>(0, Time(from.raw[0])) : 0;
        const bool moves = from.type == vt_i8 || before == State::stopped;
        state = State::started;
        if (moves) {
            container->seek(x, position);
            ended = false;
        }
        for (const auto list = streams; const auto& s : list) {
            const bool was = std::exchange(s->selected, wanted[s->track]);
            if (!s->selected) { s->requests.clear(); continue; }
            if (moves || !was) {
                s->ended = s->told = false;
                s->jumped = true;
                s->requests.clear();
            }
            x.add_ref(s->pointer(stream_type));
            queue(x, std::exchange(s->known, true) ? me_updated_stream : me_new_stream, s_ok, Value::object(Ptr::take(s->pointer(stream_type))));
        }
        Items about;
        if (from.type == vt_empty && before == State::stopped) about.set(event_actual_start, Value::i64(0));
        // The source for AVI files says where it starts when that was left open.
        if (from.type == vt_empty && before == State::stopped && container->mime == u"video/avi") from = Value::i64(0);
        queue(x, seeked ? me_source_seeked : me_source_started, s_ok, from.copy(x), std::move(about));
        for (const auto list = streams; const auto& s : list) {
            if (!s->selected) continue;
            s->queue(x, seeked ? me_stream_seeked : me_stream_started, s_ok, from.copy(x));
            for (std::size_t n = s->requests.size(); n--;) later(x, s);
        }
        return s_ok;
    }
    Va Stop(Context& x) {
        if (down()) return e_shutdown;
        state = State::stopped;
        return halt(x, me_source_stopped, me_stream_stopped);
    }
    Va Pause(Context& x) {
        if (down()) return e_shutdown;
        if (state != State::started) return e_state_transition;
        state = State::paused;
        return halt(x, me_source_paused, me_stream_paused);
    }
    Dword halt(Context& x, Dword own, Dword of_stream) {
        for (const auto list = streams; const auto& s : list) {
            if (!s->selected) continue;
            if (state == State::stopped) s->requests.clear();
            s->queue(x, of_stream);
        }
        return queue(x, own);
    }
    Va Shutdown(Context& x) {
        if (down()) return e_shutdown;
        for (const auto list = streams; const auto& s : list) {
            s->requests.clear();
            s->shut_down(x);
        }
        shut_down(x);
        x.invoke(bytes.get(), 17); // Close
        drop(x);
        return s_ok;
    }

    // Reads the next sample of a stream on the queue of the source.
    void later(Context& x, const std::shared_ptr<MediaStream>& stream) {
        run_later(x, work, [self = std::static_pointer_cast<MediaSource>(shared_from_this()), stream](Context& x) { self->deliver(x, *stream); });
    }
    void deliver(Context& x, MediaStream& s) {
        if (down() || state != State::started || !s.selected || s.requests.empty()) return;
        const auto [token, thinned] = std::move(s.requests.front());
        s.requests.pop_front();
        const auto tell_mode = [&](bool on) {
            Value v;
            v.type = 22; // VT_INT
            v.raw[0] = on;
            if (std::exchange(s.thin, on) != on) s.queue(x, me_stream_thin_mode, s_ok, std::move(v));
        };
        // Even the first one after that mode begins with a key frame.
        const bool keys = thinned || s.thin;
        if (!thinned) tell_mode(false);
        Packet packet;
        bool any = !s.ended && container->read(x, s.track, packet);
        while (any && keys && !packet.key) {
            if (thinned) tell_mode(true); // now that something is left out
            any = container->read(x, s.track, packet);
        }
        if (!any) {
            if (down()) return;
            s.ended = true;
            if (std::exchange(s.told, true)) return;
            s.queue(x, me_end_of_stream);
            if (std::ranges::all_of(streams, [](const auto& o) { return !o->selected || o->ended; }) && !std::exchange(ended, true)) queue(x, me_end_of_presentation);
            return;
        }
        if (down()) return;
        const auto sample = make_sample(x, packet.data, packet.time, packet.duration);
        if (packet.key) sample->items.set(sample_clean_point, 1);
        if (std::exchange(s.jumped, false)) sample->items.set(sample_discontinuity, 1);
        if (packet.decode_time && *packet.decode_time != packet.time) sample->items.set(sample_decode_time, Value::u64(Va(*packet.decode_time)));
        if (token) sample->items.set(sample_token, Value::object(Ptr::add(x, token.get())));
        s.queue(x, me_media_sample, s_ok, Value::object(Ptr::take(sample->pointer(sample_type))));
    }

    Va GetService(Context& x) {
        if (down()) return e_shutdown;
        if (!x.arg(3)) return e_pointer;
        x.put(3, Va{});
        if (x.id(1) != service_rate_control) return e_service;
        return query(x, x.id(2), x.arg(3));
    }

    static constexpr float fastest = 1e6f;
    Va GetSlowestRate(Context& x) { return limit(x, 0); }
    Va GetFastestRate(Context& x) { return limit(x, x.u32(1) ? -fastest : fastest); } // MFRATE_REVERSE is 1
    Va limit(Context& x, float value) {
        if (down()) return e_shutdown;
        return x.put(3, value) ? s_ok : e_pointer;
    }
    Va IsRateSupported(Context& x) {
        if (down()) return e_shutdown;
        const auto wanted = x.call.fp<float>(2);
        x.put(3, wanted);
        return wanted >= -fastest && wanted <= fastest ? s_ok : e_rate;
    }
    Va SetRate(Context& x) {
        if (down()) return e_shutdown;
        const auto wanted = x.call.fp<float>(2);
        if (!(wanted >= -fastest && wanted <= fastest)) return e_rate;
        rate = wanted;
        thin = x.u32(1);
        Value v;
        v.type = 4; // VT_R4
        v.raw[0] = std::bit_cast<Dword>(rate);
        return queue(x, me_source_rate_changed, s_ok, std::move(v));
    }
    Va GetRate(Context& x) {
        if (down()) return e_shutdown;
        x.put(1, Dword(0));
        return x.put(2, rate) ? s_ok : e_pointer;
    }
};
constexpr Method source_methods[] = {
    MEDIA_METHOD(MediaSource, GetCharacteristics), MEDIA_METHOD(MediaSource, CreatePresentationDescriptor), MEDIA_METHOD(MediaSource, Start),
    MEDIA_METHOD(MediaSource, Stop), MEDIA_METHOD(MediaSource, Pause), MEDIA_METHOD(MediaSource, Shutdown),
};
constexpr Method service_methods[] = {MEDIA_METHOD(MediaSource, GetService)};
constexpr Method rate_support_methods[] = {
    MEDIA_METHOD(MediaSource, GetSlowestRate), MEDIA_METHOD(MediaSource, GetFastestRate), MEDIA_METHOD(MediaSource, IsRateSupported),
};
constexpr Method rate_methods[] = {MEDIA_METHOD(MediaSource, SetRate), MEDIA_METHOD(MediaSource, GetRate)};
constexpr Interface source_type{"IMFMediaSource", iid_media_source, &event_generator_type, source_methods};
constexpr Interface service_type{"IMFGetService.Source", iid_get_service, nullptr, service_methods};
constexpr Interface rate_support_type{"IMFRateSupport.Source", iid_rate_support, nullptr, rate_support_methods};
constexpr Interface rate_type{"IMFRateControl.Source", iid_rate_control, nullptr, rate_methods};
std::vector<const Interface*> MediaSource::interfaces() const { return {&source_type, &service_type, &rate_support_type, &rate_type}; }

Va MediaStream::GetMediaSource(Context& x) {
    const auto s = source.lock();
    if (down() || !s) return e_shutdown;
    if (!x.arg(1)) return e_pointer;
    s->add_ref();
    x.put(1, s->pointer(source_type));
    return s_ok;
}
Va MediaStream::RequestSample(Context& x) {
    const auto s = source.lock();
    if (down() || !s) return e_shutdown;
    if (s->state == MediaSource::State::stopped || !selected) return e_invalid_request;
    if (ended) return e_end_of_stream;
    requests.push_back({Ptr::add(x, x.arg(1)), s->thin});
    // A paused source answers when it runs again.
    if (s->state == MediaSource::State::started) s->later(x, std::static_pointer_cast<MediaStream>(shared_from_this()));
    return s_ok;
}

// ---- Resolver ----------------------------------------------------------

enum : Dword { object_source = 0, object_bytes = 1, object_none = 2 };
constexpr Dword e_exclusive_flags = mf_error(0x36f1);

struct Handlers : State {
    struct Local { std::u16string key, mime; std::shared_ptr<Ptr> activate; };
    std::vector<Local> schemes, streams;
};
std::u16string lower(std::u16string s) {
    for (auto& c : s) if (c >= u'A' && c <= u'Z') c += 32;
    return s;
}
std::u16string scheme_of(const std::u16string& url) {
    const auto colon = url.find(u':');
    return colon == std::u16string::npos || colon < 2 ? std::u16string{} : lower(url.substr(0, colon));
}
std::u16string extension_of(const std::u16string& url) {
    const auto dot = url.find_last_of(u"./\\");
    return dot == std::u16string::npos || url[dot] != u'.' ? std::u16string{} : lower(url.substr(dot));
}

// Runs an asynchronous creation of a handler and waits for its end.
Dword ask_handler(Context& x, Va handler, std::initializer_list<Va> first, Dword& type, Ptr& out) {
    const auto done = x.make_event(true);
    struct Answer { Dword hr{e_fail}, type{}; Ptr object; };
    const auto answer = std::make_shared<Answer>();
    const auto held = std::make_shared<Ptr>(Ptr::add(x, handler));
    auto callback = make_callback(x, [=](Context& x, Va result) {
        const Scratch s(x, 16);
        x.memory.write<Dword>(s, object_none);
        answer->hr = Dword(x.invoke(held->get(), 4, result, s, s + 8));
        answer->type = x.memory.read<Dword>(s);
        if (!failed(answer->hr)) answer->object = Ptr::take(x.memory.read<Va>(s + 8));
        x.set_event(done);
    });
    std::vector<Va> args(first);
    args.insert(args.begin(), handler);
    args.insert(args.end(), {0, callback.get(), 0});
    auto hr = Dword(x.guest(x.memory.read<Va>(x.memory.read<Va>(handler) + 24), args));
    if (!failed(hr)) {
        x.wait(done, infinite);
        hr = answer->hr;
        type = answer->type;
        out = std::move(answer->object);
    }
    x.close(done);
    return hr;
}

template<class F> Dword try_locals(Context& x, const std::vector<Handlers::Local>& list, const Guid& id, F&& matches, std::initializer_list<Va> args, Dword& type, Ptr& out) {
    for (const auto copy = list; const auto& l : copy) {
        if (!matches(l)) continue;
        const Scratch s(x, 24);
        x.memory.write(s, id);
        if (failed(Dword(x.invoke(l.activate->get(), 33, s, s + 16)))) continue;
        const auto handler = Ptr::take(x.memory.read<Va>(s + 16));
        if (!failed(ask_handler(x, handler.get(), args, type, out))) return s_ok;
    }
    return e_byte_stream_type;
}

Scratch guest_text(Context& x, const std::u16string& text) {
    Scratch s(x, 2 * text.size() + 2);
    x.memory.write(s, text.c_str(), 2 * text.size() + 2);
    return s;
}

// The byte stream for a URL or a path.
Dword open_url(Context& x, const std::u16string& url, Dword flags, Ptr& out) {
    const auto scheme = scheme_of(url);
    if (is_web_scheme(scheme)) return flags & 0x20000 ? e_not_impl : open_web_stream(x, url, out);
    if (scheme == u"httpt" || scheme == u"httpu") return e_byte_stream_type; // tunnels for streaming, long gone
    const auto path = scheme.empty() ? std::optional(url) : url_path(x, url);
    if (!path) return e_scheme;
    return open_file_stream(x, flags & 0x20000 ? flags & 0x10000 ? 3 : 2 : 1, 0, 0, *path, out);
}

} // namespace

Dword create_source(Context& x, Va byte_stream, Ptr& out) {
    auto container = open_container(x, byte_stream);
    if (!container) return e_byte_stream_type;
    const auto source = x.core.make<MediaSource>();
    out = Ptr::take(source->pointer(source_type));
    source->bytes = Ptr::add(x, byte_stream);
    {
        const Scratch s(x, 4);
        if (!failed(Dword(x.invoke(byte_stream, 3, s)))) source->seekable = x.memory.read<Dword>(s) & can_seek;
    }
    std::vector<Ptr> descriptors;
    std::array<bool, 2> chosen{};
    std::vector<bool> select;
    for (std::size_t i = 0; i < container->tracks.size(); ++i) {
        auto& t = container->tracks[i];
        const bool video = t.type.id(mt_major_type) == major_video;
        select.push_back(!std::exchange(chosen[video], true)); // the first of each kind
        auto type = Ptr::take(make_media_type(x, t.type.copy(x))->pointer(media_type_type));
        std::vector<Ptr> types;
        types.push_back(Ptr::add(x, type.get()));
        auto descriptor = make_stream_descriptor(x, t.id, std::move(types), t.about.copy(x));
        const Scratch s(x, 8);
        if (!failed(Dword(x.invoke(descriptor.get(), 34, s)))) {
            const auto handler = Ptr::take(x.memory.read<Va>(s));
            x.invoke(handler.get(), 6, type.get()); // SetCurrentMediaType
        }
        const auto stream = x.core.make<MediaStream>();
        stream->source = source;
        stream->track = i;
        stream->descriptor = Ptr::add(x, descriptor.get());
        source->streams.push_back(stream);
        descriptors.push_back(std::move(descriptor));
    }
    Items about;
    const Scratch s(x, 8);
    if (!failed(Dword(x.invoke(byte_stream, 4, s)))) about.set(pd_file_size, Value::u64(x.memory.read<Va>(s)));
    if (container->duration || source->seekable) about.set(pd_duration, Value::u64(Va(container->duration)));
    about.set(pd_mime_type, Value::string(std::u16string(container->mime)));
    source->presentation = make_presentation(x, std::move(descriptors), std::move(about));
    for (std::size_t i = 0; i < select.size(); ++i)
        if (select[i]) x.invoke(source->presentation.get(), 35, i);
    source->container = std::move(container);
    return allocate_queue(x, source->work);
}

Dword resolve_stream(Context& x, Va byte_stream, const std::u16string& url, Dword flags, Va properties, Dword& type, Ptr& out) {
    if ((flags & resolve_any_content) && (flags & resolve_keep_stream)) return e_exclusive_flags;
    if (!(flags & resolve_source)) return e_invalid_arg;
    std::u16string mime;
    if (const auto attributes = x.query(byte_stream, iid_attributes)) {
        const auto items = read_items(x, attributes.get());
        if (const auto* v = items.find(stream_content_type)) mime = lower(v->text);
    }
    const auto extension = extension_of(url);
    if (!(flags & resolve_no_local)) {
        const auto name = guest_text(x, url);
        const auto hr = try_locals(x, x.core.state<Handlers>().streams, iid_byte_stream_handler,
            [&](const auto& l) { return (!l.key.empty() && l.key == extension) || (!l.mime.empty() && l.mime == mime); },
            {byte_stream, url.empty() ? Va{} : Va(name), flags, properties}, type, out);
        if (!failed(hr)) return hr;
    }
    type = object_source;
    const auto hr = create_source(x, byte_stream, out);
    if (failed(hr)) {
        type = object_none;
        out.reset();
        if (!(flags & resolve_keep_stream)) x.invoke(byte_stream, 17);
    }
    return hr;
}

Dword resolve_url(Context& x, const std::u16string& url, Dword flags, Va properties, Dword& type, Ptr& out) {
    if (!(flags & (resolve_source | resolve_bytes))) return e_invalid_arg;
    const auto scheme = scheme_of(url);
    Ptr made;
    Dword kind = object_none;
    const auto name = guest_text(x, url);
    if ((flags & resolve_no_local) || scheme.empty() ||
        failed(try_locals(x, x.core.state<Handlers>().schemes, iid_scheme_handler, [&](const auto& l) { return l.key == scheme || l.key == scheme + u":"; },
                          {Va(name), flags, properties}, kind, made))) {
        if (const auto hr = open_url(x, url, flags, made); failed(hr)) return hr;
        kind = object_bytes;
    }
    if (kind == object_bytes && !(flags & resolve_bytes)) return resolve_stream(x, made.get(), url, flags & ~Dword(resolve_keep_stream), properties, type, out);
    type = kind;
    out = std::move(made);
    return s_ok;
}

namespace {

// What an asynchronous creation leaves for its End method.
struct Made { Dword type{object_none}; Ptr object; bool canceled{}; };
using Create = std::function<Dword(Context&, Made&)>;

Dword begin(Context& x, Va cancel, Va callback, Va state, Create create) {
    if (!callback) return e_pointer;
    const auto result = make_result(x, 0, callback, state);
    const auto made = std::make_shared<Made>();
    result->payload = made;
    if (cancel) {
        result->add_ref();
        x.memory.write(cancel, pointer(*result));
    }
    run_later(x, io_queue, [result, made, create = std::move(create)](Context& x) {
        const auto hr = made->canceled ? e_abort : create(x, *made);
        complete(x, result, hr);
        x.core.release(x, *result);
    });
    return s_ok;
}
Dword end(Context& x, unsigned first) {
    const auto result = x.core.as<AsyncResult>(x.arg(first));
    if (!result || !x.arg(first + 1) || !x.arg(first + 2)) return e_invalid_arg;
    const auto made = std::static_pointer_cast<Made>(result->payload);
    if (!made) return e_invalid_arg;
    x.put(first + 1, made->type);
    x.put(first + 2, made->object.detach());
    return result->status(x);
}
Dword cancel(Context& x) {
    const auto result = x.core.as<AsyncResult>(x.arg(1));
    if (!result) return e_invalid_arg;
    if (const auto made = std::static_pointer_cast<Made>(result->payload)) made->canceled = true;
    return s_ok;
}
std::shared_ptr<Ptr> keep(Context& x, Va object) { return std::make_shared<Ptr>(Ptr::add(x, object)); }
std::u16string optional_text(Context& x, Va at) { return at ? x.text(at, true) : std::u16string{}; }

struct Resolver : Object {
    std::vector<const Interface*> interfaces() const override;

    static Va finish(Context& x, unsigned out, Dword hr, Dword type, Ptr made) {
        x.put(out, type);
        x.put(out + 1, made.detach());
        return hr;
    }
    Va CreateObjectFromURL(Context& x) {
        if (!x.arg(1) || !x.arg(4) || !x.arg(5)) return e_pointer;
        Dword type = object_none;
        Ptr made;
        const auto hr = resolve_url(x, x.text(x.arg(1), true), x.u32(2), x.arg(3), type, made);
        return finish(x, 4, hr, type, std::move(made));
    }
    Va CreateObjectFromByteStream(Context& x) {
        if (!x.arg(1) || !x.arg(5) || !x.arg(6)) return e_pointer;
        Dword type = object_none;
        Ptr made;
        const auto hr = resolve_stream(x, x.arg(1), optional_text(x, x.arg(2)), x.u32(3), x.arg(4), type, made);
        return finish(x, 5, hr, type, std::move(made));
    }
    Va BeginCreateObjectFromURL(Context& x) {
        if (!x.arg(1)) return e_pointer;
        return begin(x, x.arg(4), x.arg(5), x.arg(6), [url = x.text(x.arg(1), true), flags = x.u32(2), properties = keep(x, x.arg(3))](Context& x, Made& m) {
            return resolve_url(x, url, flags, properties->get(), m.type, m.object);
        });
    }
    Va EndCreateObjectFromURL(Context& x) { return end(x, 1); }
    Va BeginCreateObjectFromByteStream(Context& x) {
        if (!x.arg(1)) return e_pointer;
        return begin(x, x.arg(5), x.arg(6), x.arg(7),
                     [stream = keep(x, x.arg(1)), url = optional_text(x, x.arg(2)), flags = x.u32(3), properties = keep(x, x.arg(4))](Context& x, Made& m) {
                         return resolve_stream(x, stream->get(), url, flags, properties->get(), m.type, m.object);
                     });
    }
    Va EndCreateObjectFromByteStream(Context& x) { return end(x, 1); }
    Va CancelObjectCreation(Context& x) { return cancel(x); }
};
constexpr Method resolver_methods[] = {
    MEDIA_METHOD(Resolver, CreateObjectFromURL), MEDIA_METHOD(Resolver, CreateObjectFromByteStream), MEDIA_METHOD(Resolver, BeginCreateObjectFromURL),
    MEDIA_METHOD(Resolver, EndCreateObjectFromURL), MEDIA_METHOD(Resolver, BeginCreateObjectFromByteStream), MEDIA_METHOD(Resolver, EndCreateObjectFromByteStream),
    MEDIA_METHOD(Resolver, CancelObjectCreation),
};
constexpr Interface resolver_type{"IMFSourceResolver", iid_source_resolver, nullptr, resolver_methods};
std::vector<const Interface*> Resolver::interfaces() const { return {&resolver_type}; }

// ---- Handlers as classes -----------------------------------------------

// For files and for web addresses.
struct UrlScheme : Object {
    std::vector<const Interface*> interfaces() const override;
    Va BeginCreateObject(Context& x) {
        if (!x.arg(1)) return e_pointer;
        return begin(x, x.arg(4), x.arg(5), x.arg(6), [url = x.text(x.arg(1), true), flags = x.u32(2)](Context& x, Made& m) {
            m.type = object_bytes;
            return open_url(x, url, flags, m.object);
        });
    }
    Va EndCreateObject(Context& x) { return end(x, 1); }
    Va CancelObjectCreation(Context& x) { return cancel(x); }
};
constexpr Method scheme_methods[] = {
    MEDIA_METHOD(UrlScheme, BeginCreateObject), MEDIA_METHOD(UrlScheme, EndCreateObject), MEDIA_METHOD(UrlScheme, CancelObjectCreation),
};
constexpr Interface scheme_type{"IMFSchemeHandler", iid_scheme_handler, nullptr, scheme_methods};
std::vector<const Interface*> UrlScheme::interfaces() const { return {&scheme_type}; }

struct StreamHandler : Object {
    std::vector<const Interface*> interfaces() const override;
    Va BeginCreateObject(Context& x) {
        if (!x.arg(1)) return e_pointer;
        return begin(x, x.arg(5), x.arg(6), x.arg(7), [stream = keep(x, x.arg(1))](Context& x, Made& m) {
            m.type = object_source;
            return create_source(x, stream->get(), m.object);
        });
    }
    Va EndCreateObject(Context& x) { return end(x, 1); }
    Va CancelObjectCreation(Context& x) { return cancel(x); }
    Va GetMaxNumberOfBytesRequiredForResolution(Context& x) { return x.put(1, Va{4096}) ? s_ok : e_pointer; }
};
constexpr Method handler_methods[] = {
    MEDIA_METHOD(StreamHandler, BeginCreateObject), MEDIA_METHOD(StreamHandler, EndCreateObject), MEDIA_METHOD(StreamHandler, CancelObjectCreation),
    MEDIA_METHOD(StreamHandler, GetMaxNumberOfBytesRequiredForResolution),
};
constexpr Interface handler_type{"IMFByteStreamHandler", iid_byte_stream_handler, nullptr, handler_methods};
std::vector<const Interface*> StreamHandler::interfaces() const { return {&handler_type}; }

std::shared_ptr<Object> make_scheme(Context& x) { return x.core.make<UrlScheme>(); }
std::shared_ptr<Object> make_stream_handler(Context& x) { return x.core.make<StreamHandler>(); }
constexpr Class classes[] = {
    {class_file_scheme, make_scheme}, {class_http_scheme, make_scheme}, {class_net_scheme, make_scheme},
    {class_mp4_handler, make_stream_handler}, {class_avi_handler, make_stream_handler}, {class_mp3_handler, make_stream_handler},
    {class_wave_handler, make_stream_handler},
};

// ---- Exports -----------------------------------------------------------

Va create_resolver(Context& x) { return x.arg(0) ? x.give(x.arg(0), x.core.make<Resolver>(), resolver_type) : e_pointer; }

Va register_scheme(Context& x) {
    if (!x.arg(0) || !x.arg(1)) return e_invalid_arg;
    x.core.state<Handlers>().schemes.push_back({lower(x.text(x.arg(0), true)), {}, keep(x, x.arg(1))});
    return s_ok;
}
Va register_stream_handler(Context& x) {
    if ((!x.arg(0) && !x.arg(1)) || !x.arg(2)) return e_invalid_arg;
    x.core.state<Handlers>().streams.push_back({lower(optional_text(x, x.arg(0))), lower(optional_text(x, x.arg(1))), keep(x, x.arg(2))});
    return s_ok;
}

Va text_list(Context& x, std::span<const std::u16string_view> texts) {
    if (!x.arg(0)) return e_pointer;
    const auto list = x.task_alloc(8 * texts.size());
    for (std::size_t i = 0; i < texts.size(); ++i) x.memory.write(list + 8 * i, x.task_string(texts[i]));
    x.put(0, std::array<Va, 3>{0x1000 | vt_string, texts.size(), list}); // VT_VECTOR
    return s_ok;
}
Va mime_types(Context& x) {
    constexpr std::u16string_view all[]{u"audio/3gpp", u"audio/aac", u"audio/aacp", u"audio/mp3", u"audio/mp4", u"audio/mpeg", u"audio/wav", u"audio/x-m4a", u"audio/x-mp3",
                                        u"audio/x-mpeg", u"audio/x-wav", u"video/3gpp", u"video/avi", u"video/mp4", u"video/msvideo", u"video/quicktime", u"video/x-m4v", u"video/x-msvideo"};
    return text_list(x, all);
}
Va schemes(Context& x) {
    constexpr std::u16string_view all[]{u"file", u"http", u"httpd", u"https", u"httpsd", u"mms"};
    return text_list(x, all);
}
// There are no cameras or microphones.
Va enum_devices(Context& x) {
    if (!x.arg(0) || !x.arg(1) || !x.arg(2)) return e_invalid_arg;
    const auto type = read_items(x, x.arg(0)).id(device_source_type);
    if (!type) return e_no_attribute;
    if (*type != device_audio_capture && *type != device_video_capture) return e_invalid_arg;
    x.put(1, Va{});
    x.put(2, Dword(0));
    return s_ok;
}

constexpr Export exports[] = {
    {"mfplat.dll", "MFCreateSourceResolver", create_resolver}, {"mf.dll", "MFCreateSourceResolver", create_resolver},
    {"mfplat.dll", "MFRegisterLocalSchemeHandler", register_scheme}, {"mfplat.dll", "MFRegisterLocalByteStreamHandler", register_stream_handler},
    {"mf.dll", "MFRegisterLocalSchemeHandler", register_scheme}, {"mf.dll", "MFRegisterLocalByteStreamHandler", register_stream_handler},
    {"mf.dll", "MFGetSupportedMimeTypes", mime_types}, {"mf.dll", "MFGetSupportedSchemes", schemes}, {"mf.dll", "MFEnumDeviceSources", enum_devices},
};

} // namespace
} // namespace transmute::win64::media::mf

namespace transmute::win64::media {
std::span<const Export> mf_source_exports() { return mf::exports; }
std::span<const Class> mf_source_classes() { return mf::classes; }
} // namespace transmute::win64::media
