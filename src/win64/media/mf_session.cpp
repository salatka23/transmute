#include "win64/media/mf_topology.hpp"

#include <algorithm>
#include <cmath>

// The media session. A thread of its own carries out the commands in order
// and moves the samples: sinks ask for them, transforms make them from what
// they are given, and sources deliver what is asked of them. The events of
// sources, streams and sinks all go through one inbox.
namespace transmute::win64::media::mf {
namespace {

constexpr Dword e_paused_while_stopped = mf_error(0x36fc);

constexpr Guid session_loader = guid(0x1e83d482, 0x1f1c, 0x4571, {0x84, 0x05, 0x88, 0xf4, 0xb2, 0x18, 0x1f, 0x71});
constexpr Guid session_manager = guid(0x1e83d482, 0x1f1c, 0x4571, {0x84, 0x05, 0x88, 0xf4, 0xb2, 0x18, 0x1f, 0x73});
constexpr Guid service_editor = guid(0x65656e1a, 0x077f, 0x4472, {0x83, 0xef, 0x31, 0x6f, 0x11, 0xd5, 0x08, 0x7a});
constexpr Guid service_local_transforms = guid(0xddf5cf9c, 0x4506, 0x45aa, {0xab, 0xf0, 0x6d, 0x5d, 0x94, 0xdd, 0x1b, 0x4a});
constexpr Guid iid_editor = guid(0x676aa6dd, 0x238a, 0x410d, {0xbb, 0x99, 0x65, 0x66, 0x8d, 0x01, 0x60, 0x5a});
constexpr Guid iid_local_transforms = guid(0x149c4d73, 0xb4be, 0x4f8d, {0x8b, 0x87, 0x07, 0x9e, 0x92, 0x6b, 0x6a, 0xdd});
constexpr Guid event_topology_status = guid(0x30c5018d, 0x9a53, 0x454b, {0xad, 0x9e, 0x6d, 0x5f, 0x8f, 0xa7, 0xc4, 0x3b});
constexpr Guid event_capabilities = guid(0x7e5ebcd0, 0x11b8, 0x4abe, {0xaf, 0xad, 0x10, 0xf6, 0x59, 0x9a, 0x7f, 0x42});
constexpr Guid event_capabilities_delta = guid(0x7e5ebcd1, 0x11b8, 0x4abe, {0xaf, 0xad, 0x10, 0xf6, 0x59, 0x9a, 0x7f, 0x42});
constexpr Guid event_start_time = guid(0x5ad914d0, 0x9b45, 0x4a8d, {0xa2, 0xc0, 0x81, 0xd1, 0xe5, 0x0b, 0xfb, 0x07});
constexpr Guid event_time_offset = guid(0x5ad914d1, 0x9b45, 0x4a8d, {0xa2, 0xc0, 0x81, 0xd1, 0xe5, 0x0b, 0xfb, 0x07});
constexpr Guid event_start_time_at_output = guid(0x5ad914d2, 0x9b45, 0x4a8d, {0xa2, 0xc0, 0x81, 0xd1, 0xe5, 0x0b, 0xfb, 0x07});

constexpr Guid format_segment_offset = guid(0xc8b8be77, 0x869c, 0x431d, {0x81, 0x2e, 0x16, 0x96, 0x93, 0xf6, 0x5a, 0x39});

enum : Dword { set_immediate = 1, set_unresolved = 2, set_clear_current = 4 };              // MFSESSION_SETTOPOLOGY_FLAGS
enum : Dword { status_ready = 100, status_started = 200, status_ended = 400 };              // MF_TOPOSTATUS
enum : Dword { can_start = 1, can_seek = 2, can_pause = 4, can_forward = 0x10, can_reverse = 0x20, without_network = 0x40 };

// Slots of the interfaces the session calls.
namespace slot {
enum : unsigned { begin_event = 4, end_event = 5 };                                         // IMFMediaEventGenerator
enum : unsigned { characteristics = 7, source_start = 9, source_stop, source_pause };       // IMFMediaSource
enum : unsigned { stream_descriptor = 8, request_sample };                                  // IMFMediaStream
enum : unsigned { transform_message = 23, process_input };                                  // IMFTransform
enum : unsigned { sink_characteristics = 3, add_stream, stream_count = 6, stream_by_index, stream_by_id, set_clock, get_clock, shut_sink, begin_finalize, end_finalize };
enum : unsigned { media_sink = 7, stream_id, stream_types, process_sample, place_marker, flush };  // IMFStreamSink
enum : unsigned { set_time_source = 8, clock_start = 13, clock_stop, clock_pause };         // IMFPresentationClock
enum : unsigned { set_rate = 3, get_rate };                                                 // IMFRateControl
} // namespace slot

} // namespace

Ptr out_pointer(Context& x, Va object, unsigned slot, std::initializer_list<Va> args, Dword* result) {
    const Scratch cell(x, 8);
    x.memory.write<Va>(cell, 0);
    std::vector<Va> all{object};
    all.insert(all.end(), args);
    all.push_back(cell);
    const auto hr = Dword(x.guest(x.memory.read<Va>(x.memory.read<Va>(object) + 8 * slot), all));
    if (result) *result = hr;
    return failed(hr) ? Ptr{} : Ptr::take(x.memory.read<Va>(cell));
}
Ptr service_of(Context& x, Va object, const Guid& service, const Guid& interface) {
    const auto services = x.query(object, iid_get_service);
    if (!services) return {};
    const Scratch s(x, 40);
    x.memory.write(s, service);
    x.memory.write(s + 16, interface);
    x.memory.write<Va>(s + 32, 0);
    return failed(Dword(x.invoke(services.get(), 3, s, s + 16, s + 32))) ? Ptr{} : Ptr::take(x.memory.read<Va>(s + 32));
}

namespace {

// ---- A presentation ----------------------------------------------------

struct Point;
struct Out {
    Point* down{};
    unsigned input{};
    std::deque<Ptr> ready;
    unsigned wanted{};
    bool ended{}, told{}; // nothing more comes; and the one below knows
};
struct In {
    Point* up{};
    unsigned output{};
    bool asked{}, ended{};
};
// A node of the topology as the samples pass it.
struct Point {
    std::shared_ptr<Node> node;
    std::vector<Out> outs;
    std::vector<In> ins;

    Stage stage;        // of a transform
    bool busy{};        // its outputs are being served
    Ptr stream;         // of a source, after it started
    Dword stream_id{};
    unsigned requested{}; // samples asked of the source
    Time stop{std::numeric_limits<Time>::max()};
    Ptr sink, stream_sink, activate; // of an output
    unsigned wanted{};  // samples the sink waits for
    ClockState told{};  // the last change it reported
    bool marked{};      // the last marker came back
    bool deaf{};        // it has no events

    NodeKind kind() const { return node->kind; }
};
struct Source {
    Ptr source, presentation;
    bool started{}, stopped{}, finished{};
    Dword error{};
};
struct Flow {
    std::shared_ptr<Topology> topology;
    std::vector<std::unique_ptr<Point>> points;
    std::vector<Source> sources;
    std::vector<Va> sinks; // each media sink once, held by its point
    bool begun{};          // it was started once
    std::uint64_t duration{};

    std::vector<Point*> outputs() const {
        std::vector<Point*> all;
        for (const auto& p : points) if (p->kind() == NodeKind::output) all.push_back(p.get());
        return all;
    }
};

struct Session;
// Fetches the events of one object for a session.
struct Subscription {
    std::weak_ptr<Session> session;
    Ptr generator;
    bool lost{};
};
struct Message {
    Va from{};
    Dword type{}, status{};
    Value value;
};
struct Quit {};

extern const Interface session_type, session_service_type, session_support_type, session_rate_type, editor_type, local_type;

struct Session : Object, Events {
    enum class Phase { stopped, started, paused, closed };

