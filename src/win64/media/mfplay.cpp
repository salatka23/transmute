#include "win64/media/mf_renderer.hpp"
#include "win64/media/mf_topology.hpp"

#include <algorithm>
#include <cmath>

// MFPlay: a player object on top of the media session. Operations wait in a
// list and are carried out one at a time; each ends with an event of the
// session, which becomes an event for the program.
namespace transmute::win64::media::mf {
namespace {

constexpr Dword e_out_of_range = mf_error(0x3702), e_bad_seek = 0x80070019, e_no_window = 0x80070578;
constexpr Guid service_render = guid(0x1092a86c, 0xab1a, 0x459a, {0xa3, 0x36, 0x83, 0x1f, 0xbc, 0x4d, 0x11, 0xff});
constexpr Guid service_stream_volume = guid(0xf8b5fa2f, 0x32ef, 0x46f5, {0xb1, 0x72, 0x13, 0x21, 0x21, 0x2f, 0xb2, 0xc4});
constexpr Guid service_properties = guid(0xa3face02, 0x32b8, 0x41dd, {0x90, 0xe7, 0x5f, 0xef, 0x7c, 0x89, 0x91, 0xb5});
constexpr Guid iid_display_control = guid(0xa490b1e4, 0xab84, 0x4d31, {0xa1, 0xb2, 0x18, 0x1e, 0x03, 0xb1, 0x07, 0x7a});
constexpr Guid iid_unknown = guid(0, 0, 0, {0xc0, 0, 0, 0, 0, 0, 0, 0x46});
constexpr Guid event_topology_status = guid(0x30c5018d, 0x9a53, 0x454b, {0xad, 0x9e, 0x6d, 0x5f, 0x8f, 0xa7, 0xc4, 0x3b});

enum class State : Dword { empty, stopped, playing, paused, shutdown };      // MFP_MEDIAPLAYER_STATE
enum : Dword {                                                                // MFP_EVENT_TYPE
    ev_play, ev_pause, ev_stop, ev_position_set, ev_rate_set, ev_item_created, ev_item_set, ev_frame_step, ev_item_cleared, ev_mf, ev_error, ev_ended,
};
constexpr Dword option_free_threaded = 1;

extern const Interface player_type, item_type;
struct Player;

// ---- Media items -------------------------------------------------------

struct MediaItem : Object {
    std::weak_ptr<Player> player;
    Ptr source, presentation, object;
    bool owned{}; // the source was made here
    std::optional<std::u16string> url;
    Va user{};
    std::optional<Time> start, stop;
    std::map<Dword, Ptr> sinks; // by stream, in place of the usual ones
    bool closed{};

    std::vector<const Interface*> interfaces() const override { return {&item_type}; }
    void closing(Context& x) override { close(x); }
    void close(Context& x) {
        if (std::exchange(closed, true)) return;
        if (owned && source) x.invoke(source.get(), 12); // Shutdown
        source.reset();
        presentation.reset();
        object.reset();
        sinks.clear();
    }
    struct Stream { Ptr descriptor; bool selected{}; Guid major{}; };
    static Dword stream(Context& x, Va presentation, Dword index, Stream& out) {
        const Scratch s(x, 40);
        x.memory.write(s, std::array<Va, 5>{});
        if (const auto hr = Dword(x.invoke(presentation, 34, index, s, s + 8)); failed(hr)) return hr;
        out.selected = x.memory.read<Dword>(s);
        out.descriptor = Ptr::take(x.memory.read<Va>(s + 8));
        if (const auto handler = type_handler(x, out.descriptor.get()); handler && !failed(Dword(x.invoke(handler.get(), 8, s + 16)))) out.major = x.memory.read<Guid>(s + 16);
        return s_ok;
    }
    static Dword count(Context& x, Va presentation) {
        const Scratch s(x, 8);
        x.memory.write<Va>(s, 0);
        x.invoke(presentation, 33, s);
        return x.memory.read<Dword>(s);
    }
    std::optional<Time> length(Context& x) const {
        const auto v = read_items(x, presentation.get()).u64(pd_duration);
        return v ? std::optional(Time(*v)) : std::nullopt;
    }
    // Of the part to play.
    std::optional<Time> played_length(Context& x) const {
        const auto all = stop ? stop : length(x);
        return all ? std::optional(*all - start.value_or(0)) : std::nullopt;
    }