    Items options;
    Ptr clock;
    Va signal{}, thread{};
    Dword thread_id{};
    bool quit{}, ending{};
    std::deque<std::function<void(Context&)>> commands;
    std::deque<Message> inbox;
    std::map<Va, std::shared_ptr<Subscription>> subscriptions;

    std::shared_ptr<Flow> flow;
    std::deque<std::shared_ptr<Flow>> next;
    Phase phase{};
    bool flowing{};  // samples are passed on
    bool sourced{};  // the clock has a time source for the current topology
    Dword capabilities{};
    float rate{1};
    bool thin{};
    Ptr manager; // IMFQualityManager, when the program brings one

    std::vector<const Interface*> interfaces() const override {
        return {&session_type, &session_service_type, &session_support_type, &session_rate_type, &editor_type, &local_type};
    }
    // These two are to be had from GetService only.
    bool offers(const Interface& i) const override { return &i != &editor_type && &i != &local_type; }
    void closing(Context& x) override {
        if (!Events::down()) finish(x);
        dispose(x);
        clock.reset();
    }

    // ---- The thread ----------------------------------------------------

    std::shared_ptr<Session> self() { return std::static_pointer_cast<Session>(shared_from_this()); }
    void post(Context& x, Message m) {
        inbox.push_back(std::move(m));
        if (signal) x.set_event(signal);
    }
    Va command(Context& x, std::function<void(Context&)> job) {
        if (Events::down()) return e_shutdown;
        commands.push_back(std::move(job));
        if (!signal) signal = x.make_event(false);
        if (!thread) thread = x.spawn([self = self()](Context& x) { self->work(x); });
        x.set_event(signal);
        return thread ? s_ok : e_out_of_memory;
    }
    void work(Context& x) {
        thread_id = Dword(x.kernel("GetCurrentThreadId"));
        working_ = !quit;
        try {
            while (true) {
                if (!inbox.empty() || commands.empty()) step(x);
                else {
                    const auto job = std::move(commands.front());
                    commands.pop_front();
                    job(x);
                }
                x.settle();
            }
        } catch (const Quit&) {
        }
        working_ = false;
        if (abandoned_) dismiss(x);
    }
    // Handles one event, after waiting for it.
    void step(Context& x) {
        while (inbox.empty()) {
            if (quit) throw Quit{};
            if (!commands.empty() && !waiting_) return;
            x.wait(signal, infinite);
        }
        if (quit) throw Quit{};
        const auto m = std::move(inbox.front());
        inbox.pop_front();
        handle(x, m);
        x.settle();
    }
    template<class F> void await(Context& x, F done) {
        const auto before = std::exchange(waiting_, true);
        while (!done()) step(x);
        waiting_ = before;
    }

    // Events of `object` arrive in the inbox from now on.
    Dword subscribe(Context& x, Va object) {
        if (const auto it = subscriptions.find(object); it != subscriptions.end() && !it->second->lost) return s_ok;
        const auto s = std::make_shared<Subscription>();
        s->session = self();
        s->generator = Ptr::add(x, object);
        const auto hr = begin(x, s);
        if (failed(hr)) return s->generator.reset(), hr;
        subscriptions[object] = s;
        return s_ok;
    }
    void unsubscribe(Va object) {
        const auto it = subscriptions.find(object);
        if (it == subscriptions.end()) return;
        it->second->lost = true;
        it->second->generator.reset();
        subscriptions.erase(it);
    }
    static Dword begin(Context& x, const std::shared_ptr<Subscription>& s) {
        const auto callback = make_callback(x, [s](Context& x, Va result) {
            const auto session = s->session.lock();
            if (!session || s->lost || !s->generator) return;
            const auto object = Ptr::add(x, s->generator.get());
            Dword hr{};
            const auto event = out_pointer(x, object.get(), slot::end_event, {result}, &hr);
            if (s->lost) return;
            Message m{object.get(), 0, hr, {}};
            if (event) {
                const Scratch v(x, 24);
                x.invoke(event.get(), 33, v);
                m.type = x.memory.read<Dword>(v);
                x.invoke(event.get(), 35, v);
                m.status = x.memory.read<Dword>(v);
                x.memory.write(v, std::array<Va, 3>{});
                if (!failed(Dword(x.invoke(event.get(), 36, v)))) {
                    m.value = read_variant(x, v);
                    x.system("ole32.dll", "PropVariantClear", v);
                }
            }
            session->post(x, std::move(m));
            // The session may have dropped the object in the meantime, and the
            // program may have shut it down.
            if (s->lost) return;
            if (failed(hr) || failed(hr = begin(x, s))) {
                if (event) session->post(x, {object.get(), 0, hr, {}});
                s->lost = true;
            }
        });
        return Dword(x.invoke(s->generator.get(), slot::begin_event, callback.get(), 0));
    }

    // ---- Events --------------------------------------------------------

    void handle(Context& x, const Message& m) {
        if (!flow) return;
        for (auto& s : flow->sources)
            if (s.source.get() == m.from) return source_event(x, s, m);
        for (const auto& p : flow->points) {
            if (p->stream && p->stream.get() == m.from) return stream_event(x, *p, m);
            if (p->stream_sink && p->stream_sink.get() == m.from) return sink_event(x, *p, m);
        }
    }
    void source_event(Context& x, Source& s, const Message& m) {
        if (failed(m.status) && !s.error) s.error = m.status;
        switch (m.type) {
        case me_new_stream:
        case me_updated_stream:
            if (m.value.unknown) new_stream(x, s, m.value.unknown.get());
            break;
        case me_source_started:
        case me_source_seeked: s.started = true; break;
        case me_source_stopped: s.stopped = true; break;
        case me_end_of_presentation: s.finished = true; break;
        case me_error: queue(x, me_error, m.status); break;
        }
    }
    void new_stream(Context& x, const Source& s, Va object) {
        auto stream = x.query(object, iid_media_stream);
        const auto descriptor = stream ? out_pointer(x, stream.get(), slot::stream_descriptor) : Ptr{};
        if (!descriptor) return;
        const auto id = descriptor_id(x, descriptor.get());
        for (const auto& p : flow->points) {
            if (p->kind() != NodeKind::source || p->stream_id != id || p->node->unknown(x, node_source).get() != s.source.get()) continue;
            subscribe(x, stream.get());
            p->stream = std::move(stream);
            return;
        }
    }
    static Dword descriptor_id(Context& x, Va descriptor) {
        const Scratch s(x, 8);
        x.invoke(descriptor, 33, s);
        return x.memory.read<Dword>(s);
    }
    void stream_event(Context& x, Point& p, const Message& m) {
        switch (m.type) {
        case me_media_sample: {
            // What was on its way when the source stopped is not wanted.
            if (!p.requested || !m.value.unknown) break;
            --p.requested;
            auto sample = x.query(m.value.unknown.get(), iid_sample);
            auto& out = p.outs[0];
            if (!sample || out.ended) break;
            if (p.stop != std::numeric_limits<Time>::max() && past(x, sample.get(), p.stop)) {
                end(x, p, 0);
                break;
            }
            out.ready.push_back(std::move(sample));
            supply(x, p, 0);
            break;
        }
        case me_stream_tick: // a gap in place of a sample
            if (!p.requested) break;
            --p.requested;
            supply(x, p, 0);
            break;
        case me_end_of_stream: end(x, p, 0); break;
        case me_error: queue(x, me_error, m.status); break;
        }
    }
    static bool past(Context& x, Va sample, Time stop) {
        const Scratch s(x, 8);
        return !failed(Dword(x.invoke(sample, 35, s))) && x.memory.read<Time>(s) >= stop;
    }
    void sink_event(Context& x, Point& p, const Message& m) {
        switch (m.type) {
        case me_sink_started: p.told = ClockState::running; break;
        case me_sink_stopped: p.told = ClockState::stopped; break;
        case me_sink_paused: p.told = ClockState::paused; break;
        case me_sink_request:
            ++p.wanted;
            if (flowing) demand(x, *p.ins[0].up, p.ins[0].output);
            break;
        case me_sink_marker:
            if (!p.ins[0].ended || m.status == e_abort) break;
            p.marked = true;
            if (flowing && std::ranges::all_of(flow->outputs(), &Point::marked)) finished(x);
            break;
        case 0:
            // The sink is gone and answers nothing more.
            p.deaf = true;
            break;
        case me_error: queue(x, me_error, m.status); break;
        }
    }

    // ---- Samples -------------------------------------------------------

    void demand(Context& x, Point& up, unsigned output) {
        ++up.outs[output].wanted;
        supply(x, up, output);
    }
    // Passes samples on as far as they are wanted, and asks for more.
    void supply(Context& x, Point& p, unsigned output) {
        if (p.busy || !flowing) return;
        p.busy = true;
        const auto f = flow;
        auto& out = p.outs[output];
        while (flowing && f == flow && out.wanted) {
            if (!out.ready.empty()) {
                const auto sample = std::move(out.ready.front());
                out.ready.pop_front();
                --out.wanted;
                deliver(x, *out.down, out.input, sample.get());
                continue;
            }
            if (out.ended || !make(x, p, output)) break;
        }
        p.busy = false;
        settle(x, p);
    }
    // Tells those below about the end once they have everything.
    void settle(Context& x, Point& p) {
        for (auto& out : p.outs)
            if (out.ended && out.ready.empty() && out.down && !std::exchange(out.told, true)) finish(x, *out.down, out.input);
    }
    // True when there is something new, a sample or the end.
    bool make(Context& x, Point& p, unsigned output) {
        auto& out = p.outs[output];
        if (p.kind() == NodeKind::source) {
            if (!p.stream) return false;
            while (p.requested < out.wanted) {
                ++p.requested;
                if (const auto hr = Dword(x.invoke(p.stream.get(), slot::request_sample, 0)); failed(hr)) {
                    if (p.requested) --p.requested;
                    if (hr == e_end_of_stream) return out.ended = true;
                    return false;
                }
            }
            return false;
        }
        if (p.kind() == NodeKind::transform) {
            Ptr sample;
            switch (const auto hr = take(x, p, sample)) {
            case s_ok:
                if (sample) out.ready.push_back(std::move(sample));
                return true;
            case e_need_input:
                if (std::ranges::all_of(p.ins, &In::ended)) return out.ended = true;
                break;
            default: return failure(x, p, hr), true;
            }
        }
        bool more{};
        for (auto& in : p.ins) {
            if (in.asked || in.ended || !in.up) continue;
            in.asked = true;
            demand(x, *in.up, in.output);
            more |= !in.asked || in.ended;
        }
        return more;
    }
    // One sample out of a transform, in the format it has by then.
    Dword take(Context& x, Point& p, Ptr& sample) {
        for (unsigned changes = 0; changes < 16; ++changes) {
            const auto hr = take_output(x, p.stage, sample);
            if (hr != e_stream_change) return hr;
            if (const auto error = renew_output(x, p.stage); failed(error)) return error;
            if (const auto error = follow(x, p); failed(error)) return error;
        }
        return e_mf_unexpected;
    }
    // Everything below `p` takes over its new output format.
    Dword follow(Context& x, Point& p) {
        for (const auto& out : p.outs) {
            if (!out.down) continue;
            auto& down = *out.down;
            if (down.kind() == NodeKind::transform) {
                drain(x, down, false);
                const auto before = down.stage.out.copy(x);
                if (const auto hr = follow_input(x, down.stage, p.stage.out); failed(hr)) return hr;
                if (before.list == down.stage.out.list) continue;
                if (const auto hr = follow(x, down); failed(hr)) return hr;
            } else if (down.kind() == NodeKind::output) {
                const auto types = sink_handler(x, down.stream_sink.get());
                if (!types) continue;
                if (const auto hr = Dword(x.invoke(types.get(), 6, make_type(x, p.stage.out).get())); failed(hr)) return hr;
            }
        }
        return s_ok;
    }
    // Gets what a transform still holds.
    void drain(Context& x, Point& p, bool last) {
        const auto transform = p.stage.transform.get();
        if (last) x.invoke(transform, slot::transform_message, message_end_of_stream, 0);
        x.invoke(transform, slot::transform_message, message_drain, 0);
        for (Ptr sample; !failed(take(x, p, sample)); sample.reset())
            if (sample) p.outs[0].ready.push_back(std::move(sample));
    }
    void deliver(Context& x, Point& p, unsigned input, Va sample) {
        p.ins[input].asked = false;
        switch (p.kind()) {
        case NodeKind::output:
            if (p.wanted) --p.wanted;
            if (const auto hr = Dword(x.invoke(p.stream_sink.get(), slot::process_sample, sample)); failed(hr)) failure(x, p, hr);
            return;
        case NodeKind::transform: {
            auto hr = Dword(x.invoke(p.stage.transform.get(), slot::process_input, input, sample, 0));
            if (hr == e_not_accepting) {
                for (Ptr made; !failed(take(x, p, made)); made.reset())
                    if (made) p.outs[0].ready.push_back(std::move(made));
                hr = Dword(x.invoke(p.stage.transform.get(), slot::process_input, input, sample, 0));
            }
            if (failed(hr)) return failure(x, p, hr);
            break;
        }
        default:
            for (auto& out : p.outs) if (out.down) out.ready.push_back(Ptr::add(x, sample));
        }
        for (unsigned i = 0; i < p.outs.size(); ++i) if (p.outs[i].wanted) supply(x, p, i);
    }
    // Nothing more comes into `p`.
    void finish(Context& x, Point& p, unsigned input) {
        p.ins[input].ended = true;
        p.ins[input].asked = false;
        if (p.kind() == NodeKind::output) {
            p.marked = p.deaf || failed(Dword(x.invoke(p.stream_sink.get(), slot::place_marker, 1, 0, 0))); // ENDOFSEGMENT
            if (p.marked && flowing && std::ranges::all_of(flow->outputs(), &Point::marked)) finished(x);
            return;
        }
        if (!std::ranges::all_of(p.ins, &In::ended)) return;
        if (p.kind() == NodeKind::transform) drain(x, p, true);
        for (unsigned i = 0; i < p.outs.size(); ++i) end(x, p, i);
    }
    // Nothing more comes out of `p`.
    void end(Context& x, Point& p, unsigned output) {
        p.outs[output].ended = true;
        p.requested = 0;
        supply(x, p, output);
        if (!p.busy) settle(x, p);
    }
    void failure(Context& x, Point& p, Dword hr) {
        queue(x, me_error, hr);
        for (auto& out : p.outs) out.ended = true;
        if (p.kind() != NodeKind::output) return;
        p.marked = p.ins[0].ended = true;
        p.ins[0].up->outs[p.ins[0].output].wanted = 0;
        if (flowing && std::ranges::all_of(flow->outputs(), &Point::marked)) finished(x);
    }
    void finished(Context& x) {
        flowing = false;
        commands.push_front([this](Context& x) { end_presentation(x); });
        x.set_event(signal);
    }