    Va GetMediaPlayer(Context& x);
    Va GetURL(Context& x) {
        if (!x.arg(1)) return e_pointer;
        if (closed) return e_shutdown;
        if (!url) return e_not_found;
        x.put(1, x.task_string(*url));
        return s_ok;
    }
    Va GetObject(Context& x) {
        if (!x.arg(1)) return e_pointer;
        x.put(1, Va{});
        if (closed) return e_shutdown;
        if (!object) return e_not_found;
        x.add_ref(object.get());
        x.put(1, object.get());
        return s_ok;
    }
    Va GetUserData(Context& x) { return x.put(1, user) ? s_ok : e_pointer; }
    Va SetUserData(Context& x) { return user = x.arg(1), s_ok; }
    Va GetStartStopPosition(Context& x) {
        if (closed) return e_shutdown;
        if (!x.arg(1) != !x.arg(2) || !x.arg(3) != !x.arg(4)) return e_invalid_arg;
        for (const auto& [at, value] : {std::pair{1u, start}, std::pair{3u, stop}}) {
            if (!x.arg(at)) continue;
            x.put(at, null_guid); // MFP_POSITIONTYPE_100NS
            write_variant(x, x.arg(at + 1), value ? Value::i64(*value) : Value{});
        }
        return s_ok;
    }
    Va SetStartStopPosition(Context& x) {
        if (closed) return e_shutdown;
        if (!x.arg(1) != !x.arg(2) || !x.arg(3) != !x.arg(4)) return e_invalid_arg;
        auto from = start, to = stop;
        for (const auto& [at, value] : {std::pair{1u, &from}, std::pair{3u, &to}}) {
            if (!x.arg(at)) continue;
            const auto v = read_variant(x, x.arg(at + 1));
            if (x.id(at) != null_guid || (v.type != vt_empty && v.type != vt_i8)) return e_invalid_arg;
            *value = v.type == vt_i8 ? std::optional(Time(v.raw[0])) : std::nullopt;
        }
        const auto most = length(x).value_or(std::numeric_limits<Time>::max());
        if ((from && (*from < 0 || *from > most)) || (to && (*to < 0 || *to > most || *to < from.value_or(0)))) return e_out_of_range;
        start = from;
        stop = to;
        return s_ok;
    }
    Va has(Context& x, const Guid& major) {
        if (closed) return e_shutdown;
        Dword any{}, selected{};
        for (Dword i = 0, n = count(x, presentation.get()); i < n; ++i) {
            Stream s;
            if (failed(stream(x, presentation.get(), i, s)) || s.major != major) continue;
            any = 1;
            selected |= Dword(s.selected);
        }
        x.put(1, any);
        x.put(2, selected);
        return s_ok;
    }
    Va HasVideo(Context& x) { return has(x, major_video); }
    Va HasAudio(Context& x) { return has(x, major_audio); }
    Va IsProtected(Context& x) {
        if (!x.arg(1)) return e_pointer;
        if (closed) return e_shutdown;
        x.put(1, Dword{});
        return s_false;
    }
    Va GetDuration(Context& x) {
        if (!x.arg(1) || !x.arg(2)) return e_pointer;
        if (x.id(1) != null_guid) return e_invalid_arg;
        if (closed) return e_shutdown;
        const auto all = length(x);
        if (!all) return e_no_attribute;
        write_variant(x, x.arg(2), Value::u64(Va(*all)));
        return s_ok;
    }
    Va GetNumberOfStreams(Context& x) {
        if (!x.arg(1)) return e_pointer;
        if (closed) return e_shutdown;
        x.put(1, count(x, presentation.get()));
        return s_ok;
    }
    Va GetStreamSelection(Context& x) {
        if (!x.arg(2)) return e_pointer;
        if (closed) return e_shutdown;
        Stream s;
        if (const auto hr = stream(x, presentation.get(), x.u32(1), s); failed(hr)) return hr;
        x.put(2, Dword(s.selected));
        return s_ok;
    }
    Va SetStreamSelection(Context& x) {
        if (closed) return e_shutdown;
        return Dword(x.invoke(presentation.get(), x.u32(2) ? 35 : 36, x.u32(1))); // SelectStream, DeselectStream
    }
    static Va give(Context& x, const Value* v, Va out) {
        if (!v) return e_no_attribute;
        write_variant(x, out, *v);
        return s_ok;
    }
    Va GetStreamAttribute(Context& x) {
        if (!x.arg(2) || !x.arg(3)) return e_pointer;
        if (closed) return e_shutdown;
        Stream s;
        if (const auto hr = stream(x, presentation.get(), x.u32(1), s); failed(hr)) return hr;
        const auto items = read_items(x, s.descriptor.get());
        if (const auto* v = items.find(x.id(2))) return give(x, v, x.arg(3));
        const auto handler = type_handler(x, s.descriptor.get());
        const auto type = handler ? out_pointer(x, handler.get(), 7) : Ptr{};
        const auto more = type ? read_items(x, type.get()) : Items{};
        return give(x, more.find(x.id(2)), x.arg(3));
    }
    Va GetPresentationAttribute(Context& x) {
        if (!x.arg(1) || !x.arg(2)) return e_pointer;
        if (closed) return e_shutdown;
        const auto items = read_items(x, presentation.get());
        return give(x, items.find(x.id(1)), x.arg(2));
    }
    Va GetCharacteristics(Context& x) {
        if (!x.arg(1)) return e_pointer;
        if (closed) return e_shutdown;
        const Scratch s(x, 8);
        x.memory.write<Va>(s, 0);
        const auto hr = Dword(x.invoke(source.get(), 7, s));
        x.put(1, x.memory.read<Dword>(s) & 0xf); // the flags of media sources have the same values
        return hr;
    }
    Va SetStreamSink(Context& x) {
        if (closed) return e_shutdown;
        if (x.u32(1) >= count(x, presentation.get())) return e_index;
        if (x.arg(2)) sinks[x.u32(1)] = Ptr::add(x, x.arg(2));
        else sinks.erase(x.u32(1));
        return s_ok;
    }
    Va GetMetadata(Context& x) {
        if (!x.arg(1)) return e_pointer;
        x.put(1, Va{});
        if (closed) return e_shutdown;
        auto store = service_of(x, source.get(), service_properties, iid_property_store);
        if (!store) return e_no_interface;
        x.put(1, store.detach());
        return s_ok;
    }
};

// ---- The player --------------------------------------------------------

struct Operation {
    Dword kind{}; // the event that tells of its end
    Ptr item{};
    Time position{};
    float rate{};
    Dword awaits{}; // an event of the session
    bool pauses{};  // once a picture was shown
};
struct Notice {
    Dword type{}, status{};
    State state{};
    Ptr item;
    Va extra{};
};
struct Effect { Ptr object, identity; bool optional{}; };

struct PlayerWindows : media::State {
    std::map<Va, std::weak_ptr<Player>> players;
    bool registered{};
};
constexpr Dword notice_message = 0x8000; // WM_APP

struct Player : PropertyStore {
    Ptr callback, session, clock;
    Va window{};
    Dword options{};
    State state{};
    Ptr current;
    std::vector<std::weak_ptr<MediaItem>> items;
    std::vector<Effect> effects;

    std::deque<Operation> waiting; // the first one runs while `busy`
    bool busy{};
    std::deque<Notice> notices;
    Dword work{}, home{}; // a work queue, and the thread that made the player
    Va mailbox{};         // the window through which it gets events