    // Forgets all samples, as before a start at another place.
    void forget(Context& x, bool transforms, bool sinks) {
        for (const auto& p : flow->points) {
            for (auto& out : p->outs) {
                out.ready.clear();
                out.wanted = 0;
                out.ended = out.told = false;
            }
            for (auto& in : p->ins) in.asked = in.ended = false;
            p->requested = 0;
            p->marked = false;
            if (transforms && p->stage.transform) x.invoke(p->stage.transform.get(), slot::transform_message, message_flush, 0);
            if (sinks && p->stream_sink) x.invoke(p->stream_sink.get(), slot::flush);
        }
    }
    void message(Context& x, Dword what) {
        for (const auto& p : flow->points)
            if (p->stage.transform) x.invoke(p->stage.transform.get(), slot::transform_message, what, 0);
    }

    // ---- Topologies ----------------------------------------------------

    // Activates the sinks of a topology's output nodes.
    Dword bind_sinks(Context& x, Topology& t, std::map<Va, Ptr>& activates) {
        for (const auto& node : t.nodes) {
            if (node->kind != NodeKind::output) continue;
            const auto activate = node->as(x, iid_activate);
            auto sink = activate ? Ptr{} : node->as(x, iid_media_sink);
            if (!activate && !sink) continue;
            if (activate) {
                const Scratch s(x, 24);
                x.memory.write(s, iid_media_sink);
                x.memory.write<Va>(s + 16, 0);
                if (const auto hr = Dword(x.invoke(activate.get(), 33, s, s + 16)); failed(hr)) return hr;
                sink = Ptr::take(x.memory.read<Va>(s + 16));
            }
            const auto id = node->items.u32(node_stream_id, 0);
            Dword hr{};
            auto stream = out_pointer(x, sink.get(), slot::stream_by_id, {id}, &hr);
            if (!stream && !node->items.u32(node_stream_id)) stream = out_pointer(x, sink.get(), slot::stream_by_index, {0});
            if (!stream) stream = out_pointer(x, sink.get(), slot::add_stream, {id, 0}, &hr);
            if (!stream) return hr;
            if (activate) activates[stream.get()] = Ptr::add(x, activate.get());
            node->object = std::move(stream);
        }
        return s_ok;
    }
    Dword resolve(Context& x, const std::shared_ptr<Topology>& given, std::shared_ptr<Topology>& full) {
        if (const auto id = options.id(session_loader)) {
            const Scratch s(x, 48);
            x.memory.write(s, *id);
            x.memory.write(s + 16, iid_topo_loader);
            x.memory.write<Va>(s + 32, 0);
            if (!failed(Dword(x.system("ole32.dll", "CoCreateInstance", s, 0, 1, s + 16, s + 32)))) {
                const auto loader = Ptr::take(x.memory.read<Va>(s + 32));
                Dword hr{};
                const auto made = out_pointer(x, loader.get(), 3, {given->pointer(topology_type)}, &hr);
                if (failed(hr)) return hr;
                full = x.core.as<Topology>(made.get());
                return full ? (full->add_ref(), Dword(s_ok)) : e_topology;
            }
        }
        return resolve_topology(x, *given, full);
    }
    static Dword set_sink_types(Context& x, const Topology& t) {
        for (const auto& node : t.nodes) {
            if (node->kind != NodeKind::output || node->inputs.empty()) continue;
            const auto& link = node->inputs[0].link;
            const auto up = link.node.lock();
            const auto stream = node->as(x, iid_stream_sink);
            Ptr type;
            if (!up || !stream || failed(current_type(x, *up, link.index, true, type)) || !type) continue;
            const auto types = sink_handler(x, stream.get());
            if (!types) continue;
            if (const auto hr = Dword(x.invoke(types.get(), 6, type.get())); failed(hr)) return hr;
        }
        return s_ok;
    }

    std::shared_ptr<Flow> make_flow(Context& x, const std::shared_ptr<Topology>& t, std::map<Va, Ptr>& activates) {
        const auto f = std::make_shared<Flow>();
        f->topology = t;
        std::map<const Node*, Point*> places;
        for (const auto& node : t->nodes) {
            auto p = std::make_unique<Point>();
            p->node = node;
            p->outs.resize(node->outputs.size());
            p->ins.resize(node->inputs.size());
            places[node.get()] = p.get();
            if (node->kind == NodeKind::transform) {
                p->stage.transform = node->as(x, iid_transform);
                p->stage.adapts = !node->items.u32(node_decoder, 0) && x.core.as<Object>(p->stage.transform.get());
                Ptr type;
                if (!failed(current_type(x, *node, 0, false, type)) && type) p->stage.in = read_items(x, type.get());
                if (!failed(current_type(x, *node, 0, true, type)) && type) p->stage.out = read_items(x, type.get());
                p->stage.wanted = p->stage.out.copy(x);
            } else if (node->kind == NodeKind::source) add_source(x, *f, *p);
            else if (node->kind == NodeKind::output) {
                p->stream_sink = node->as(x, iid_stream_sink);
                if (p->stream_sink) p->sink = out_pointer(x, p->stream_sink.get(), slot::media_sink);
                if (const auto it = activates.find(p->stream_sink.get()); it != activates.end()) p->activate = std::move(it->second);
                if (p->sink && std::ranges::find(f->sinks, p->sink.get()) == f->sinks.end()) f->sinks.push_back(p->sink.get());
            }
            f->points.push_back(std::move(p));
        }
        for (const auto& p : f->points)
            for (unsigned i = 0; i < p->outs.size(); ++i) {
                const auto& link = p->node->outputs[i].link;
                const auto down = link.node.lock();
                if (!down || !places.contains(down.get())) continue;
                auto& d = *places[down.get()];
                p->outs[i].down = &d;
                p->outs[i].input = link.index;
                d.ins[link.index].up = p.get();
                d.ins[link.index].output = i;
            }
        // What is not connected takes no part.
        std::erase_if(f->points, [](const auto& p) { return p->kind() == NodeKind::output && (p->ins.empty() || !p->ins[0].up || !p->stream_sink); });
        return f;
    }
    void add_source(Context& x, Flow& f, Point& p) {
        auto source = p.node->unknown(x, node_source);
        if (const auto stream = p.node->unknown(x, node_stream)) p.stream_id = descriptor_id(x, stream.get());
        if (const auto stop = p.node->items.u64(node_media_stop)) p.stop = Time(*stop);
        if (!source || std::ranges::any_of(f.sources, [&](const Source& s) { return s.source.get() == source.get(); })) return;
        Source s;
        s.presentation = p.node->unknown(x, node_presentation);
        if (s.presentation) f.duration = std::max<std::uint64_t>(f.duration, read_items(x, s.presentation.get()).u64(pd_duration).value_or(0));
        s.source = std::move(source);
        f.sources.push_back(std::move(s));
    }

    void topology_status(Context& x, const Flow& f, Dword status) {
        Items items;
        items.set(event_topology_status, status);
        queue(x, me_session_topology_status, s_ok, Value::object(Ptr::add(x, f.topology->pointer(topology_type))), std::move(items));
    }
    // Makes the next topology the current one.
    void advance(Context& x) {
        dispose_flow(x);
        if (next.empty()) return update_capabilities(x);
        flow = std::move(next.front());
        next.pop_front();
        sourced = false;
        message(x, message_begin);
        if (manager) x.invoke(manager.get(), 3, flow->topology->pointer(topology_type));
        topology_status(x, *flow, status_ready);
        update_capabilities(x);
        if (auto after = following_presentation(x, *flow->topology)) queue(x, me_new_presentation, s_ok, Value::object(std::move(after)));
    }
    void dispose_flow(Context& x) {
        const auto old = std::exchange(flow, nullptr);
        if (old) release_flow(x, *old);
    }
    // The sinks are shut down unless the program keeps them.
    void release_flow(Context& x, Flow& f) {
        for (const auto& p : f.points) {
            if (p->stage.transform && f.begun) x.invoke(p->stage.transform.get(), slot::transform_message, message_end, 0);
            if (p->stream) unsubscribe(p->stream.get());
            if (p->stream_sink) unsubscribe(p->stream_sink.get());
        }
        for (const auto& s : f.sources) unsubscribe(s.source.get());
        for (const auto sink : f.sinks) {
            const auto users = [&](const auto& p) { return p->sink.get() == sink && p->node->items.u32(node_keep_sink, 0); };
            if (std::ranges::any_of(f.points, users)) continue;
            x.invoke(sink, slot::shut_sink);
            for (const auto& p : f.points)
                if (p->activate && p->sink.get() == sink) x.invoke(p->activate.get(), 34); // ShutdownObject
        }
        x.core.release(x, *f.topology);
    }
    void update_capabilities(Context& x) {
        Dword now{};
        if (flow) {
            now = can_start | can_seek | can_pause | can_forward | can_reverse | without_network;
            for (const auto& s : flow->sources) {
                const Scratch v(x, 8);
                x.memory.write<Dword>(v, 0);
                if (failed(Dword(x.invoke(s.source.get(), slot::characteristics, v)))) continue;
                const auto c = x.memory.read<Dword>(v);
                if (!(c & 2)) now &= ~can_seek;
                if (!(c & 4)) now &= ~can_pause;
                if (!service_of(x, s.source.get(), service_rate_control, iid_rate_control)) now &= ~(can_forward | can_reverse);
            }
        }
        const auto before = std::exchange(capabilities, now);
        if (before == now) return;
        Items items;
        items.set(event_capabilities, now);
        items.set(event_capabilities_delta, before ^ now);
        queue(x, me_session_capabilities, s_ok, {}, std::move(items));
    }

    void set_topology(Context& x, Dword flags, const std::shared_ptr<Topology>& given) {
        if (phase == Phase::closed) return void(queue(x, me_session_topology_set, e_invalid_request));
        if (flags & set_clear_current && flow) {
            if (phase != Phase::stopped) halt(x);
            dispose_flow(x);
            update_capabilities(x);
        }
        if (!given) return void(queue(x, me_session_topology_set));
        Dword hr{};
        std::map<Va, Ptr> activates;
        std::shared_ptr<Topology> full;
        if (flags & set_unresolved) {
            hr = bind_sinks(x, *given, activates);
            full = given;
            full->add_ref();
        } else {
            const auto bound = x.core.make<Topology>();
            bound->id = given->id;
            bound->copy_from(x, *given);
            hr = bind_sinks(x, *bound, activates);
            if (!failed(hr)) hr = resolve(x, bound, full);
            if (!failed(hr)) hr = set_sink_types(x, *full);
            if (failed(hr) && full) x.core.release(x, *full), full.reset();
            x.core.release(x, *bound);
        }
        if (failed(hr)) return void(queue(x, me_session_topology_set, hr, Value::object(Ptr::add(x, given->pointer(topology_type)))));
        queue(x, me_session_topology_set, s_ok, Value::object(Ptr::add(x, full->pointer(topology_type))));
        next.push_back(make_flow(x, full, activates));
        const bool idle = phase == Phase::stopped && (!flow || flow->begun);
        if (flags & set_immediate && phase != Phase::stopped) {
            // Goes on with the new one at once.
            while (next.size() > 1) release_flow(x, *next.front()), next.pop_front();
            halt(x);
            advance(x);
            start(x, Value{});
        } else if (idle) advance(x);
    }

    // ---- Commands ------------------------------------------------------

    // Waits until the sinks followed the clock.
    void await_sinks(Context& x, ClockState state) {
        await(x, [&] { return !flow || std::ranges::all_of(flow->outputs(), [&](const Point* p) { return p->deaf || p->told == state; }); });
    }
    void reset_told() {
        for (auto* p : flow->outputs()) p->told = ClockState::invalid;
    }
    // Stops the clock and the sources and forgets the samples.
    Dword halt(Context& x) {
        flowing = false;
        reset_told();
        if (!failed(Dword(x.invoke(clock.get(), slot::clock_stop)))) await_sinks(x, ClockState::stopped);
        const auto hr = stop_sources(x);
        forget(x, true, true);
        for (const auto& p : flow->points) p->wanted = 0;
        phase = Phase::stopped;
        return hr;
    }
    Dword stop_sources(Context& x) {
        Dword result{};
        for (auto& s : flow->sources) {
            s.stopped = false;
            s.error = 0;
            const auto hr = Dword(x.invoke(s.source.get(), slot::source_stop));
            if (failed(hr)) s.error = result = hr;
        }
        await(x, [&] { return std::ranges::all_of(flow->sources, [](const Source& s) { return s.stopped || s.error; }); });
        for (const auto& s : flow->sources) if (s.error) result = s.error;
        return result;
    }

    Dword prepare_clock(Context& x) {
        if (!sourced) {
            Ptr time;
            for (const auto sink : flow->sinks)
                if (!time) time = x.query(sink, iid_time_source);
            if (!time) {
                const Scratch cell(x, 8);
                if (const auto hr = Dword(x.system("mfplat.dll", "MFCreateSystemTimeSource", cell)); failed(hr)) return hr;
                time = Ptr::take(x.memory.read<Va>(cell));
            }
            if (const auto hr = Dword(x.invoke(clock.get(), slot::set_time_source, time.get())); failed(hr)) return hr;
            sourced = true;
        }
        for (const auto sink : flow->sinks) {
            const auto has = out_pointer(x, sink, slot::get_clock);
            if (has.get() != clock.get())
                if (const auto hr = Dword(x.invoke(sink, slot::set_clock, clock.get())); failed(hr)) return hr;
            const Scratch cell(x, 8);
            x.invoke(sink, slot::stream_count, cell);
        }
        for (auto* p : flow->outputs())
            if (failed(subscribe(x, p->stream_sink.get()))) p->deaf = true;
        return s_ok;
    }