    Time resume{};             // where playback starts after a stop
    std::optional<Time> held;  // the exact position after a seek while paused
    float rate{1}, volume{1}, balance{};
    bool mute{}, hushed{};

    std::vector<const Interface*> interfaces() const override { return {&player_type, &plain_store_type}; }
    void closing(Context& x) override { shut(x); }
    std::shared_ptr<Player> self() { return std::static_pointer_cast<Player>(shared_from_this()); }
    bool down() const { return state == State::shutdown; }
    std::shared_ptr<MediaItem> item(Context& x) const { return current ? x.core.as<MediaItem>(current.get()) : nullptr; }
    // Whether there is an item, or will be when the operations are done.
    bool expects_item() const {
        for (auto i = waiting.rbegin(); i != waiting.rend(); ++i)
            if (i->kind == ev_item_set || i->kind == ev_item_cleared) return i->kind == ev_item_set;
        return bool(current);
    }

    void shut(Context& x) {
        if (down()) return;
        state = State::shutdown;
        waiting.clear();
        notices.clear();
        if (session) x.invoke(session.get(), 13); // Shutdown
        clock.reset();
        session.reset();
        current.reset();
        for (const auto& i : std::exchange(items, {}))
            if (const auto item = i.lock()) item->close(x);
        effects.clear();
        values.clear();
        callback.reset();
        if (const auto w = std::exchange(mailbox, 0)) {
            if (Dword(x.kernel("GetCurrentThreadId")) == home) x.user("DestroyWindow", w);
            else x.user("PostMessageW", w, 0x0010, 0, 0); // WM_CLOSE
        }
        if (work) free_queue(x, std::exchange(work, 0));
        x.system("mfplat.dll", "MFShutdown");
    }

    // ---- Events for the program ----------------------------------------

    void notify(Context& x, Notice n) {
        if (!callback) return;
        n.state = state;
        notices.push_back(std::move(n));
        if (mailbox) x.user("PostMessageW", mailbox, notice_message, 0, 0);
        else run_later(x, work, [self = std::weak_ptr(self())](Context& x) {
            if (const auto s = self.lock()) s->deliver(x);
        });
    }
    void deliver(Context& x) {
        if (notices.empty() || !callback) return;
        const auto keep = self();
        const auto n = std::move(notices.front());
        notices.pop_front();
        const auto to = Ptr::add(x, callback.get());
        struct Event { Dword type, status; Va player; Dword state, pad; Va properties, item, extra; }; // MFP_EVENT_HEADER and what follows
        const Scratch s(x, sizeof(Event));
        x.memory.write(s, Event{n.type, n.status, pointer(player_type), Dword(n.state), 0, 0, n.item.get(), n.extra});
        x.invoke(to.get(), 3, s);
    }

    // ---- Operations ----------------------------------------------------

    Va submit(Context& x, Operation o) {
        if (down()) return e_shutdown;
        if (o.kind == ev_position_set && waiting.size() > (busy ? 1u : 0u) && waiting.back().kind == ev_position_set) {
            // The later seek stands for both.
            waiting.back() = std::move(o);
            notify(x, {ev_position_set, s_false, {}, current ? Ptr::add(x, current.get()) : Ptr{}, 0});
            return s_ok;
        }
        waiting.push_back(std::move(o));
        advance(x);
        return s_ok;
    }
    void advance(Context& x) {
        while (!down() && !busy && !waiting.empty()) {
            busy = true;
            const auto hr = begin(x, waiting.front());
            if (down()) return;
            if (hr != s_false) end(x, hr); // s_false: the session will tell
        }
    }
    // Finishes the current operation.
    void end(Context& x, Dword hr) {
        const auto o = std::move(waiting.front());
        waiting.pop_front();
        busy = false;
        hush(x, false);
        auto about = o.item ? Ptr::add(x, o.item.get()) : current ? Ptr::add(x, current.get()) : Ptr{};
        Va extra{};
        if (!failed(hr)) {
            switch (o.kind) {
            case ev_play: state = State::playing; held.reset(); resume = 0; break;
            case ev_pause: state = State::paused; break;
            case ev_stop: state = State::stopped; held.reset(); resume = 0; break;
            case ev_position_set:
                if (state == State::paused) held = o.position;
                break;
            case ev_frame_step: state = State::paused; held = o.position; resume = 0; break;
            case ev_rate_set: rate = o.rate; break;
            case ev_item_set: apply_volume(x); break;
            }
        }
        if (o.kind == ev_rate_set) extra = std::bit_cast<Dword>(rate);
        if (o.kind == ev_item_set) state = failed(hr) ? State::empty : State::stopped;
        if (o.kind == ev_item_set && failed(hr)) current.reset();
        notify(x, {o.kind, hr, {}, std::move(about), extra});
    }