    void started(Context& x, Dword hr) { queue(x, me_session_started, hr); }
    bool source_gone(Context& x) {
        const Scratch cell(x, 8);
        for (const auto& s : flow->sources)
            if (Dword(x.invoke(s.source.get(), slot::characteristics, cell)) == e_shutdown) return true;
        return false;
    }
    void start(Context& x, const Value& position) {
        if (phase == Phase::closed || !flow) return started(x, e_invalid_request);
        const bool seeks = position.type == vt_i8;
        if (position.type != vt_empty && !seeks) return started(x, e_time_format);
        const auto wanted = seeks ? Time(position.raw[0]) : 0;
        if (seeks && flow->duration && wanted > Time(flow->duration)) return started(x, e_position);
        const auto before = phase;
        if (before == Phase::started && !seeks) {
            const auto hr = prepare_clock(x);
            return started(x, hr);
        }
        const bool resumes = before == Phase::paused && !seeks, moves = before != Phase::stopped && seeks;

        Dword hr{};
        reset_told();
        for (auto& s : flow->sources) {
            s.started = s.finished = false;
            s.error = 0;
            if (failed(hr = subscribe(x, s.source.get()))) break;
        }
        if (moves) {
            flowing = false;
            stop_sources(x);
            forget(x, true, false);
        } else if (!resumes) forget(x, false, false);
        if (!failed(hr)) {
            const Scratch s(x, 40);
            x.memory.write(s, null_guid);
            // Where the topology's part of the source begins.
            Value from = position.copy(x);
            if (!seeks && !resumes)
                for (const auto& p : flow->points)
                    if (const auto at = p->node->items.u64(node_media_start); p->kind() == NodeKind::source && at && *at) from = Value::i64(Time(*at));
            write_variant(x, s + 16, from);
            for (auto& source : flow->sources) {
                hr = Dword(x.invoke(source.source.get(), slot::source_start, source.presentation.get(), s, s + 16));
                if (failed(hr)) break;
            }
        }
        if (!failed(hr)) {
            await(x, [&] { return std::ranges::all_of(flow->sources, [](const Source& s) { return s.started || s.error; }); });
            for (const auto& s : flow->sources) if (s.error) hr = s.error;
        }
        // The program shut the source down in the meantime.
        if (hr == e_shutdown) hr = before == Phase::stopped ? e_invalid_request : Dword(s_ok);
        if (failed(hr)) {
            if (moves) {
                // The position is lost; what ran before has stopped.
                x.invoke(clock.get(), slot::clock_stop);
                phase = Phase::stopped;
            }
            return started(x, hr);
        }
        if (before == Phase::stopped) message(x, message_start_of_stream);
        if (!flow->begun) topology_status(x, *flow, status_started);
        flow->begun = true;
        flowing = true;
        if (moves) {
            // What the sinks asked for before is still due to them.
            for (auto* p : flow->outputs())
                for (auto n = p->wanted; n--;) demand(x, *p->ins[0].up, p->ins[0].output);
            for (const auto& p : flow->points)
                if (p->stream_sink) x.invoke(p->stream_sink.get(), slot::flush);
        }
        if (failed(hr = prepare_clock(x))) return started(x, hr);
        if (rate != 1 && before == Phase::stopped) set_clock_rate(x);
        const auto at = resumes ? current_position : wanted;
        if (failed(hr = Dword(x.invoke(clock.get(), slot::clock_start, at)))) return started(x, hr);
        phase = Phase::started;
        await_sinks(x, ClockState::running);
        // A source may also go while the clock and the sinks start.
        if (before == Phase::stopped && source_gone(x)) {
            halt(x);
            return started(x, e_invalid_request);
        }
        started(x, s_ok);
        Items items;
        items.set(event_start_time, Value::u64(Va(wanted)));
        items.set(event_time_offset, Value::u64(0));
        items.set(event_start_time_at_output, Value::u64(Va(wanted)));
        if (!resumes) queue(x, me_session_notify_presentation, s_ok, {}, std::move(items));
    }
    // Starts inside a segment of a sequencer source.
    void start_segment(Context& x, Dword segment, Time offset) {
        while (flow && segment_of(*flow->topology) != segment && !next.empty()) {
            if (phase != Phase::stopped) halt(x);
            advance(x);
        }
        if (!flow || segment_of(*flow->topology) != segment) return started(x, e_invalid_request);
        start(x, Value::i64(offset));
    }
    void pause(Context& x) {
        if (phase == Phase::closed || !flow) return void(queue(x, me_session_paused, e_invalid_request));
        if (phase == Phase::stopped) return void(queue(x, me_session_paused, e_paused_while_stopped));
        if (phase == Phase::paused) return void(queue(x, me_session_paused));
        reset_told();
        auto hr = Dword(x.invoke(clock.get(), slot::clock_pause));
        for (const auto& s : flow->sources)
            if (const auto r = Dword(x.invoke(s.source.get(), slot::source_pause)); failed(r) && !failed(hr)) hr = r;
        phase = Phase::paused;
        await_sinks(x, ClockState::paused);
        queue(x, me_session_paused, hr);
    }
    void stop(Context& x) {
        if (phase == Phase::closed || !flow) return void(queue(x, me_session_stopped, e_invalid_request));
        const auto hr = phase == Phase::stopped ? Dword(s_ok) : halt(x);
        queue(x, me_session_stopped, hr);
    }
    void close(Context& x) {
        if (phase == Phase::closed) return void(queue(x, me_session_closed, e_invalid_request));
        Dword hr{};
        if (flow && phase != Phase::stopped) hr = halt(x);
        if (flow && flow->begun)
            for (const auto sink : flow->sinks)
                if (const auto r = finalize(x, sink); failed(r) && !failed(hr)) hr = r;
        if (flow && !failed(hr) && source_gone(x)) hr = e_shutdown;
        clear_next(x);
        dispose_flow(x);
        phase = Phase::closed;
        queue(x, me_session_closed, hr);
    }
    Dword finalize(Context& x, Va sink) {
        const auto file = x.query(sink, iid_finalizable_sink);
        if (!file) return s_ok;
        struct Wait { bool done{}; Dword status{}; };
        const auto wait = std::make_shared<Wait>();
        const auto callback = make_callback(x, [wait, self = self(), sink = std::make_shared<Ptr>(Ptr::add(x, file.get()))](Context& x, Va result) {
            wait->status = Dword(x.invoke(sink->get(), slot::end_finalize, result));
            wait->done = true;
            self->post(x, {});
        });
        if (const auto hr = Dword(x.invoke(file.get(), slot::begin_finalize, callback.get(), 0)); failed(hr)) return hr;
        await(x, [&] { return wait->done; });
        return wait->status;
    }
    void clear_next(Context& x) {
        for (const auto& f : std::exchange(next, {})) release_flow(x, *f);
    }
    void clear(Context& x) {
        if (phase == Phase::closed) return void(queue(x, me_session_topologies_cleared, e_invalid_request));
        clear_next(x);
        queue(x, me_session_topologies_cleared);
    }
    void end_presentation(Context& x) {
        if (!flow || phase == Phase::stopped || phase == Phase::closed) return;
        queue(x, me_end_of_presentation);
        topology_status(x, *flow, status_ended);
        halt(x);
        if (next.empty()) return void(queue(x, me_session_ended));
        advance(x);
        start(x, Value{});
    }

    // ---- The rate ------------------------------------------------------

    Dword set_clock_rate(Context& x) {
        const auto control = x.query(clock.get(), iid_rate_control);
        return Dword(x.invoke_fp(control.get(), slot::set_rate, {0, std::bit_cast<Dword>(rate)}, {{0, 0, 4, 0}, 0}));
    }
    void change_rate(Context& x, bool thins, float wanted) {
        Dword hr{};
        if (flow)
            for (const auto& s : flow->sources) {
                const auto control = service_of(x, s.source.get(), service_rate_control, iid_rate_control);
                if (control) hr = Dword(x.invoke_fp(control.get(), slot::set_rate, {Va(thins), std::bit_cast<Dword>(wanted)}, {{0, 0, 4, 0}, 0}));
                else if (wanted != 1 || thins) hr = e_rate;
                if (failed(hr)) break;
            }
        if (failed(hr)) return void(queue(x, me_session_rate_changed, hr));
        Value v;
        v.type = 4; // VT_R4
        v.raw[0] = std::bit_cast<Dword>(wanted);
        if (flow) {
            rate = wanted;
            thin = thins;
            if (sourced) hr = set_clock_rate(x);
        }
        queue(x, me_session_rate_changed, hr, failed(hr) ? Value{} : std::move(v));
    }

    // ---- The end -------------------------------------------------------

    // Stops the thread, which may be waiting for a program that never
    // answers, and lets everything go.
    void finish(Context& x) {
        shut_down(x, false);
        quit = true;
        commands.clear();
        if (signal) x.set_event(signal);
        if (thread && Dword(x.kernel("GetCurrentThreadId")) != thread_id) x.wait(thread, 5000);
        x.close(std::exchange(thread, 0));
        if (working_) abandoned_ = true;
        else dismiss(x);
    }
    void dismiss(Context& x) {
        inbox.clear();
        flowing = false;
        if (flow && phase != Phase::stopped) x.invoke(clock.get(), slot::clock_stop);
        for (const auto& [object, s] : subscriptions) s->lost = true, s->generator.reset();
        subscriptions.clear();
        if (flow) flow->begun = false; // the transforms are not told
        dispose_flow(x);
        clear_next(x);
        if (manager) x.invoke(std::exchange(manager, {}).get(), 8);
        if (const auto end = x.query(clock.get(), iid_shutdown)) x.invoke(end.get(), 3);
        x.close(std::exchange(signal, 0));
    }

    // ---- IMFMediaSession -----------------------------------------------

    static Dword check(Context& x, const Topology& t) {
        for (const auto& node : t.nodes) {
            if (node->kind != NodeKind::source) continue;
            if (!node->unknown(x, node_source)) return e_no_source;
            const auto presentation = node->unknown(x, node_presentation), stream = node->unknown(x, node_stream);
            if (!presentation) return e_no_presentation;
            if (!stream) return e_no_stream_descriptor;
            const Scratch s(x, 16);
            x.memory.write<Dword>(s, 0);
            x.invoke(presentation.get(), 33, s);
            const auto id = descriptor_id(x, stream.get());
            for (auto n = x.memory.read<Dword>(s); n--;) {
                x.memory.write<Va>(s + 8, 0);
                if (failed(Dword(x.invoke(presentation.get(), 34, n, s, s + 8)))) continue;
                const auto selected = x.memory.read<Dword>(s);
                const auto other = Ptr::take(x.memory.read<Va>(s + 8));
                if (other && !selected && descriptor_id(x, other.get()) == id) return e_not_selected;
            }
        }
        return s_ok;
    }
    Va SetTopology(Context& x) {
        if (Events::down()) return e_shutdown;
        const auto flags = x.u32(1);
        std::shared_ptr<Topology> t;
        std::shared_ptr<Ptr> held;
        if (x.arg(2)) {
            t = x.core.as<Topology>(x.arg(2));
            if (!t) return e_invalid_arg;
            if (const auto hr = check(x, *t); failed(hr)) return hr;
            held = std::make_shared<Ptr>(Ptr::add(x, x.arg(2)));
        } else if (!(flags & set_clear_current)) return e_invalid_arg;
        return command(x, [this, flags, t, held](Context& x) { set_topology(x, flags, t); });
    }
    Va ClearTopologies(Context& x) { return command(x, [this](Context& x) { clear(x); }); }
    Va Start(Context& x) {
        if (!x.arg(2)) return e_pointer;
        if (Events::down()) return e_shutdown;
        const auto position = std::make_shared<Value>(read_variant(x, x.arg(2)));
        if (const auto format = x.arg(1) ? x.id(1) : null_guid; format == format_segment_offset) {
            const auto to = position->unknown ? segment_offset(x, position->unknown.get()) : std::nullopt;
            if (!to) return e_invalid_arg;
            return command(x, [this, to](Context& x) { start_segment(x, to->first, to->second); });
        } else if (format != null_guid) return e_time_format;
        return command(x, [this, position](Context& x) { start(x, *position); });
    }
    Va Pause(Context& x) { return command(x, [this](Context& x) { pause(x); }); }
    Va Stop(Context& x) { return command(x, [this](Context& x) { stop(x); }); }
    Va Close(Context& x) { return command(x, [this](Context& x) { close(x); }); }
    Va Shutdown(Context& x) {
        if (Events::down()) return e_shutdown;
        finish(x);
        return s_ok;
    }
    Va GetClock(Context& x) {
        if (!x.arg(1)) return e_pointer;
        if (Events::down()) return e_shutdown;
        return Dword(x.invoke(clock.get(), 0, address_of(x, iid_clock), x.arg(1)));
    }
    Va GetSessionCapabilities(Context& x) {
        if (!x.arg(1)) return e_pointer;
        if (Events::down()) return e_shutdown;
        x.put(1, capabilities);
        return s_ok;
    }
    Va GetFullTopology(Context& x) {
        if (!x.arg(3)) return e_pointer;
        x.put(3, Va{});
        if (Events::down()) return e_shutdown;
        std::shared_ptr<Topology> found;
        if (x.u32(1) & 1) found = flow ? flow->topology : nullptr; // MFSESSION_GETFULLTOPOLOGY_CURRENT
        else {
            if (flow && flow->topology->id == x.arg(2)) found = flow->topology;
            for (const auto& f : next) if (f->topology->id == x.arg(2)) found = f->topology;
        }
        if (!found) return e_invalid_request;
        found->add_ref();
        x.put(3, found->pointer(topology_type));
        return s_ok;
    }
    // A GUID in guest memory for as long as the session lives.
    Va address_of(Context& x, const Guid& id) {
        if (!cell_) cell_.emplace(x, 16);
        x.memory.write(*cell_, id);
        return *cell_;
    }

    // ---- Services ------------------------------------------------------

    Va GetService(Context& x) {
        if (!x.arg(1) || !x.arg(2) || !x.arg(3)) return e_pointer;
        x.put(3, Va{});
        if (Events::down()) return e_shutdown;
        const auto service = x.id(1), wanted = x.id(2);
        if (service == service_rate_control) return query(x, wanted, x.arg(3));
        if (service == service_editor || service == service_local_transforms) {
            const auto& type = service == service_editor ? editor_type : local_type;
            if (wanted != type.id) return e_no_interface;
            add_ref();
            x.put(3, Object::pointer(type));
            return s_ok;
        }
        if (!flow) return e_no_interface;
        std::vector<Ptr> objects;
        for (const auto& p : flow->points) {
            if (p->sink) objects.push_back(Ptr::add(x, p->sink.get()));
            if (p->stream_sink) objects.push_back(Ptr::add(x, p->stream_sink.get()));
            if (p->stage.transform) objects.push_back(Ptr::add(x, p->stage.transform.get()));
        }
        Va result = e_no_interface;
        for (const auto& object : objects) {
            const auto services = x.query(object.get(), iid_get_service);
            if (!services) continue;
            result = Dword(x.invoke(services.get(), 3, x.arg(1), x.arg(2), x.arg(3)));
            if (!failed(Dword(result))) return result;
        }
        return result;
    }