    Dword start_session(Context& x, std::optional<Time> at) {
        const Scratch s(x, 40);
        x.memory.write(s, null_guid);
        write_variant(x, s + 16, at ? Value::i64(*at) : Value{});
        return Dword(x.invoke(session.get(), 9, s, s + 16));
    }
    Dword begin(Context& x, Operation& o) {
        const auto playing = item(x);
        const auto from = playing ? playing->start.value_or(0) : 0;
        const auto run = [&](Dword awaits, Dword hr) {
            o.awaits = awaits;
            return failed(hr) ? hr : Dword(s_false);
        };
        switch (o.kind) {
        case ev_item_set: return set_item(x, o);
        case ev_item_cleared:
            o.item = std::move(current);
            state = State::empty;
            return run(me_session_topology_set, Dword(x.invoke(session.get(), 7, 4, 0))); // SetTopology, CLEAR_CURRENT
        }
        if (!playing) return e_invalid_request;
        switch (o.kind) {
        case ev_play:
            if (state == State::stopped) return run(me_session_started, start_session(x, from + resume));
            return run(me_session_started, start_session(x, held ? std::optional(from + *held) : std::nullopt));
        case ev_pause:
            return run(me_session_paused, Dword(x.invoke(session.get(), 10)));
        case ev_stop:
            return run(me_session_stopped, Dword(x.invoke(session.get(), 11)));
        case ev_frame_step: {
            if (rate < 0) return e_rate;
            o.position = position(x) + frame_length(x);
            const auto end = playing->played_length(x);
            if (end && o.position >= *end) o.position = std::max<Time>(0, *end - 1);
            o.pauses = true;
            break;
        }
        case ev_position_set:
            if (state == State::stopped) return resume = o.position, s_ok;
            o.pauses = state == State::paused;
            break;
        case ev_rate_set: {
            const auto support = x.query(session.get(), iid_rate_support), control = x.query(session.get(), iid_rate_control);
            const Scratch s(x, 8);
            x.memory.write(s, 0.f);
            x.invoke_fp(support.get(), 5, {0, std::bit_cast<Dword>(o.rate), Va(s)}, {{0, 0, 4, 0}, 0});
            const auto nearest = x.memory.read<float>(s);
            o.rate = nearest == 0 || !std::isfinite(nearest) ? 1 : nearest;
            return run(me_session_rate_changed, Dword(x.invoke_fp(control.get(), 3, {0, std::bit_cast<Dword>(o.rate)}, {{0, 0, 4, 0}, 0})));
        }
        }
        if (o.pauses) hush(x, true);
        return run(me_session_started, start_session(x, from + o.position));
    }
    // An event of the session.
    void heard(Context& x, Dword type, Dword status, Va event) {
        if (down()) return;
        if (type == me_error) return notify(x, {ev_error, status, {}, {}, 0});
        if (type == me_session_ended) {
            state = State::stopped;
            held.reset();
            resume = 0;
            return notify(x, {ev_ended, status, {}, current ? Ptr::add(x, current.get()) : Ptr{}, 0});
        }
        if (!busy || waiting.empty()) return;
        auto& o = waiting.front();
        if (o.kind == ev_item_set) {
            // The services are there once the topology is ready.
            const bool ready = type == me_session_topology_status && read_items(x, event).u32(event_topology_status, 0) == 100;
            if (!busy || !(ready || (type == me_session_topology_set && failed(status)))) return;
        } else {
            if (type != o.awaits) return;
            if (o.pauses && type == me_session_started && !failed(status)) {
                o.awaits = me_session_paused;
                const auto control = display(x);
                return pause_when_shown(x, control ? pictures_shown(x, control.get()) : 0, control ? 50 : 0);
            }
        }
        end(x, status);
        advance(x);
    }
    // Pauses as soon as there is another picture, but does not wait for ever.
    void pause_when_shown(Context& x, Dword before, unsigned tries) {
        const auto control = tries ? display(x) : Ptr{};
        if (control && pictures_shown(x, control.get()) == before) {
            run_after(x, 10, [self = std::weak_ptr(self()), before, tries](Context& x) {
                if (const auto s = self.lock(); s && !s->down()) s->pause_when_shown(x, before, tries - 1);
            });
            return;
        }
        if (const auto hr = Dword(x.invoke(session.get(), 10)); failed(hr) && busy) end(x, hr), advance(x);
    }

    void listen(Context& x) {
        const auto generator = Ptr::add(x, session.get());
        const auto next = make_callback(x, [self = std::weak_ptr(self())](Context& x, Va result) {
            const auto s = self.lock();
            if (!s || !s->session) return;
            const auto session = Ptr::add(x, s->session.get());
            const auto event = out_pointer(x, session.get(), 5, {result}); // EndGetEvent
            if (!event) return;
            const Scratch v(x, 8);
            x.invoke(event.get(), 33, v);
            const auto type = x.memory.read<Dword>(v);
            x.invoke(event.get(), 35, v);
            const auto status = x.memory.read<Dword>(v);
            s->heard(x, type, status, event.get());
            if (!s->down()) s->listen(x);
        }, work);
        x.invoke(generator.get(), 4, next.get(), 0); // BeginGetEvent
    }

    // ---- Topologies ----------------------------------------------------