    // What all sources and sinks can do.
    std::vector<Ptr> limits(Context& x) {
        std::vector<Ptr> objects, all;
        if (flow) {
            for (const auto& s : flow->sources) objects.push_back(Ptr::add(x, s.source.get()));
            for (const auto s : flow->sinks) objects.push_back(Ptr::add(x, s));
        }
        for (const auto& o : objects)
            if (auto support = service_of(x, o.get(), service_rate_control, iid_rate_support)) all.push_back(std::move(support));
        return all;
    }
    Va limit(Context& x, unsigned slot) {
        if (Events::down()) return e_shutdown;
        if (!x.arg(3)) return e_pointer;
        float value = slot == 3 ? 0 : std::numeric_limits<float>::max();
        const Scratch cell(x, 8);
        for (const auto& s : limits(x)) {
            if (const auto hr = Dword(x.invoke(s.get(), slot, x.arg(1), x.arg(2), cell)); failed(hr)) return hr;
            const auto one = std::abs(x.memory.read<float>(cell));
            value = slot == 3 ? std::max(value, one) : std::min(value, one);
        }
        x.put(3, x.i32(1) ? -value : value);
        return s_ok;
    }
    Va GetSlowestRate(Context& x) { return limit(x, 3); }
    Va GetFastestRate(Context& x) { return limit(x, 4); }
    Va IsRateSupported(Context& x) {
        if (Events::down()) return e_shutdown;
        const auto wanted = x.call.fp<float>(2);
        auto nearest = wanted;
        Dword result{};
        const Scratch cell(x, 8);
        for (const auto& s : limits(x)) {
            x.memory.write(cell, nearest);
            const auto hr = Dword(x.invoke_fp(s.get(), 5, {x.arg(1), std::bit_cast<Dword>(nearest), Va(cell)}, {{0, 0, 4, 0}, 0}));
            if (failed(hr)) result = hr;
            nearest = x.memory.read<float>(cell);
        }
        x.put(3, nearest);
        return result;
    }
    Va SetRate(Context& x) {
        const auto wanted = x.call.fp<float>(2);
        const bool thins = x.u32(1);
        return command(x, [this, thins, wanted](Context& x) { change_rate(x, thins, wanted); });
    }
    Va GetRate(Context& x) {
        if (Events::down()) return e_shutdown;
        if (!x.arg(2)) return e_pointer;
        x.put(1, Dword(thin));
        x.put(2, rate);
        return s_ok;
    }

    // Changes attributes of nodes of the current topology.
    Va UpdateNodeAttributes(Context& x) {
        struct Update { Va node; Guid key; Dword type, pad; Va value; };
        static_assert(sizeof(Update) == 40);
        if (Events::down()) return e_shutdown;
        if (x.u32(2) && !x.arg(3)) return e_pointer;
        const auto updates = read_array<Update>(x.memory, x.arg(3), x.u32(2));
        std::shared_ptr<Topology> t;
        if (flow && flow->topology->id == x.arg(1)) t = flow->topology;
        for (const auto& f : next) if (f->topology->id == x.arg(1)) t = f->topology;
        if (!t) return e_not_found;
        for (const auto& u : updates) {
            const auto node = t->find(u.node);
            if (!node) return e_not_found;
            node->items.set(u.key, u.type == vt_ui4 ? Value(Dword(u.value)) : u.type == vt_r8 ? Value::real(std::bit_cast<double>(u.value)) : Value::u64(u.value));
            if (!flow || u.key != node_media_stop) continue;
            for (const auto& p : flow->points) if (p->node == node) p->stop = Time(u.value);
        }
        return s_ok;
    }
    Va RegisterMFTs(Context& x) {
        // CLSID, category, flags, name, and the types of both sides.
        struct Info { Guid id, category; Dword flags, pad; Va name; Dword inputs, pad1; Va input_types; Dword outputs, pad2; Va output_types; };
        static_assert(sizeof(Info) == 80);
        if (!x.arg(1) && x.u32(2)) return e_pointer;
        for (Dword i = 0; i < x.u32(2); ++i) {
            const auto at = x.arg(1) + i * sizeof(Info);
            const auto info = x.memory.read<Info>(at);
            const auto hr = Dword(x.system("mfplat.dll", "MFTRegisterLocalByCLSID", at, at + 16, info.name, info.flags, info.inputs, info.input_types,
                                           info.outputs, info.output_types));
            if (failed(hr)) return hr;
        }
        return s_ok;
    }

private:
    bool waiting_{};
    bool working_{}, abandoned_{}; // the thread has the topologies; it is to clean up when it ends
    std::optional<Scratch> cell_;
};

constexpr Method session_methods[] = {
    MEDIA_METHOD(Session, SetTopology), MEDIA_METHOD(Session, ClearTopologies), MEDIA_METHOD(Session, Start), MEDIA_METHOD(Session, Pause),
    MEDIA_METHOD(Session, Stop), MEDIA_METHOD(Session, Close), MEDIA_METHOD(Session, Shutdown), MEDIA_METHOD(Session, GetClock),
    MEDIA_METHOD(Session, GetSessionCapabilities), MEDIA_METHOD(Session, GetFullTopology),
};
constexpr Method session_service_methods[] = {MEDIA_METHOD(Session, GetService)};
constexpr Method session_support_methods[] = {
    MEDIA_METHOD(Session, GetSlowestRate), MEDIA_METHOD(Session, GetFastestRate), MEDIA_METHOD(Session, IsRateSupported),
};
constexpr Method session_rate_methods[] = {MEDIA_METHOD(Session, SetRate), MEDIA_METHOD(Session, GetRate)};
constexpr Method editor_methods[] = {MEDIA_METHOD(Session, UpdateNodeAttributes)};
constexpr Method local_methods[] = {MEDIA_METHOD(Session, RegisterMFTs)};
constexpr Interface session_type{"IMFMediaSession", iid_media_session, &event_generator_type, session_methods};
constexpr Interface session_service_type{"IMFGetService.Session", iid_get_service, nullptr, session_service_methods};
constexpr Interface session_support_type{"IMFRateSupport.Session", iid_rate_support, nullptr, session_support_methods};
constexpr Interface session_rate_type{"IMFRateControl.Session", iid_rate_control, nullptr, session_rate_methods};
constexpr Interface editor_type{"IMFTopologyNodeAttributeEditor", iid_editor, nullptr, editor_methods};
constexpr Interface local_type{"IMFLocalMFTRegistration", iid_local_transforms, nullptr, local_methods};

Va create_session(Context& x) {
    if (!x.arg(1)) return e_pointer;
    x.put(1, Va{});
    const auto session = x.core.make<Session>();
    if (x.arg(0)) session->options = read_items(x, x.arg(0));
    const Scratch s(x, 48);
    if (const auto hr = Dword(x.system("mf.dll", "MFCreatePresentationClock", s)); failed(hr)) return x.core.release(x, *session), hr;
    session->clock = Ptr::take(x.memory.read<Va>(s));
    // The standard quality manager has nothing to do here.
    if (const auto id = session->options.id(session_manager); id && *id != null_guid) {
        x.memory.write(s, *id);
        x.memory.write(s + 16, iid_quality_manager);
        x.memory.write<Va>(s + 32, 0);
        if (!failed(Dword(x.system("ole32.dll", "CoCreateInstance", s, 0, 1, s + 16, s + 32)))) {
            session->manager = Ptr::take(x.memory.read<Va>(s + 32));
            x.invoke(session->manager.get(), 4, session->clock.get());
        }
    }
    return x.give(x.arg(1), session, session_type);
}

constexpr Export exports[] = {{"mf.dll", "MFCreateMediaSession", create_session}};

} // namespace
} // namespace transmute::win64::media::mf

namespace transmute::win64::media {
std::span<const Export> mf_session_exports() { return mf::exports; }
} // namespace transmute::win64::media