    static std::optional<Guid> effect_type(Context& x, Va object) {
        auto transform = x.query(object, iid_transform);
        if (!transform) {
            const auto activate = x.query(object, iid_activate);
            const Scratch id(x, 16);
            x.memory.write(id, iid_transform);
            if (activate) transform = out_pointer(x, activate.get(), 33, {Va(id)});
        }
        const auto type = transform ? out_pointer(x, transform.get(), 13, {0, 0}) : Ptr{};
        return type ? read_items(x, type.get()).id(mt_major_type) : std::nullopt;
    }
    Dword default_sink(Context& x, const Guid& major, bool first, Ptr& out) {
        const Scratch cell(x, 8);
        x.memory.write<Va>(cell, 0);
        Dword hr{};
        if (major == major_audio) hr = Dword(x.system("mf.dll", "MFCreateAudioRendererActivate", cell));
        else if (major == major_video && first && window) hr = Dword(x.system("mf.dll", "MFCreateVideoRendererActivate", window, cell));
        out = Ptr::take(x.memory.read<Va>(cell));
        return hr;
    }
    Dword build(Context& x, const MediaItem& i, Ptr& out) {
        // A copy, as the program may choose other streams for the next time.
        const auto presentation = out_pointer(x, i.presentation.get(), 37);
        if (!presentation) return e_mf_unexpected;
        const auto topology = make_topology(x);
        out = Ptr::take(topology->pointer(topology_type));
        std::vector<Guid> seen;
        for (Dword n = 0, all = MediaItem::count(x, presentation.get()); n < all; ++n) {
            MediaItem::Stream s;
            if (failed(MediaItem::stream(x, presentation.get(), n, s)) || !s.selected) continue;
            const bool first = std::ranges::find(seen, s.major) == seen.end();
            Ptr sink;
            if (const auto it = i.sinks.find(n); it != i.sinks.end()) sink = Ptr::add(x, it->second.get());
            else if (const auto hr = default_sink(x, s.major, first, sink); failed(hr)) return hr;
            if (!sink) {
                x.invoke(presentation.get(), 36, n); // DeselectStream
                continue;
            }
            const auto add = [&](NodeKind kind) {
                auto node = make_node(x, kind);
                topology->nodes.push_back(node); // with the reference it came with
                return node;
            };
            auto up = add(NodeKind::source);
            up->items.set(node_source, Value::object(Ptr::add(x, i.source.get())));
            up->items.set(node_presentation, Value::object(Ptr::add(x, presentation.get())));
            up->items.set(node_stream, Value::object(std::move(s.descriptor)));
            if (i.stop) up->items.set(node_media_stop, Value::u64(Va(*i.stop)));
            for (const auto& e : effects) {
                if (!first) break;
                const auto type = effect_type(x, e.object.get());
                if (type != s.major) continue;
                const auto node = add(NodeKind::transform);
                node->object = Ptr::add(x, e.object.get());
                if (e.optional) node->items.set(node_connect_method, 2); // MF_CONNECT_AS_OPTIONAL
                up->connect(x, 0, *node, 0);
                up = node;
            }
            const auto down = add(NodeKind::output);
            down->object = std::move(sink);
            up->connect(x, 0, *down, 0);
            seen.push_back(s.major);
        }
        return topology->nodes.empty() ? e_invalid_request : Dword(s_ok);
    }
    Dword set_item(Context& x, Operation& o) {
        const auto next = x.core.as<MediaItem>(o.item.get());
        if (!next || next->closed) return e_invalid_arg;
        if (rate != 1) {
            const auto control = x.query(session.get(), iid_rate_control);
            x.invoke_fp(control.get(), 3, {0, std::bit_cast<Dword>(1.f)}, {{0, 0, 4, 0}, 0});
            rate = 1;
        }
        Ptr topology;
        if (const auto hr = build(x, *next, topology); failed(hr)) return hr;
        if (down()) return e_shutdown;
        current = Ptr::add(x, o.item.get());
        resume = 0;
        held.reset();
        const auto hr = Dword(x.invoke(session.get(), 7, 5, topology.get())); // IMMEDIATE, CLEAR_CURRENT
        return failed(hr) ? hr : Dword(s_false);
    }

    // ---- Items ---------------------------------------------------------

    Dword make_item(Context& x, Ptr source, bool owned, std::optional<std::u16string> url, Ptr object, Va user, Ptr& out) {
        const auto i = x.core.make<MediaItem>();
        i->player = self();
        i->source = std::move(source);
        i->owned = owned;
        i->url = std::move(url);
        i->object = std::move(object);
        i->user = user;
        out = Ptr::take(i->pointer(item_type));
        Dword hr{};
        i->presentation = out_pointer(x, i->source.get(), 8, {}, &hr);
        if (!failed(hr) && down()) hr = e_shutdown;
        if (failed(hr)) return out.reset(), hr;
        std::erase_if(items, [](const auto& w) { return w.expired(); });
        items.push_back(i);
        return s_ok;
    }
    Dword open(Context& x, const std::u16string& url, Va user, Ptr& out) {
        Dword type{};
        Ptr made;
        if (const auto hr = resolve_url(x, url, resolve_source | resolve_any_content, pointer(plain_store_type), type, made); failed(hr)) return hr;
        auto source = x.query(made.get(), iid_media_source);
        return source ? make_item(x, std::move(source), true, url, {}, user, out) : e_byte_stream_type;
    }
    Dword wrap(Context& x, Va object, Va user, Ptr& out) {
        if (auto source = x.query(object, iid_media_source)) return make_item(x, std::move(source), false, {}, Ptr::add(x, object), user, out);
        const auto bytes = x.query(object, iid_byte_stream);
        if (!bytes) return e_invalid_arg;
        Dword type{};
        Ptr made;
        if (const auto hr = resolve_stream(x, bytes.get(), {}, resolve_source | resolve_any_content, pointer(plain_store_type), type, made); failed(hr)) return hr;
        auto source = x.query(made.get(), iid_media_source);
        return source ? make_item(x, std::move(source), true, {}, Ptr::add(x, object), user, out) : e_byte_stream_type;
    }
    template<class F> Va create(Context& x, F make) {
        if (down()) return e_shutdown;
        const auto user = x.arg(3);
        if (!x.u32(2)) {
            if (!callback) return e_invalid_request;
            if (x.arg(4)) return e_invalid_arg;
            run_later(x, multithreaded_queue, [self = std::weak_ptr(self()), make, user](Context& x) {
                const auto s = self.lock();
                if (!s || s->down()) return;
                Ptr item;
                const auto hr = make(x, *s, user, item);
                if (!s->down()) s->notify(x, {ev_item_created, hr, {}, std::move(item), user});
            });
            return s_ok;
        }
        if (!x.arg(4)) return e_pointer;
        x.put(4, Va{});
        Ptr item;
        const auto hr = make(x, *this, user, item);
        if (!failed(hr)) x.put(4, item.detach());
        return hr;
    }

    // ---- Volume --------------------------------------------------------

    void apply_volume(Context& x) {
        if (!session) return;
        const auto streams = service_of(x, session.get(), service_stream_volume, iid_stream_volume);
        if (!streams) return;
        const Scratch s(x, 4 * 32);
        x.invoke(streams.get(), 3, s); // GetChannelCount
        const auto n = std::min(x.memory.read<Dword>(s), 32u);
        std::vector<float> levels(n, mute || hushed ? 0 : volume);
        if (n > 1) {
            levels[0] *= std::min(1.f, 1 - balance);
            levels[1] *= std::min(1.f, 1 + balance);
        }
        x.memory.write(s, levels.data(), 4 * levels.size());
        x.invoke(streams.get(), 6, n, s); // SetAllVolumes
    }
    // Seeking while paused plays for a moment, which is not to be heard.
    void hush(Context& x, bool on) {
        if (hushed == on) return;
        hushed = on;
        apply_volume(x);
    }

    // ---- Positions -----------------------------------------------------

    Time position(Context& x) {
        if (state == State::stopped) return resume;
        if (held) return *held;
        const auto i = item(x);
        const Scratch s(x, 8);
        x.memory.write<Time>(s, 0);
        x.invoke(clock.get(), 10, s); // GetTime
        return std::max<Time>(0, x.memory.read<Time>(s) - (i ? i->start.value_or(0) : 0));
    }
    Time frame_length(Context& x) {
        if (const auto i = item(x))
            for (Dword n = 0, all = MediaItem::count(x, i->presentation.get()); n < all; ++n) {
                MediaItem::Stream s;
                if (failed(MediaItem::stream(x, i->presentation.get(), n, s)) || s.major != major_video || !s.selected) continue;
                const auto handler = type_handler(x, s.descriptor.get());
                const auto type = handler ? out_pointer(x, handler.get(), 7) : Ptr{};
                const auto [top, bottom] = halves(type ? read_items(x, type.get()).u64(mt_frame_rate).value_or(0) : 0);
                if (top && bottom) return frame_time(top, bottom);
            }
        return 333'333;
    }

    // ---- Video ---------------------------------------------------------

    Ptr display(Context& x) const {
        return session && current ? service_of(x, session.get(), service_render, iid_display_control) : Ptr{};
    }
    template<class... A> Va video(Context& x, unsigned slot, const A&... args) {
        if (down()) return e_shutdown;
        const auto control = display(x);
        return control ? Dword(x.invoke(control.get(), slot, args...)) : e_invalid_request;
    }

    // ---- IMFPMediaPlayer -----------------------------------------------

    Va Play(Context& x) { return submit(x, {ev_play}); }
    Va Pause(Context& x) { return submit(x, {ev_pause}); }
    Va Stop(Context& x) { return submit(x, {ev_stop}); }
    Va FrameStep(Context& x) {
        if (down()) return e_shutdown;
        if (rate < 0) return e_rate;
        if (!display(x)) return e_invalid_request;
        return submit(x, {ev_frame_step});
    }
    Va SetPosition(Context& x) {
        if (!x.arg(1) || !x.arg(2)) return e_pointer;
        if (x.id(1) != null_guid) return e_invalid_arg;
        if (down()) return e_shutdown;
        if (!expects_item()) return e_invalid_request;
        const auto v = read_variant(x, x.arg(2));
        if (v.type != vt_i8) return e_invalid_arg;
        const auto to = Time(v.raw[0]);
        const auto i = item(x);
        const auto end = i ? i->played_length(x) : std::nullopt;
        if (to < 0 || (end && to > *end)) return e_bad_seek;
        Operation o{ev_position_set};
        o.position = to;
        return submit(x, std::move(o));
    }
    Va GetPosition(Context& x) {
        if (!x.arg(1) || !x.arg(2)) return e_pointer;
        if (x.id(1) != null_guid) return e_invalid_arg;
        if (down()) return e_shutdown;
        if (!current) return e_invalid_request;
        write_variant(x, x.arg(2), Value::i64(position(x)));
        return s_ok;
    }
    Va GetDuration(Context& x) {
        if (!x.arg(1) || !x.arg(2)) return e_pointer;
        if (x.id(1) != null_guid) return e_invalid_arg;
        if (down()) return e_shutdown;
        const auto i = item(x);
        if (!i) return e_invalid_request;
        const auto all = i->played_length(x);
        if (!all) return e_no_attribute;
        write_variant(x, x.arg(2), Value::u64(Va(*all)));
        return s_ok;
    }
    Va SetRate(Context& x) {
        if (down()) return e_shutdown;
        const auto wanted = x.call.fp<float>(1);
        if (wanted == 0 || std::isnan(wanted)) return e_out_of_range;
        Operation o{ev_rate_set};
        o.rate = wanted;
        return submit(x, std::move(o));
    }
    Va GetRate(Context& x) {
        if (!x.arg(1)) return e_pointer;
        if (down()) return e_shutdown;
        x.put(1, rate);
        return s_ok;
    }
    Va GetSupportedRates(Context& x) {
        if (!x.arg(2) || !x.arg(3)) return e_pointer;
        if (down()) return e_shutdown;
        if (!current) return e_invalid_request;
        const auto support = x.query(session.get(), iid_rate_support);
        const Va direction = x.u32(1) ? 0 : 1; // MFRATE_DIRECTION
        for (const auto& [slot, out] : {std::pair{3u, 2u}, std::pair{4u, 3u}})
            if (const auto hr = Dword(x.invoke(support.get(), slot, direction, 0, x.arg(out))); failed(hr)) return hr == e_reverse ? e_rate : hr;
        return s_ok;
    }
    Va GetState(Context& x) { return x.put(1, state) ? s_ok : e_pointer; }
    Va CreateMediaItemFromURL(Context& x) {
        if (down()) return e_shutdown;
        if (!x.arg(1)) return e_pointer;
        return create(x, [url = x.text(x.arg(1), true)](Context& x, Player& p, Va user, Ptr& item) { return p.open(x, url, user, item); });
    }
    Va CreateMediaItemFromObject(Context& x) {
        if (down()) return e_shutdown;
        if (!x.arg(1)) return e_pointer;
        return create(x, [object = std::make_shared<Ptr>(Ptr::add(x, x.arg(1)))](Context& x, Player& p, Va user, Ptr& item) {
            return p.wrap(x, object->get(), user, item);
        });
    }
    Va SetMediaItem(Context& x) {
        if (down()) return e_shutdown;
        if (!x.arg(1)) return e_pointer;
        const auto i = x.core.as<MediaItem>(x.arg(1));
        if (!i || i->player.lock().get() != this) return e_invalid_arg;
        Operation o{ev_item_set};
        o.item = Ptr::add(x, x.arg(1));
        return submit(x, std::move(o));
    }
    Va ClearMediaItem(Context& x) { return submit(x, {ev_item_cleared}); }
    Va GetMediaItem(Context& x) {
        if (!x.arg(1)) return e_pointer;
        x.put(1, Va{});
        if (down()) return e_shutdown;
        if (!current) return e_not_found;
        x.add_ref(current.get());
        x.put(1, current.get());
        return s_ok;
    }
    Va GetVolume(Context& x) { return x.put(1, volume) ? s_ok : e_pointer; }
    Va SetVolume(Context& x) {
        const auto v = x.call.fp<float>(1);
        if (!(v >= 0 && v <= 1)) return e_out_of_range;
        if (down()) return e_shutdown;
        volume = v;
        apply_volume(x);
        return s_ok;
    }
    Va GetBalance(Context& x) { return x.put(1, balance) ? s_ok : e_pointer; }
    Va SetBalance(Context& x) {
        const auto v = x.call.fp<float>(1);
        if (!(v >= -1 && v <= 1)) return e_out_of_range;
        if (down()) return e_shutdown;
        balance = v;
        apply_volume(x);
        return s_ok;
    }
    Va GetMute(Context& x) { return x.put(1, Dword(mute)) ? s_ok : e_pointer; }
    Va SetMute(Context& x) {
        if (down()) return e_shutdown;
        mute = x.u32(1);
        apply_volume(x);
        return s_ok;
    }
    Va GetNativeVideoSize(Context& x) { return video(x, 3, x.arg(1), x.arg(2)); }
    Va GetIdealVideoSize(Context& x) { return video(x, 4, x.arg(1), x.arg(2)); }
    Va SetVideoSourceRect(Context& x) {
        if (down()) return e_shutdown;
        if (!window) return e_no_window;
        if (!current) return e_invalid_request;
        return x.arg(1) ? video(x, 5, x.arg(1), 0) : e_pointer;
    }
    Va GetVideoSourceRect(Context& x) {
        const Scratch s(x, 16);
        return video(x, 6, x.arg(1), s);
    }
    Va SetAspectRatioMode(Context& x) { return video(x, 7, x.u32(1)); }
    Va GetAspectRatioMode(Context& x) { return video(x, 8, x.arg(1)); }
    Va GetVideoWindow(Context& x) { return x.put(1, window) ? s_ok : e_pointer; }
    Va UpdateVideo(Context& x) {
        if (down()) return e_shutdown;
        const auto control = display(x);
        if (!control) return e_invalid_request;
        const Scratch s(x, 16);
        x.user("GetClientRect", window, s);
        if (const auto hr = Dword(x.invoke(control.get(), 5, 0, s)); failed(hr)) return hr;
        return Dword(x.invoke(control.get(), 11)); // RepaintVideo
    }
    Va SetBorderColor(Context& x) { return video(x, 13, x.u32(1)); }
    Va GetBorderColor(Context& x) { return video(x, 14, x.arg(1)); }
    Va InsertEffect(Context& x) {
        if (down()) return e_shutdown;
        if (!x.arg(1)) return e_pointer;
        auto identity = x.query(x.arg(1), iid_unknown);
        if (std::ranges::any_of(effects, [&](const Effect& e) { return e.identity.get() == identity.get(); })) return e_index;
        effects.push_back({Ptr::add(x, x.arg(1)), std::move(identity), bool(x.u32(2))});
        return s_ok;
    }
    Va RemoveEffect(Context& x) {
        if (down()) return e_shutdown;
        if (!x.arg(1)) return e_pointer;
        const auto identity = x.query(x.arg(1), iid_unknown);
        return std::erase_if(effects, [&](const Effect& e) { return e.identity.get() == identity.get(); }) ? Dword(s_ok) : e_index;
    }
    Va RemoveAllEffects(Context&) {
        if (down()) return e_shutdown;
        effects.clear();
        return s_ok;
    }
    Va Shutdown(Context& x) { return shut(x), s_ok; }
};

Va MediaItem::GetMediaPlayer(Context& x) {
    if (!x.arg(1)) return e_pointer;
    x.put(1, Va{});
    const auto p = player.lock();
    if (closed || !p) return e_shutdown;
    p->add_ref();
    x.put(1, p->pointer(player_type));
    return s_ok;
}

constexpr Method item_methods[] = {
    MEDIA_METHOD(MediaItem, GetMediaPlayer), MEDIA_METHOD(MediaItem, GetURL), MEDIA_METHOD(MediaItem, GetObject), MEDIA_METHOD(MediaItem, GetUserData),
    MEDIA_METHOD(MediaItem, SetUserData), MEDIA_METHOD(MediaItem, GetStartStopPosition), MEDIA_METHOD(MediaItem, SetStartStopPosition),
    MEDIA_METHOD(MediaItem, HasVideo), MEDIA_METHOD(MediaItem, HasAudio), MEDIA_METHOD(MediaItem, IsProtected), MEDIA_METHOD(MediaItem, GetDuration),
    MEDIA_METHOD(MediaItem, GetNumberOfStreams), MEDIA_METHOD(MediaItem, GetStreamSelection), MEDIA_METHOD(MediaItem, SetStreamSelection),
    MEDIA_METHOD(MediaItem, GetStreamAttribute), MEDIA_METHOD(MediaItem, GetPresentationAttribute), MEDIA_METHOD(MediaItem, GetCharacteristics),
    MEDIA_METHOD(MediaItem, SetStreamSink), MEDIA_METHOD(MediaItem, GetMetadata),
};
constexpr Interface item_type{"IMFPMediaItem", iid_media_item, nullptr, item_methods};
constexpr Method player_methods[] = {
    MEDIA_METHOD(Player, Play), MEDIA_METHOD(Player, Pause), MEDIA_METHOD(Player, Stop), MEDIA_METHOD(Player, FrameStep), MEDIA_METHOD(Player, SetPosition),
    MEDIA_METHOD(Player, GetPosition), MEDIA_METHOD(Player, GetDuration), MEDIA_METHOD(Player, SetRate), MEDIA_METHOD(Player, GetRate),
    MEDIA_METHOD(Player, GetSupportedRates), MEDIA_METHOD(Player, GetState), MEDIA_METHOD(Player, CreateMediaItemFromURL),
    MEDIA_METHOD(Player, CreateMediaItemFromObject), MEDIA_METHOD(Player, SetMediaItem), MEDIA_METHOD(Player, ClearMediaItem),
    MEDIA_METHOD(Player, GetMediaItem), MEDIA_METHOD(Player, GetVolume), MEDIA_METHOD(Player, SetVolume), MEDIA_METHOD(Player, GetBalance),
    MEDIA_METHOD(Player, SetBalance), MEDIA_METHOD(Player, GetMute), MEDIA_METHOD(Player, SetMute), MEDIA_METHOD(Player, GetNativeVideoSize),
    MEDIA_METHOD(Player, GetIdealVideoSize), MEDIA_METHOD(Player, SetVideoSourceRect), MEDIA_METHOD(Player, GetVideoSourceRect),
    MEDIA_METHOD(Player, SetAspectRatioMode), MEDIA_METHOD(Player, GetAspectRatioMode), MEDIA_METHOD(Player, GetVideoWindow),
    MEDIA_METHOD(Player, UpdateVideo), MEDIA_METHOD(Player, SetBorderColor), MEDIA_METHOD(Player, GetBorderColor), MEDIA_METHOD(Player, InsertEffect),
    MEDIA_METHOD(Player, RemoveEffect), MEDIA_METHOD(Player, RemoveAllEffects), MEDIA_METHOD(Player, Shutdown),
};
constexpr Interface player_type{"IMFPMediaPlayer", iid_media_player, nullptr, player_methods};

// ---- Creation ----------------------------------------------------------

Va window_procedure(Context& x) {
    const auto window = x.arg(0);
    auto& players = x.core.state<PlayerWindows>().players;
    if (x.u32(1) == notice_message) {
        const auto it = players.find(window);
        if (const auto player = it == players.end() ? nullptr : it->second.lock()) player->deliver(x);
        return 0;
    }
    if (x.u32(1) == 0x0082) players.erase(window); // WM_NCDESTROY
    return x.user("DefWindowProcW", window, x.u32(1), x.arg(2), x.arg(3));
}
Va make_mailbox(Context& x, const std::shared_ptr<Player>& player) {
    constexpr std::u16string_view name = u"TransmuteMediaPlayer";
    const Scratch c(x, 72 + 64);
    x.memory.write(c + 72, name.data(), 2 * name.size() + 2);
    auto& windows = x.core.state<PlayerWindows>();
    if (!windows.registered) {
        x.memory.write<Va>(c + 8, x.core.service("media", "PlayerWindow"));
        x.memory.write<Va>(c + 24, x.kernel("GetModuleHandleW", 0));
        x.memory.write<Va>(c + 64, c + 72);
        windows.registered = Word(x.user("RegisterClassW", c)) != 0;
    }
    const auto window = x.user("CreateWindowExW", 0, c + 72, 0, 0, 0, 0, 0, 0, Va(-3), 0, x.kernel("GetModuleHandleW", 0), 0); // HWND_MESSAGE
    if (window) windows.players[window] = player;
    return window;
}

Va create_player(Context& x) {
    const auto url = x.arg(0), out = x.arg(5);
    const bool start = x.u32(1);
    if (!out) return e_pointer;
    x.put(5, Va{});
    if (!url && start) return e_invalid_arg;
    if (const auto hr = Dword(x.system("mfplat.dll", "MFStartup", 0x20070, 0)); failed(hr)) return hr;
    const auto player = x.core.make<Player>();
    const auto pointer = Ptr::take(player->pointer(player_type));
    player->options = x.u32(2);
    if (x.arg(3)) player->callback = Ptr::add(x, x.arg(3));
    player->window = x.arg(4);
    player->home = Dword(x.kernel("GetCurrentThreadId"));
    if (const auto hr = allocate_queue(x, player->work); failed(hr)) return hr;
    {
        const Scratch s(x, 24);
        x.memory.write(s, std::array<Va, 3>{});
        if (const auto hr = Dword(x.system("mf.dll", "MFCreateMediaSession", 0, s)); failed(hr)) return hr;
        player->session = Ptr::take(x.memory.read<Va>(s));
        const auto clock = out_pointer(x, player->session.get(), 14); // GetClock
        if (!clock) return e_mf_unexpected;
        player->clock = x.query(clock.get(), iid_presentation_clock);
    }
    if (player->callback && !(player->options & option_free_threaded) && !(player->mailbox = make_mailbox(x, player))) return e_fail;
    player->listen(x);
    if (url) {
        Ptr item;
        if (const auto hr = player->open(x, x.text(url, true), 0, item); failed(hr)) return hr;
        Operation set{ev_item_set};
        set.item = std::move(item);
        player->submit(x, std::move(set));
        if (start) player->submit(x, {ev_play});
    }
    x.add_ref(pointer.get());
    x.put(5, pointer.get());
    return s_ok;
}

constexpr Export exports[] = {
    {"mfplay.dll", "MFPCreateMediaPlayer", create_player},
    {"media", "PlayerWindow", window_procedure},
};

} // namespace
} // namespace transmute::win64::media::mf

namespace transmute::win64::media {
std::span<const Export> mfplay_exports() { return mf::exports; }
} // namespace transmute::win64::media
