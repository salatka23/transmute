#include "win64/media/ds_device.hpp"
#include "win64/media/ds_file.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <deque>
#include <set>

// The filter graph manager: it owns filters, connects them, finds what lies
// between a source and a renderer, and moves them all from state to state.
namespace transmute::win64::media::ds {
namespace {

constexpr Guid iid_pin_flags_callback = guid(0x4995f511, 0x9ddb, 0x4f12, {0xbd, 0x3b, 0xf0, 0x46, 0x11, 0x80, 0x7b, 0x79}); // IAMGraphBuilderCallback
constexpr Guid iid_frame_step = guid(0xe46a9787, 0x2b71, 0x444d, {0xa4, 0xb5, 0x1f, 0xab, 0x7b, 0x70, 0x8d, 0x6a});
constexpr Dword e_abort = 0x80004004;
constexpr Time lead = 100'000; // between Run and stream time zero

// ---- The thread filters live on ----------------------------------------

// Video renderers have windows, which belong to the thread that made them.
// Programs that wait in GetEvent do not run a message loop, so a thread that
// does makes the filters.
struct Job {
    std::function<void(Context&)> body;
    Va done{};
};
struct FilterThread : media::State {
    std::deque<std::shared_ptr<Job>> jobs;
    Va wake{};
    Va id{}; // of the thread
};

void serve(Context& x) {
    auto& t = x.core.state<FilterThread>();
    t.id = Dword(x.kernel("GetCurrentThreadId"));
    x.system("ole32.dll", "CoInitializeEx", 0, 0);
    Scratch cells(x, 64);
    x.memory.write(cells, t.wake);
    for (;;) {
        while (!t.jobs.empty()) {
            const auto job = t.jobs.front();
            t.jobs.pop_front();
            job->body(x);
            x.settle();
            x.set_event(job->done);
        }
        while (Dword(x.user("PeekMessageW", cells + 16, 0, 0, 0, 1))) {
            x.user("TranslateMessage", cells + 16);
            x.user("DispatchMessageW", cells + 16);
        }
        if (t.jobs.empty()) x.user("MsgWaitForMultipleObjects", 1, cells, 0, infinite, 0x1cff); // QS_ALLINPUT
    }
}

void on_filter_thread(Context& x, std::function<void(Context&)> body) {
    auto& t = x.core.state<FilterThread>();
    if (!t.wake) {
        t.wake = x.make_event(false);
        x.close(x.spawn(serve));
    }
    if (t.id && t.id == Dword(x.kernel("GetCurrentThreadId"))) return body(x);
    const auto job = std::make_shared<Job>();
    job->body = std::move(body);
    job->done = x.make_event(true);
    t.jobs.push_back(job);
    x.set_event(t.wake);
    x.wait(job->done, infinite);
    x.close(job->done);
}

template<class T> bool has(const std::vector<T>& list, const T& value) { return std::ranges::find(list, value) != list.end(); }

// ---- The graph ---------------------------------------------------------

struct Member {
    Ptr filter;
    std::u16string name;
    Ptr seeking; // when it can seek by media time
    bool asked{}; // for `seeking`
    bool renderer{}, done{}; // while running
};
using Members = std::vector<std::shared_ptr<Member>>;

struct Event { Dword code; Va first, second; };

Dword thread_id(Context& x) { return Dword(x.kernel("GetCurrentThreadId")); }

// A change to the running state that waits for the filters to be ready.
struct Pending { bool cancelled{}, stops{}; Va thread{}; Dword worker{}; };

// A search for a way from a pin.
struct Search {
    bool existing{}; // no renderers but those in the graph
    std::vector<Va> filters; // on the way
    std::vector<Guid> classes; // of those that were created
    bool no_audio{};
    bool connected{}; // to anything
};

extern const Interface graph_type, media_control_type, media_event_type, event_sink_type, graph_media_filter_type, graph_seeking_type, basic_audio_type,
    basic_video_type, video_window_type, graph_config_type, graph_version_type, frame_step_type, site_type;

struct Graph : Object, Positioned {
    bool own_thread{true};
    Members members; // in the order they came
    unsigned version{};
    State state{};
    std::shared_ptr<Pending> pending;
    std::shared_ptr<Pending> acting; // the one whose thread is calling the filters now

    Ptr clock;
    bool clock_chosen{};
    Time start{}, elapsed{}; // the clock at stream time zero, and the stream time when last paused

    Time current{}, stop{}; // of the last seek
    double rate{1};
    Guid time_format = time_media;
    bool completed{}, counted{};

    std::deque<Event> events;
    Va signal{}, finished{}; // events: something happened, and playing ended
    Dword finished_code{};
    std::set<Dword> undisturbed; // events without default handling
    std::tuple<Va, Dword, Va> window{}; // to notify: the window, message and parameter
    Dword notify_flags{};

    bool aborted{};
    Ptr site;
    std::shared_ptr<Object> mapper;

    std::vector<const Interface*> interfaces() const override {
        return {&graph_type, &media_control_type, &media_event_type, &event_sink_type, &graph_media_filter_type, &graph_seeking_type, &position_type, &basic_audio_type,
                &basic_video_type, &video_window_type, &graph_config_type, &graph_version_type, &frame_step_type, &site_type};
    }
    // The filter mapper is part of the graph.
    Va query_other(Context& x, const Guid& id, Va out) override {
        if (id != old_guid(0x56a868a3) && (id[0] & 0xfe) != 0xb0) return e_no_interface;
        if (!mapper) {
            mapper = make_filter_mapper(x);
            mapper->outer = outer ? outer : unknown();
        }
        return mapper->query(x, id, out);
    }

    Va self() const { return pointer(graph_type); }

    // ---- Filters in the graph ----

    std::shared_ptr<Member> member(Va filter) const {
        const auto found = std::ranges::find_if(members, [&](const auto& m) { return m->filter.get() == filter; });
        return found == members.end() ? nullptr : *found;
    }
    std::shared_ptr<Member> named(std::u16string_view name) const {
        const auto found = std::ranges::find(members, name, [](const auto& m) -> const std::u16string& { return m->name; });
        return found == members.end() ? nullptr : *found;
    }
    Members newest_first() const { return {members.rbegin(), members.rend()}; }
    // Each filter after those it sends to.
    Members downstream_first(Context& x) {
        Members out, seen;
        const auto visit = [&](auto&& me, const std::shared_ptr<Member>& m) -> void {
            if (has(seen, m)) return;
            seen.push_back(m);
            for (const auto& pin : enumerate_pins(x, m->filter.get())) {
                if (!is_output(x, pin.get())) continue;
                const auto peer = connected_to(x, pin.get());
                if (!peer) continue;
                if (const auto next = member(pin_info(x, peer.get()).filter.get())) me(me, next);
            }
            out.push_back(m);
        };
        const auto all = members;
        for (const auto& m : all) visit(visit, m);
        return out;
    }

    Dword add(Context& x, Va filter, std::u16string name) {
        const bool given = !name.empty();
        bool renamed = false;
        const auto base = name;
        for (unsigned i = 1; name.empty() || named(name); ++i) {
            auto digits = std::to_string(i);
            digits.insert(0, digits.size() < 4 ? 4 - digits.size() : 0, '0');
            name = given ? base + u' ' : u"";
            name.append(digits.begin(), digits.end());
            renamed = given;
        }
        const auto text = x.task_string(name);
        auto hr = Dword(x.invoke(filter, 13, self(), text));
        x.task_free(text);
        if (failed(hr)) return hr;
        const auto m = std::make_shared<Member>();
        m->filter = Ptr::add(x, filter);
        m->name = std::move(name);
        members.push_back(m);
        ++version;
        if (clock) x.invoke(filter, 8, clock.get());
        return renamed ? s_duplicate_name : s_ok;
    }

    Dword remove(Context& x, Va filter) {
        const auto m = member(filter);
        if (!m) return e_not_found;
        for (const auto& pin : enumerate_pins(x, filter)) {
            const auto peer = connected_to(x, pin.get());
            if (!peer) continue;
            if (const auto hr = Dword(x.invoke(peer.get(), 5)); failed(hr)) return hr;
            if (const auto hr = Dword(x.invoke(pin.get(), 5)); failed(hr)) return hr;
        }
        if (const auto hr = Dword(x.invoke(filter, 13, 0, 0)); failed(hr)) return hr;
        x.invoke(filter, 8, 0);
        std::erase(members, m);
        ++version;
        return s_ok;
    }

    Va AddFilter(Context& x) {
        if (!x.arg(1)) return e_pointer;
        return add(x, x.arg(1), x.arg(2) ? x.text(x.arg(2), true).substr(0, 127) : u"");
    }
    Va RemoveFilter(Context& x) { return x.arg(1) ? remove(x, x.arg(1)) : e_pointer; }
    Va EnumFilters(Context& x);
    Va FindFilterByName(Context& x) {
        if (!x.arg(1) || !x.arg(2)) return e_pointer;
        const auto m = named(x.text(x.arg(1), true));
        x.put(2, m ? m->filter.get() : 0);
        if (!m) return e_not_found;
        x.add_ref(m->filter.get());
        return s_ok;
    }

    // ---- Connections ----

    // The output pins that get what comes in through a pin.
    static std::vector<Ptr> inside(Context& x, Va in) {
        Scratch count(x, 8);
        auto hr = Dword(x.invoke(in, 13, 0, count));
        if (failed(hr)) {
            std::vector<Ptr> out;
            const auto filter = pin_info(x, in).filter;
            if (!filter) return out;
            for (auto& p : enumerate_pins(x, filter.get())) if (is_output(x, p.get())) out.push_back(std::move(p));
            return out;
        }
        const auto n = std::min(x.memory.read<Dword>(count), 1024u);
        std::vector<Ptr> out;
        if (!n) return out;
        Scratch list(x, 8 * n);
        if (Dword(x.invoke(in, 13, list, count)) != s_ok) return out;
        for (const auto p : read_array<Va>(x.memory, list, std::min(n, x.memory.read<Dword>(count)))) out.push_back(Ptr::take(p));
        return out;
    }
    static bool reaches(Context& x, Va in, Va target, std::set<Va>& seen) {
        if (!seen.insert(in).second) return false;
        for (const auto& p : inside(x, in)) {
            if (p.get() == target) return true;
            const auto peer = connected_to(x, p.get());
            if (peer && reaches(x, peer.get(), target, seen)) return true;
        }
        return false;
    }
    Dword link(Context& x, Va out, Va in, Va type) {
        std::set<Va> seen;
        if (reaches(x, in, out, seen)) return e_circular;
        return Dword(x.invoke(out, 3, in, type));
    }

    Va ConnectDirect(Context& x) {
        if (!x.arg(1) || !x.arg(2)) return e_pointer;
        return link(x, x.arg(1), x.arg(2), x.arg(3));
    }
    Dword reconnect(Context& x, Va pin, Va type) {
        if (!pin) return e_pointer;
        if (state != State::stopped) return e_wrong_state;
        const auto peer = connected_to(x, pin);
        if (!peer) return e_not_connected;
        const auto out = is_output(x, pin) ? pin : peer.get(), in = out == pin ? peer.get() : pin;
        x.invoke(out, 5);
        x.invoke(in, 5);
        return Dword(x.invoke(out, 3, in, type));
    }
    Va Reconnect(Context& x) { return reconnect(x, x.arg(1), 0); }
    Va ReconnectEx(Context& x) { return reconnect(x, x.arg(1), x.arg(2)); }
    Va Disconnect(Context& x) { return x.arg(1) ? Dword(x.invoke(x.arg(1), 5)) : e_pointer; }

    // ---- Finding filters ----

    static std::vector<PinInfo> free_pins(Context& x, Va filter, bool outputs, std::vector<Ptr>& pins) {
        std::vector<PinInfo> out;
        for (auto& p : enumerate_pins(x, filter)) {
            auto info = pin_info(x, p.get());
            // Pins with such a name are for programs that look for them.
            if (info.output != outputs || info.name.starts_with(u'~') || connected_to(x, p.get())) continue;
            pins.push_back(std::move(p));
            out.push_back(std::move(info));
        }
        return out;
    }

    // Goes on from a filter whose input was just connected.
    Dword onwards(Context& x, Va filter, Va in, bool added, Search& s) {
        std::vector<Ptr> outputs;
        free_pins(x, filter, true, outputs);
        if (in) {
            for (const auto& o : outputs)
                if (!failed(connect(x, o.get(), in, s))) return outputs.size() > 1 ? s_partial_render : s_ok;
            return e_cannot_connect;
        }
        const auto all = enumerate_pins(x, filter);
        if (std::ranges::none_of(all, [&](const Ptr& p) { return is_output(x, p.get()); })) return added && s.existing ? e_cannot_render : s_ok;
        return render_all(x, outputs, s);
    }
    // Renders each pin and says how it went on the whole.
    Dword render_all(Context& x, const std::vector<Ptr>& pins, Search& s) {
        if (pins.empty()) return s_ok;
        unsigned done = 0;
        Dword result = s_ok, error = e_cannot_render;
        for (const auto& p : pins) {
            const auto hr = connect(x, p.get(), 0, s);
            if (failed(hr)) error = hr;
            else ++done;
            const auto say = failed(hr) ? hr == e_no_audio_hardware ? s_audio_not_rendered : s_partial_render : hr;
            if (say != s_ok) result = result == s_ok || result == say ? say : s_partial_render;
        }
        return done ? result : error;
    }
    Dword through(Context& x, Va out, Va filter, Va in, bool added, Search& s) {
        std::vector<Ptr> inputs;
        free_pins(x, filter, false, inputs);
        for (const auto& pin : inputs) {
            const auto hr = link(x, out, pin.get(), 0);
            if (failed(hr)) {
                s.no_audio |= hr == e_no_audio_hardware;
                continue;
            }
            s.connected = true;
            s.filters.push_back(filter);
            const auto rest = onwards(x, filter, in, added, s);
            s.filters.pop_back();
            if (!failed(rest)) return rest;
            x.invoke(out, 5);
            x.invoke(pin.get(), 5);
        }
        return e_cannot_connect;
    }
    // Connects to `in`, or to any renderers when that is zero.
    Dword connect(Context& x, Va out, Va in, Search& s) {
        if (in) {
            const auto hr = link(x, out, in, 0);
            if (!failed(hr) || hr == e_not_connected || hr == e_no_audio_hardware) return hr;
        }
        Wanted w;
        w.merit = merit_do_not_use + 1, w.input = true;
        {
            Scratch cell(x, 16);
            if (const auto hr = Dword(x.invoke(out, 12, cell)); failed(hr)) return hr;
            x.release(x.memory.read<Va>(cell));
        }
        for (const auto& f : formats_of(x, out)) w.input_types.push_back({f.major, f.sub});
        const auto from = pin_info(x, out).filter, to = in ? pin_info(x, in).filter : Ptr();
        for (const auto& m : newest_first()) {
            if (aborted) return e_abort;
            const auto filter = m->filter.get();
            if (filter == from.get() || filter == to.get() || has(s.filters, filter)) continue;
            if (const auto hr = through(x, out, filter, in, false, s); !failed(hr)) return hr;
        }
        constexpr std::size_t deepest = 8;
        if (s.classes.size() < deepest) for (const auto& found : find_filters(x, w)) {
            if (aborted) return e_abort;
            if (has(s.classes, found.id)) continue;
            const auto callback = site ? x.query(site.get(), iid_pin_flags_callback) : Ptr();
            if (callback && failed(Dword(x.invoke(callback.get(), 3, found.moniker.get())))) continue;
            const auto filter = create(x, [&](Context& c, Va type, Va cell) { return Dword(c.invoke(found.moniker.get(), 8, 0, 0, type, cell)); });
            if (!filter || (callback && failed(Dword(x.invoke(callback.get(), 4, filter.get()))))) continue;
            if (failed(add(x, filter.get(), found.name))) continue;
            s.classes.push_back(found.id);
            const auto hr = through(x, out, filter.get(), in, true, s);
            s.classes.pop_back();
            if (!failed(hr)) return hr;
            remove(x, filter.get());
        }
        return s.no_audio ? e_no_audio_hardware : in ? e_cannot_connect : e_cannot_render;
    }
    template<class F> Ptr create(Context& x, F&& make) {
        Ptr filter;
        const auto body = [&](Context& c) {
            Scratch cells(c, 32);
            c.memory.write(cells, iid_filter);
            if (!failed(make(c, cells, cells + 16))) filter = Ptr::take(c.memory.read<Va>(cells + 16));
        };
        if (own_thread) on_filter_thread(x, body);
        else body(x);
        return filter;
    }

    Dword sort_out(Context& x, Va& a, Va& b) { // which is the output
        if (!a || !b) return e_pointer;
        const bool first = is_output(x, a), second = is_output(x, b);
        if (first == second) return e_direction;
        if (second) std::swap(a, b);
        return s_ok;
    }
    Va Connect(Context& x) {
        auto out = x.arg(1), in = x.arg(2);
        const auto first = out;
        if (const auto hr = sort_out(x, out, in)) return hr;
        aborted = false;
        // The first pin is asked even when it is the input. Few let themselves be.
        if (first == in && !failed(Dword(x.invoke(in, 3, out, 0)))) return s_ok;
        Search s;
        return connect(x, out, in, s);
    }
    Dword render(Context& x, Va pin, bool existing) {
        if (!pin) return e_pointer;
        if (!is_output(x, pin)) return e_direction;
        if (connected_to(x, pin)) return e_already_connected;
        aborted = false;
        Search s{existing, {}, {}};
        return connect(x, pin, 0, s);
    }
    Va Render(Context& x) { return render(x, x.arg(1), false); }
    Va RenderEx(Context& x) { return x.u32(2) & ~1u ? e_invalid_arg : render(x, x.arg(1), x.u32(2) & 1); }

    Dword add_source(Context& x, const std::u16string& path, std::u16string name, Ptr& filter) {
        if (path.empty()) return e_not_found;
        Dword hr;
        const auto kind = file_kind(x, path, hr);
        if (!kind) return hr;
        const auto id = kind->source.value_or(class_async_reader);
        filter = create(x, [&](Context& c, Va type, Va cell) {
            Scratch cid(c, 16);
            c.memory.write(cid, id);
            return hr = Dword(c.system("ole32.dll", "CoCreateInstance", cid, 0, 1, type, cell));
        });
        if (!filter) return hr;
        const auto source = x.query(filter.get(), iid_file_source);
        if (!source) return e_no_interface;
        const auto text = x.task_string(path);
        hr = Dword(x.invoke(source.get(), 3, text, 0));
        x.task_free(text);
        if (!failed(hr)) hr = add(x, filter.get(), name.empty() ? path.substr(0, 127) : name);
        return hr;
    }
    Dword render_file(Context& x, const std::u16string& path) {
        Ptr filter;
        if (const auto hr = add_source(x, path, {}, filter); failed(hr)) return hr;
        aborted = false;
        std::vector<Ptr> outputs;
        free_pins(x, filter.get(), true, outputs);
        Search s;
        auto hr = outputs.empty() ? e_cannot_render : render_all(x, outputs, s);
        if (!failed(hr)) return hr;
        remove(x, filter.get());
        return hr == e_abort || hr == e_no_audio_hardware ? hr : s.connected ? e_cannot_render : e_unsupported_stream;
    }
    Va RenderFile(Context& x) { return x.arg(1) ? render_file(x, x.text(x.arg(1), true)) : e_pointer; }
    Va AddSourceFilter(Context& x) {
        if (!x.arg(1) || !x.arg(3)) return e_pointer;
        Ptr filter;
        const auto hr = add_source(x, x.text(x.arg(1), true), x.arg(2) ? x.text(x.arg(2), true) : u"", filter);
        if (failed(hr)) return hr;
        x.put(3, filter.detach());
        return s_ok; // even if the name was changed
    }
    Va AddSourceFilterForMoniker(Context& x) {
        if (!x.arg(1) || !x.arg(4)) return e_pointer;
        const auto moniker = x.arg(1), context = x.arg(2);
        Dword hr{};
        auto filter = create(x, [&](Context& c, Va type, Va cell) { return hr = Dword(c.invoke(moniker, 8, context, 0, type, cell)); });
        if (!filter) return hr;
        hr = add(x, filter.get(), x.arg(3) ? x.text(x.arg(3), true).substr(0, 127) : u"");
        if (!failed(hr)) x.put(4, filter.detach());
        return hr;
    }
    Va SetLogFile(Context&) { return s_ok; }
    Va Abort(Context&) { return aborted = true, s_ok; }
    Va ShouldOperationContinue(Context&) { return aborted ? s_false : s_ok; }

    // ---- The clock ----

    Dword set_clock(Context& x, Va to) {
        clock_chosen = true;
        const bool changed = clock.get() != to;
        clock = Ptr::add(x, to);
        Dword result = s_ok;
        for (const auto& m : newest_first())
            if (const auto hr = Dword(x.invoke(m->filter.get(), 8, to)); failed(hr) && hr != e_not_impl) result = hr;
        if (changed) post(x, {ec_clock_changed, 0, 0});
        return result;
    }
    Va SetDefaultSyncSource(Context& x) {
        for (const auto& m : downstream_first(x))
            if (const auto c = x.query(m->filter.get(), iid_clock)) return set_clock(x, c.get());
        Scratch cells(x, 48);
        x.memory.write(cells, class_system_clock);
        x.memory.write(cells + 16, iid_clock);
        if (const auto hr = Dword(x.system("ole32.dll", "CoCreateInstance", cells, 0, 1, cells + 16, cells + 32)); failed(hr)) return hr;
        const auto c = Ptr::take(x.memory.read<Va>(cells + 32));
        return set_clock(x, c.get());
    }
    Va SetSyncSource(Context& x) { return set_clock(x, x.arg(1)); }
    Va GetSyncSource(Context& x) {
        if (!x.put(1, clock.get())) return e_pointer;
        if (!clock) return s_false;
        x.add_ref(clock.get());
        return s_ok;
    }
    std::optional<Time> now(Context& x) {
        if (!clock) return {};
        const auto from = Ptr::add(x, clock.get());
        Scratch cell(x, 8);
        if (failed(Dword(x.invoke(from.get(), 3, cell)))) return {};
        return x.memory.read<Time>(cell);
    }

    // ---- States ----

    // How far the filters are with the state of the graph.
    Dword settled(Context& x, State wanted) {
        Dword result = s_ok;
        for (const auto& m : downstream_first(x)) {
            Scratch cell(x, 8);
            const auto hr = Dword(x.invoke(m->filter.get(), 7, 0, cell));
            const auto s = x.memory.read<State>(cell);
            if (failed(hr)) return hr;
            if (hr == s_cant_cue || result == s_cant_cue) result = s_cant_cue;
            else if (hr == s_intermediate) result = hr;
            else if (s != wanted) {
                if (wanted == State::paused || s != State::paused) return e_fail;
                result = s_intermediate;
            }
        }
        return result;
    }
    Dword wait_settled(Context& x, State wanted, Dword limit) {
        const auto begin = now_ms();
        for (;;) {
            if (!pending) if (const auto hr = settled(x, wanted); hr != s_intermediate) return hr;
            if (now_ms() - begin >= limit) return s_intermediate;
            x.sleep(5);
        }
    }
    Dword to_all(Context& x, unsigned slot, Va argument = 0) {
        Dword result = s_ok;
        for (const auto& m : downstream_first(x)) {
            const auto hr = Dword(x.invoke(m->filter.get(), slot, argument));
            if (failed(hr) && hr != e_not_impl) return hr;
            if (hr == s_false) result = s_false;
        }
        return result;
    }
    void cancel(Context& x) {
        if (const auto p = std::exchange(pending, nullptr)) {
            p->cancelled = true;
            x.close(p->thread);
        }
        wait_for_worker(x);
    }
    // Filters must not be started any more once they are told something else.
    void wait_for_worker(Context& x) {
        const auto a = acting;
        if (!a || a->worker == thread_id(x)) return;
        Scratch message(x, 48);
        while (acting == a) {
            // A filter that shows its window may need this thread to answer.
            x.user("PeekMessageW", message, 0, 0, 0, 0x400000); // PM_NOREMOVE | PM_QS_SENDMESSAGE
            if (acting == a) x.sleep(1);
        }
    }
    void leave_running(Context& x) {
        if (state == State::running && !pending) if (const auto t = now(x)) elapsed = std::max<Time>(0, *t - start);
    }
    Dword pause(Context& x) {
        cancel(x);
        leave_running(x);
        if (!clock_chosen) SetDefaultSyncSource(x);
        const auto from = std::exchange(state, State::paused);
        const auto hr = to_all(x, 5);
        if (failed(hr) && from == State::stopped) { // nobody streams then
            to_all(x, 4);
            state = State::stopped;
        }
        return hr;
    }
    // Between Stop and Run or a seek: who has to finish, and nobody has.
    void begin_counting(Context& x) {
        std::erase_if(events, [](const Event& e) { return e.code == ec_complete; });
        completed = false;
        finished_code = 0;
        x.reset_event(finished);
        if (notify_flags || events.empty()) x.reset_event(signal);
        for (const auto& m : downstream_first(x)) {
            m->done = false;
            const auto seeks = seeking_of(x, *m);
            if (const auto flags = x.query(m->filter.get(), iid_misc_flags)) {
                m->renderer = Dword(x.invoke(flags.get(), 3)) & 1; // AM_FILTER_MISC_FLAGS_IS_RENDERER
                continue;
            }
            const auto pins = enumerate_pins(x, m->filter.get());
            m->renderer = std::ranges::none_of(pins, [&](const Ptr& p) { return is_output(x, p.get()); })
                       && (seeks || x.query(m->filter.get(), iid_media_position));
        }
        counted = true;
    }
    Dword start_all(Context& x) {
        const auto t = now(x);
        start = t ? *t + lead - elapsed : lead;
        return to_all(x, 6, Va(start));
    }
    Dword run(Context& x) {
        if (state == State::running) return pending ? s_false : s_ok;
        Dword result = s_ok;
        if (state == State::stopped) if (result = pause(x); failed(result)) return result;
        begin_counting(x);
        state = State::running;
        if (settled(x, State::paused) != s_intermediate) return start_all(x);
        later(x, false);
        return s_false;
    }
    // Finishes a change of state when the filters are ready.
    void later(Context& x, bool stops) {
        const auto p = pending = std::make_shared<Pending>();
        p->stops = stops;
        // The graph waits for this in closing, so it is there.
        p->thread = x.spawn([this, p, keep = shared_from_this()](Context& c) {
            p->worker = thread_id(c);
            while (!p->cancelled && settled(c, State::paused) == s_intermediate) c.sleep(5);
            if (p->cancelled) return;
            pending.reset();
            acting = p;
            if (p->stops) stop_all(c);
            else start_all(c);
            acting.reset();
            c.close(p->thread);
        });
    }
    Dword stop_all(Context& x) {
        cancel(x);
        if (state == State::stopped) return s_ok;
        if (state == State::running) pause(x);
        state = State::stopped;
        elapsed = 0;
        completed = false;
        // One that fails is stopped too, and so are those before it.
        Dword result = s_ok;
        for (const auto& m : downstream_first(x))
            if (const auto hr = Dword(x.invoke(m->filter.get(), 4)); hr && hr != e_not_impl && !failed(result) && (failed(hr) || hr == s_false)) result = hr;
        return result;
    }

    Va ControlRun(Context& x) { return run(x); }
    Va ControlPause(Context& x) { return pause(x); }
    Va ControlStop(Context& x) { return stop_all(x); }
    Va StopWhenReady(Context& x) {
        if (state == State::stopped) return s_ok;
        if (const auto hr = pause(x); failed(hr)) return hr;
        if (settled(x, State::paused) != s_intermediate) return stop_all(x);
        later(x, true);
        return s_false;
    }
    Va GetState(Context& x) {
        if (!x.arg(2)) return e_pointer;
        x.put(2, Dword(state));
        const auto hr = wait_settled(x, state, x.u32(1));
        x.put(2, Dword(state));
        return hr;
    }
    Va FilterRun(Context& x) {
        const auto at = Time(x.arg(1));
        cancel(x);
        if (!clock_chosen) SetDefaultSyncSource(x);
        begin_counting(x);
        const auto t = now(x);
        start = at ? at : t ? *t + lead - elapsed : lead;
        state = State::running;
        return to_all(x, 6, Va(start));
    }
    Va GetClassID(Context& x) { return x.put(1, class_graph) ? s_ok : e_pointer; }

    Va ControlRenderFile(Context& x) { return RenderFile(x); }
    Va ControlAddSource(Context& x) {
        if (!x.arg(1) || !x.arg(2)) return e_pointer;
        Ptr filter;
        x.put(2, Va{});
        const auto hr = add_source(x, x.text(x.arg(1), true), {}, filter);
        return failed(hr) ? hr : e_not_impl; // IFilterInfo is for scripts
    }

    // ---- Events ----

    void post(Context& x, const Event& e) {
        if (notify_flags) return;
        events.push_back(e);
        x.set_event(signal);
        const auto [target, message, parameter] = window;
        if (target) x.user("PostMessageW", target, message, 0, parameter);
    }
    void finish(Context& x, Dword code) {
        finished_code = code;
        x.set_event(finished);
    }
    Va Notify(Context& x) {
        const Event e{x.u32(1), x.arg(2), x.arg(3)};
        const bool handled = !undisturbed.contains(e.code);
        switch (e.code) {
        case ec_complete: {
            if (state != State::running) return s_ok;
            if (!handled) {
                post(x, e);
                finish(x, e.code);
                return s_ok;
            }
            if (completed) return s_ok;
            if (e.second) {
                const auto m = member(e.second);
                if (m && !m->renderer) return s_ok;
                if (m) m->done = true;
            }
            const auto left = std::ranges::count_if(members, [](const auto& m) { return m->renderer && !m->done; });
            const auto all = std::ranges::count_if(members, [](const auto& m) { return m->renderer; });
            if (!all || left) return s_ok;
            completed = true;
            if (notify_flags) x.set_event(signal);
            post(x, {ec_complete, s_ok, 0});
            finish(x, ec_complete);
            return s_ok;
        }
        case ec_repaint:
            if (handled) return s_ok;
            break;
        case ec_user_abort: case ec_error_abort: finish(x, e.code); break;
        default: break;
        }
        post(x, e);
        return s_ok;
    }
    Va GetEventHandle(Context& x) { return x.put(1, signal) ? s_ok : e_pointer; }
    Va GetEvent(Context& x) {
        if (!x.arg(1) || !x.arg(2) || !x.arg(3)) return e_pointer;
        x.put(1, Dword{});
        x.put(2, Va{});
        x.put(3, Va{});
        if (events.empty() && !notify_flags) {
            x.reset_event(signal);
            if (x.u32(4)) x.wait(signal, x.u32(4));
        }
        if (events.empty()) return x.reset_event(signal), e_abort;
        const auto e = events.front();
        events.pop_front();
        if (events.empty()) x.reset_event(signal);
        x.put(1, e.code);
        x.put(2, e.first);
        x.put(3, e.second);
        return s_ok;
    }
    Va WaitForCompletion(Context& x) {
        if (!x.arg(2)) return e_pointer;
        x.put(2, Dword{});
        if (state != State::running) return e_wrong_state;
        if (!x.wait(finished, x.u32(1))) return e_abort;
        x.put(2, finished_code);
        return s_ok;
    }
    Va CancelDefaultHandling(Context& x) { return undisturbed.insert(x.u32(1)).second ? s_ok : s_false; }
    Va RestoreDefaultHandling(Context& x) { return undisturbed.erase(x.u32(1)) ? s_ok : s_false; }
    Va FreeEventParams(Context&) { return s_ok; }
    Va SetNotifyWindow(Context& x) { return window = {x.arg(1), x.u32(2), x.arg(3)}, s_ok; }
    Va SetNotifyFlags(Context& x) {
        if (x.u32(1) > 1) return e_invalid_arg;
        notify_flags = x.u32(1);
        events.clear();
        x.reset_event(signal);
        return s_ok;
    }
    Va GetNotifyFlags(Context& x) { return x.put(1, notify_flags) ? s_ok : e_pointer; }

    // ---- Seeking ----

    Va seeking_of(Context& x, Member& m) {
        if (!m.asked) {
            m.asked = true;
            auto s = x.query(m.filter.get(), iid_seeking);
            Scratch id(x, 16);
            x.memory.write(id, time_media);
            if (s && Dword(x.invoke(s.get(), 5, id)) == s_ok) m.seeking = std::move(s);
            else m.asked = bool(s);
        }
        return m.seeking.get();
    }
    std::vector<Ptr> seekers(Context& x) {
        std::vector<Ptr> out;
        for (const auto& m : newest_first()) if (const auto s = seeking_of(x, *m)) out.push_back(Ptr::add(x, s));
        return out;
    }
    // The one that knows the format in use, when that is not media time.
    Ptr translator(Context& x) {
        if (time_format == time_media) return {};
        Scratch id(x, 16);
        x.memory.write(id, time_format);
        for (auto& s : seekers(x)) if (Dword(x.invoke(s.get(), 8, id)) == s_ok) return std::move(s);
        return {};
    }
    Time translate(Context& x, Time value, bool to_media) {
        const auto by = translator(x);
        if (!by) return value;
        Scratch cells(x, 48);
        x.memory.write(cells, time_format);
        x.memory.write(cells + 16, time_media);
        return failed(Dword(x.invoke(by.get(), 13, cells + 32, cells + (to_media ? 16 : 0), value, cells + (to_media ? 0 : 16)))) ? value
                                                                                                                                  : x.memory.read<Time>(cells + 32);
    }

    // Calls a method of all that can seek. E_NOTIMPL counts as an answer only when it is the only one.
    template<class F> Dword each(Context& x, F&& call) {
        Dword result = e_not_impl;
        for (const auto& s : seekers(x)) {
            const auto hr = Dword(call(s.get()));
            if (hr == e_not_impl) continue;
            if (failed(hr)) return hr;
            result = s_ok;
        }
        return result;
    }
    Va GetCapabilities(Context& x) {
        if (!x.arg(1)) return e_pointer;
        x.put(1, common(x));
        return s_ok;
    }
    Dword common(Context& x) {
        const auto all = seekers(x);
        Dword caps = all.empty() ? 0 : ~0u;
        for (const auto& s : all) {
            Scratch cell(x, 8);
            if (!failed(Dword(x.invoke(s.get(), 3, cell)))) caps &= x.memory.read<Dword>(cell);
        }
        return caps;
    }
    Va CheckCapabilities(Context& x) {
        if (!x.arg(1)) return e_pointer;
        const auto wanted = x.memory.read<Dword>(x.arg(1)), both = wanted & common(x);
        x.put(1, both);
        return !both ? e_fail : both == wanted ? s_ok : s_false;
    }
    Va IsFormatSupported(Context& x) {
        const auto all = seekers(x);
        if (all.empty()) return e_not_impl;
        if (!x.arg(1)) return e_pointer;
        for (const auto& s : all) if (Dword(x.invoke(s.get(), 5, x.arg(1))) == s_ok) return s_ok;
        return s_false;
    }
    Va QueryPreferredFormat(Context& x) { return x.put(1, time_media) ? s_ok : e_pointer; }
    Va GetTimeFormat(Context& x) { return x.put(1, time_format) ? s_ok : e_pointer; }
    Va IsUsingTimeFormat(Context& x) {
        if (!x.arg(1)) return e_pointer;
        return x.id(1) == time_format ? s_ok : s_false;
    }
    Va SetTimeFormat(Context& x) {
        if (!x.arg(1)) return e_pointer;
        const auto wanted = x.id(1) == null_guid ? time_media : x.id(1);
        if (state != State::stopped && wanted != time_format) return e_wrong_state;
        const auto all = seekers(x);
        const auto who = wanted == time_media ? all.end() : std::ranges::find_if(all, [&](const Ptr& s) { return Dword(x.invoke(s.get(), 5, x.arg(1))) == s_ok; });
        if (wanted != time_media && who == all.end()) return all.empty() ? e_not_impl : e_fail;
        Scratch id(x, 16);
        x.memory.write(id, time_media);
        for (auto i = all.begin(); i != all.end(); ++i) x.invoke(i->get(), 9, i == who ? x.arg(1) : Va{id});
        time_format = wanted;
        return s_ok;
    }
    Va longest(Context& x, unsigned slot) {
        if (!x.arg(1)) return e_pointer;
        const auto t = greatest(x, slot);
        if (t.second == s_ok) x.put(1, translate(x, t.first, false));
        return t.second;
    }
    std::pair<Time, Dword> greatest(Context& x, unsigned slot) {
        Time out{};
        const auto by = translator(x);
        const auto hr = each(x, [&](Va s) {
            Scratch cell(x, 8);
            const auto r = Dword(x.invoke(s, slot, cell));
            auto t = x.memory.read<Time>(cell);
            if (!failed(r)) {
                if (s == by.get()) t = translate(x, t, true);
                out = std::max(out, t);
            }
            return r;
        });
        return {out, hr};
    }
    Va GetDuration(Context& x) { return longest(x, 10); }
    Time stop_position(Context& x) {
        if (const auto [t, hr] = greatest(x, 11); hr == s_ok) stop = t;
        return stop;
    }
    Va GetStopPosition(Context& x) {
        if (!x.arg(1)) return e_pointer;
        const auto [t, hr] = greatest(x, 11);
        if (hr != s_ok) return hr;
        stop = t;
        x.put(1, translate(x, t, false));
        return s_ok;
    }
    Time position(Context& x) {
        if (completed) return stop_position(x);
        if (state != State::running || pending) return current + Time(double(elapsed) * rate);
        const auto t = now(x);
        return t ? current + Time(double(std::max(elapsed, *t - start)) * rate) : 0;
    }
    Va GetCurrentPosition(Context& x) {
        if (!x.arg(1)) return e_pointer;
        x.put(1, translate(x, position(x), false));
        return s_ok;
    }
    Va GetPositions(Context& x) {
        if (state == State::running && !pending && !completed && !clock) { // nothing is known, not even the end
            x.put(1, Time{});
            x.put(2, Time{});
            return s_ok;
        }
        if (x.arg(2)) {
            const auto [t, hr] = greatest(x, 11);
            if (hr != s_ok) return hr;
            stop = t;
            x.put(2, translate(x, t, false));
        }
        if (x.arg(1)) x.put(1, translate(x, position(x), false));
        return s_ok;
    }
    Va ConvertTimeFormat(Context& x) {
        if (!x.arg(1)) return e_pointer;
        const auto to = x.arg(2) ? x.id(2) : time_format, from = x.arg(4) ? x.id(4) : time_format;
        if (to == from) return x.put(1, x.arg(3)), s_ok;
        if (to == null_guid || from == null_guid) return e_not_impl;
        Scratch cells(x, 48);
        x.memory.write(cells, to);
        x.memory.write(cells + 16, from);
        for (const auto& s : seekers(x)) {
            if (Dword(x.invoke(s.get(), 13, cells + 32, cells, x.arg(3), cells + 16)) != s_ok) continue;
            x.put(1, x.memory.read<Time>(cells + 32));
            return s_ok;
        }
        return e_not_impl;
    }
    // Runs `change` with no filter running.
    template<class F> Dword while_paused(Context& x, F&& change) {
        const bool was_running = state == State::running && !pending;
        if (was_running) if (const auto hr = pause(x); failed(hr)) return hr;
        const auto hr = Dword(change());
        if (was_running) {
            const auto left = run(x);
            if (!failed(hr) && failed(left)) return left;
        }
        return hr;
    }
    Va SetPositions(Context& x) {
        const auto how = x.u32(2), how_stop = x.u32(4);
        const auto at = x.arg(1), end = x.arg(3);
        if ((how & position_mask && !at) || (how_stop & position_mask && !end)) return e_pointer;
        auto wanted = at ? x.memory.read<Time>(at) : 0;
        auto wanted_stop = end ? x.memory.read<Time>(end) : 0;
        // Relative to where the program sees the graph, not to where the last seek went.
        if ((how & position_mask) == position_relative) wanted += translate(x, position(x), false);
        const auto flags = (how & position_mask) == position_relative ? (how & ~position_mask) | position_absolute : how;
        const auto by = translator(x);
        Time reached = current;
        const auto hr = while_paused(x, [&] {
            return each(x, [&](Va s) {
                Scratch cells(x, 16);
                const bool plain = by && s != by.get();
                x.memory.write(cells, std::array<Time, 2>{plain ? translate(x, wanted, true) : wanted, plain ? translate(x, wanted_stop, true) : wanted_stop});
                const auto r = Dword(x.invoke(s, 14, cells, flags, cells + 8, how_stop));
                if (failed(r)) return r;
                const auto got = x.memory.read<std::array<Time, 2>>(cells);
                const bool moved = how & position_mask;
                if (how & position_return_time) wanted = got[0];
                if (how_stop & position_return_time) wanted_stop = got[1];
                if (moved) reached = by && !plain ? translate(x, got[0], true) : got[0];
                return r;
            });
        });
        if (failed(hr)) return hr;
        if (how & position_mask) {
            current = reached;
            // Unless it runs again, in which case the clock said when.
            if (state == State::running && !pending) start += elapsed;
            elapsed = 0;
            completed = false;
        }
        if (how & position_return_time && at) x.memory.write(at, wanted);
        if (how_stop & position_return_time && end) x.memory.write(end, wanted_stop);
        return s_ok;
    }
    Va GetAvailable(Context& x) {
        for (const auto& s : seekers(x)) if (const auto hr = Dword(x.invoke(s.get(), 16, x.arg(1), x.arg(2))); hr != e_not_impl) return hr;
        return e_not_impl;
    }
    using Positioned::SetRate;
    Va SeekingSetRate(Context& x) {
        const auto wanted = x.call.fp<double>(1);
        if (wanted == rate) return s_ok;
        if (!wanted) return e_invalid_arg;
        const auto before = position(x);
        const auto hr = while_paused(x, [&] {
            return each(x, [&](Va s) { return x.invoke_fp(s, 17, {std::bit_cast<Va>(wanted)}, {{0, 8}, 0}); });
        });
        if (failed(hr)) return hr;
        rate = wanted;
        // Samples keep their place in the stream, at the new rate.
        if (!completed) current = before - Time(double(elapsed) * rate);
        return s_ok;
    }
    Va SeekingGetRate(Context& x) { return x.put(1, rate) ? s_ok : e_pointer; }
    Va GetPreroll(Context& x) { return longest(x, 19); }

    // ---- What filters offer through the graph ----

    template<int Kind, unsigned Slot> Va pass(Context& x) {
        constexpr Guid ids[] = {iid_basic_audio, iid_basic_video, iid_video_window};
        for (const auto& m : newest_first())
            if (const auto to = x.query(m->filter.get(), ids[Kind])) return Dword(x.invoke(to.get(), Slot, x.arg(1), x.arg(2), x.arg(3), x.arg(4)));
        return Kind ? e_no_interface : e_not_impl;
    }
    // Renderers leave this to the graph, which makes a window without a frame as large as the screen.
    struct Window { Va style{}, owner{}; std::array<Long, 4> place{}; };
    std::optional<Window> before_full_screen;
    Ptr video_window(Context& x) {
        for (const auto& m : newest_first()) if (auto w = x.query(m->filter.get(), iid_video_window)) return w;
        return {};
    }
    Va FullScreenMode(Context& x) {
        if (!video_window(x)) return e_no_interface;
        return x.put(1, before_full_screen ? ~0u : 0u) ? s_ok : e_pointer;
    }
    Va SetFullScreenMode(Context& x) {
        const auto w = video_window(x);
        if (!w) return e_no_interface;
        const bool wanted = x.u32(1);
        if (wanted == before_full_screen.has_value()) return s_false;
        enum : unsigned { put_style = 9, get_style, put_visible = 19, put_owner = 29, get_owner, set_foreground = 37, set_position = 39, get_position };
        const auto move = [&](const std::array<Long, 4>& p) { return Dword(x.invoke(w.get(), set_position, p[0], p[1], p[2], p[3])); };
        if (wanted) {
            Window now;
            Scratch cells(x, 32);
            x.memory.write(cells, std::array<Va, 4>{});
            if (const auto hr = Dword(x.invoke(w.get(), get_style, cells)); failed(hr)) return hr;
            if (const auto hr = Dword(x.invoke(w.get(), get_owner, cells + 8)); failed(hr)) return hr;
            if (const auto hr = Dword(x.invoke(w.get(), get_position, cells + 16, cells + 20, cells + 24, cells + 28)); failed(hr)) return hr;
            now.style = x.memory.read<Dword>(cells), now.owner = x.memory.read<Va>(cells + 8);
            now.place = x.memory.read<std::array<Long, 4>>(cells + 16);
            before_full_screen = now;
            x.invoke(w.get(), put_owner, 0);
            x.invoke(w.get(), put_style, (now.style & ~0x40cf0000u) | 0x80000000u); // a popup without frame or caption
            const auto hr = move({0, 0, Long(x.user("GetSystemMetrics", 0)), Long(x.user("GetSystemMetrics", 1))});
            x.invoke(w.get(), put_visible, ~0u);
            x.invoke(w.get(), set_foreground, ~0u);
            return hr;
        }
        const auto then = *std::exchange(before_full_screen, std::nullopt);
        x.invoke(w.get(), put_style, then.style);
        x.invoke(w.get(), put_owner, then.owner);
        return move(then.place);
    }
    Va GetPreferredAspectRatio(Context& x) {
        constexpr Guid id = guid(0x329bb360, 0xf6ea, 0x11d1, {0x90, 0x38, 0x00, 0xa0, 0xc9, 0x69, 0x72, 0x98});
        for (const auto& m : newest_first())
            if (const auto to = x.query(m->filter.get(), id)) return Dword(x.invoke(to.get(), 39, x.arg(1), x.arg(2)));
        return e_no_interface;
    }

    Ptr stepper(Context& x) {
        for (const auto& m : newest_first()) if (auto s = x.query(m->filter.get(), iid_frame_step)) return s;
        return {};
    }
    Va Step(Context& x) {
        const auto s = stepper(x);
        return s ? Dword(x.invoke(s.get(), 3, x.arg(1), x.arg(2))) : e_no_frame_step;
    }
    Va CanStep(Context& x) {
        const auto s = stepper(x);
        return s ? Dword(x.invoke(s.get(), 4, x.arg(1), x.arg(2))) : e_no_frame_step;
    }
    Va CancelStep(Context& x) {
        const auto s = stepper(x);
        return s ? Dword(x.invoke(s.get(), 5)) : e_no_frame_step;
    }

    Va QueryVersion(Context& x) { return x.put(1, version) ? s_ok : e_pointer; }
    Va GetStartTime(Context& x) {
        if (!x.arg(1)) return e_pointer;
        if (state != State::running || pending) return e_wrong_state;
        x.put(1, start);
        return s_ok;
    }
    Va SetSite(Context& x) { return site = Ptr::add(x, x.arg(1)), s_ok; }
    Va GetSite(Context& x) {
        if (!x.arg(2)) return e_pointer;
        x.put(2, Va{});
        return site ? Dword(x.invoke(site.get(), 0, x.arg(1), x.arg(2))) : e_fail;
    }

    void closing(Context& x) override {
        if (const auto p = std::exchange(pending, nullptr)) {
            p->cancelled = true;
            x.wait(p->thread, infinite);
            x.close(p->thread);
        }
        wait_for_worker(x);
        window = {};
        if (state != State::stopped) {
            state = State::stopped;
            to_all(x, 4);
        }
        for (const auto& m : newest_first()) {
            for (const auto& pin : enumerate_pins(x, m->filter.get())) {
                const auto peer = connected_to(x, pin.get());
                if (!peer) continue;
                x.invoke(peer.get(), 5);
                x.invoke(pin.get(), 5);
            }
        }
        for (const auto& m : newest_first()) {
            x.invoke(m->filter.get(), 13, 0, 0);
            x.invoke(m->filter.get(), 8, 0);
        }
        members.clear();
        clock.reset(), site.reset();
        if (mapper) x.core.release(x, *std::exchange(mapper, nullptr));
        x.close(std::exchange(signal, 0));
        x.close(std::exchange(finished, 0));
    }
};

struct EnumFilters : Object {
    std::shared_ptr<Graph> graph;
    Ptr held;
    Members list;
    unsigned version{};
    std::size_t at{};
    std::vector<const Interface*> interfaces() const override;
    void refresh() { list = graph->newest_first(), version = graph->version; }
    void closing(Context&) override { list.clear(), held.reset(), graph.reset(); }

    Va Next(Context& x) {
        if (!x.arg(2)) return e_pointer;
        const auto wanted = x.u32(1);
        if (wanted != 1 && !x.arg(3)) return e_invalid_arg;
        if (version != graph->version) return e_out_of_sync;
        Dword count = 0;
        for (; count < wanted && at < list.size(); ++count, ++at) {
            const auto f = list[at]->filter.get();
            x.add_ref(f);
            x.memory.write(x.arg(2) + 8 * count, f);
        }
        x.put(3, count);
        return count == wanted ? s_ok : s_false;
    }
    Va Skip(Context& x) {
        if (version != graph->version) return e_out_of_sync;
        if (at == list.size()) return e_invalid_arg;
        const auto left = list.size() - at;
        at += std::min<std::size_t>(left, x.u32(1));
        return x.u32(1) <= left ? s_ok : s_false;
    }
    Va Reset(Context&) { return refresh(), at = 0, s_ok; }
    Va Clone(Context& x);
};
constexpr Method enum_filters_methods[] = {MEDIA_METHOD(EnumFilters, Next), MEDIA_METHOD(EnumFilters, Skip), MEDIA_METHOD(EnumFilters, Reset),
                                           MEDIA_METHOD(EnumFilters, Clone)};
constexpr Interface enum_filters_type{"IEnumFilters", iid_enum_filters, nullptr, enum_filters_methods};
std::vector<const Interface*> EnumFilters::interfaces() const { return {&enum_filters_type}; }
Va EnumFilters::Clone(Context& x) {
    if (!x.arg(1)) return e_pointer;
    const auto copy = x.core.make<EnumFilters>();
    copy->graph = graph;
    copy->held = Ptr::add(x, held.get());
    copy->list = list;
    copy->version = version;
    copy->at = at;
    return x.give(x.arg(1), copy, enum_filters_type);
}
Va Graph::EnumFilters(Context& x) {
    if (!x.arg(1)) return e_pointer;
    const auto e = x.core.make<ds::EnumFilters>();
    e->graph = std::static_pointer_cast<Graph>(shared_from_this());
    e->held = Ptr::add(x, self());
    e->refresh();
    return x.give(x.arg(1), e, enum_filters_type);
}

// ---- Interfaces --------------------------------------------------------

constexpr Method filter_graph_methods[] = {MEDIA_METHOD(Graph, AddFilter), MEDIA_METHOD(Graph, RemoveFilter), MEDIA_METHOD(Graph, EnumFilters),
                                           MEDIA_METHOD(Graph, FindFilterByName), MEDIA_METHOD(Graph, ConnectDirect), MEDIA_METHOD(Graph, Reconnect),
                                           MEDIA_METHOD(Graph, Disconnect), MEDIA_METHOD(Graph, SetDefaultSyncSource)};
constexpr Interface filter_graph_type{"IFilterGraph", iid_graph, nullptr, filter_graph_methods};
constexpr Method builder_methods[] = {MEDIA_METHOD(Graph, Connect), MEDIA_METHOD(Graph, Render), MEDIA_METHOD(Graph, RenderFile),
                                      MEDIA_METHOD(Graph, AddSourceFilter), MEDIA_METHOD(Graph, SetLogFile), MEDIA_METHOD(Graph, Abort),
                                      MEDIA_METHOD(Graph, ShouldOperationContinue)};
constexpr Interface builder_type{"IGraphBuilder", old_guid(0x56a868a9), &filter_graph_type, builder_methods};
constexpr Method graph2_methods[] = {MEDIA_METHOD(Graph, AddSourceFilterForMoniker), MEDIA_METHOD(Graph, ReconnectEx), MEDIA_METHOD(Graph, RenderEx)};
constexpr Interface graph_type{"IFilterGraph2", guid(0x36b73882, 0xc2c8, 0x11cf, {0x8b, 0x46, 0x00, 0x80, 0x5f, 0x6c, 0xef, 0x60}), &builder_type, graph2_methods};

constexpr Method control_methods[] = {{"Run", bound<Graph, &Graph::ControlRun>}, {"Pause", bound<Graph, &Graph::ControlPause>},
                                      {"Stop", bound<Graph, &Graph::ControlStop>}, MEDIA_METHOD(Graph, GetState),
                                      {"RenderFile", bound<Graph, &Graph::ControlRenderFile>}, {"AddSourceFilter", bound<Graph, &Graph::ControlAddSource>},
                                      MEDIA_MISSING(get_FilterCollection), MEDIA_MISSING(get_RegFilterCollection), MEDIA_METHOD(Graph, StopWhenReady)};
constexpr Interface media_control_type{"IMediaControl", old_guid(0x56a868b1), &dispatch_type, control_methods};

constexpr Method event_methods[] = {MEDIA_METHOD(Graph, GetEventHandle), MEDIA_METHOD(Graph, GetEvent), MEDIA_METHOD(Graph, WaitForCompletion),
                                    MEDIA_METHOD(Graph, CancelDefaultHandling), MEDIA_METHOD(Graph, RestoreDefaultHandling), MEDIA_METHOD(Graph, FreeEventParams)};
constexpr Interface plain_event_type{"IMediaEvent", old_guid(0x56a868b6), &dispatch_type, event_methods};
constexpr Method event_ex_methods[] = {MEDIA_METHOD(Graph, SetNotifyWindow), MEDIA_METHOD(Graph, SetNotifyFlags), MEDIA_METHOD(Graph, GetNotifyFlags)};
constexpr Interface media_event_type{"IMediaEventEx", old_guid(0x56a868c0), &plain_event_type, event_ex_methods};
constexpr Method sink_methods[] = {MEDIA_METHOD(Graph, Notify)};
constexpr Interface event_sink_type{"IMediaEventSink", iid_event_sink, nullptr, sink_methods};

constexpr Method graph_persist_methods[] = {MEDIA_METHOD(Graph, GetClassID)};
constexpr Interface graph_persist_type{"GraphPersist", iid_persist, nullptr, graph_persist_methods};
constexpr Method graph_filter_methods[] = {{"Stop", bound<Graph, &Graph::ControlStop>}, {"Pause", bound<Graph, &Graph::ControlPause>},
                                           {"Run", bound<Graph, &Graph::FilterRun>}, MEDIA_METHOD(Graph, GetState), MEDIA_METHOD(Graph, SetSyncSource),
                                           MEDIA_METHOD(Graph, GetSyncSource)};
constexpr Interface graph_media_filter_type{"GraphMediaFilter", iid_media_filter, &graph_persist_type, graph_filter_methods};

struct GraphSeeking { // the names IMediaPosition has too
    static constexpr Method methods[] = {
        MEDIA_METHOD(Graph, GetCapabilities), MEDIA_METHOD(Graph, CheckCapabilities), MEDIA_METHOD(Graph, IsFormatSupported),
        MEDIA_METHOD(Graph, QueryPreferredFormat), MEDIA_METHOD(Graph, GetTimeFormat), MEDIA_METHOD(Graph, IsUsingTimeFormat), MEDIA_METHOD(Graph, SetTimeFormat),
        MEDIA_METHOD(Graph, GetDuration), MEDIA_METHOD(Graph, GetStopPosition), MEDIA_METHOD(Graph, GetCurrentPosition), MEDIA_METHOD(Graph, ConvertTimeFormat),
        MEDIA_METHOD(Graph, SetPositions), MEDIA_METHOD(Graph, GetPositions), MEDIA_METHOD(Graph, GetAvailable), {"SetRate", bound<Graph, &Graph::SeekingSetRate>},
        {"GetRate", bound<Graph, &Graph::SeekingGetRate>}, MEDIA_METHOD(Graph, GetPreroll)};
};
constexpr Interface graph_seeking_type{"GraphMediaSeeking", iid_seeking, nullptr, GraphSeeking::methods};

#define PASS(kind, slot, name) Method{#name, &bound<Graph, &Graph::pass<kind, slot>>}
constexpr Method audio_methods[] = {PASS(0, 7, put_Volume), PASS(0, 8, get_Volume), PASS(0, 9, put_Balance), PASS(0, 10, get_Balance)};
constexpr Interface basic_audio_type{"GraphBasicAudio", iid_basic_audio, &dispatch_type, audio_methods};
constexpr Method video_methods[] = {
    PASS(1, 7, get_AvgTimePerFrame), PASS(1, 8, get_BitRate), PASS(1, 9, get_BitErrorRate), PASS(1, 10, get_VideoWidth), PASS(1, 11, get_VideoHeight),
    PASS(1, 12, put_SourceLeft), PASS(1, 13, get_SourceLeft), PASS(1, 14, put_SourceWidth), PASS(1, 15, get_SourceWidth), PASS(1, 16, put_SourceTop),
    PASS(1, 17, get_SourceTop), PASS(1, 18, put_SourceHeight), PASS(1, 19, get_SourceHeight), PASS(1, 20, put_DestinationLeft), PASS(1, 21, get_DestinationLeft),
    PASS(1, 22, put_DestinationWidth), PASS(1, 23, get_DestinationWidth), PASS(1, 24, put_DestinationTop), PASS(1, 25, get_DestinationTop),
    PASS(1, 26, put_DestinationHeight), PASS(1, 27, get_DestinationHeight), PASS(1, 28, SetSourcePosition), PASS(1, 29, GetSourcePosition),
    PASS(1, 30, SetDefaultSourcePosition), PASS(1, 31, SetDestinationPosition), PASS(1, 32, GetDestinationPosition), PASS(1, 33, SetDefaultDestinationPosition),
    PASS(1, 34, GetVideoSize), PASS(1, 35, GetVideoPaletteEntries), PASS(1, 36, GetCurrentImage), PASS(1, 37, IsUsingDefaultSource),
    PASS(1, 38, IsUsingDefaultDestination)};
constexpr Interface plain_video_type{"GraphBasicVideo", iid_basic_video, &dispatch_type, video_methods};
constexpr Method video2_methods[] = {MEDIA_METHOD(Graph, GetPreferredAspectRatio)};
constexpr Interface basic_video_type{"GraphBasicVideo2", guid(0x329bb360, 0xf6ea, 0x11d1, {0x90, 0x38, 0x00, 0xa0, 0xc9, 0x69, 0x72, 0x98}), &plain_video_type,
                                     video2_methods};
constexpr Method window_methods[] = {
    PASS(2, 7, put_Caption), PASS(2, 8, get_Caption), PASS(2, 9, put_WindowStyle), PASS(2, 10, get_WindowStyle), PASS(2, 11, put_WindowStyleEx),
    PASS(2, 12, get_WindowStyleEx), PASS(2, 13, put_AutoShow), PASS(2, 14, get_AutoShow), PASS(2, 15, put_WindowState), PASS(2, 16, get_WindowState),
    PASS(2, 17, put_BackgroundPalette), PASS(2, 18, get_BackgroundPalette), PASS(2, 19, put_Visible), PASS(2, 20, get_Visible), PASS(2, 21, put_Left),
    PASS(2, 22, get_Left), PASS(2, 23, put_Width), PASS(2, 24, get_Width), PASS(2, 25, put_Top), PASS(2, 26, get_Top), PASS(2, 27, put_Height),
    PASS(2, 28, get_Height), PASS(2, 29, put_Owner), PASS(2, 30, get_Owner), PASS(2, 31, put_MessageDrain), PASS(2, 32, get_MessageDrain),
    PASS(2, 33, get_BorderColor), PASS(2, 34, put_BorderColor), {"get_FullScreenMode", bound<Graph, &Graph::FullScreenMode>}, {"put_FullScreenMode", bound<Graph, &Graph::SetFullScreenMode>}, PASS(2, 37, SetWindowForeground),
    PASS(2, 38, NotifyOwnerMessage), PASS(2, 39, SetWindowPosition), PASS(2, 40, GetWindowPosition), PASS(2, 41, GetMinIdealImageSize),
    PASS(2, 42, GetMaxIdealImageSize), PASS(2, 43, GetRestorePosition), PASS(2, 44, HideCursor), PASS(2, 45, IsCursorHidden)};
constexpr Interface video_window_type{"GraphVideoWindow", iid_video_window, &dispatch_type, window_methods};
#undef PASS

constexpr Method config_methods[] = {{"Reconnect", nullptr}, MEDIA_MISSING(Reconfigure), MEDIA_MISSING(AddFilterToCache), MEDIA_MISSING(EnumCacheFilter),
                                     MEDIA_MISSING(RemoveFilterFromCache), MEDIA_METHOD(Graph, GetStartTime), MEDIA_MISSING(PushThroughData),
                                     MEDIA_MISSING(SetFilterFlags), MEDIA_MISSING(GetFilterFlags), MEDIA_MISSING(RemoveFilterEx)};
constexpr Interface graph_config_type{"IGraphConfig", guid(0x03a1eb8e, 0x32bf, 0x4245, {0x85, 0x02, 0x11, 0x4d, 0x08, 0xa9, 0xcb, 0x88}), nullptr, config_methods};
constexpr Method version_methods[] = {MEDIA_METHOD(Graph, QueryVersion)};
constexpr Interface graph_version_type{"IGraphVersion", old_guid(0x56a868ab), nullptr, version_methods};
constexpr Method step_methods[] = {MEDIA_METHOD(Graph, Step), MEDIA_METHOD(Graph, CanStep), MEDIA_METHOD(Graph, CancelStep)};
constexpr Interface frame_step_type{"GraphFrameStep", iid_frame_step, nullptr, step_methods};
constexpr Method site_methods[] = {MEDIA_METHOD(Graph, SetSite), MEDIA_METHOD(Graph, GetSite)};
constexpr Interface site_type{"GraphSite", guid(0xfc4801a3, 0x2ba9, 0x11cf, {0xa2, 0x29, 0x00, 0xaa, 0x00, 0x3d, 0x73, 0x52}), nullptr, site_methods};

std::shared_ptr<Object> make_graph(Context& x, bool own_thread) {
    const auto graph = x.core.make<Graph>();
    graph->own_thread = own_thread;
    graph->signal = x.make_event(true);
    graph->finished = x.make_event(true);
    return graph;
}

} // namespace

std::span<const Class> ds_graph_classes() {
    static constexpr auto threaded = [](Context& x) { return make_graph(x, true); };
    static constexpr Class classes[] = {{class_graph, threaded}, {class_graph_private_thread, threaded},
                                        {class_graph_no_thread, [](Context& x) { return make_graph(x, false); }}};
    return classes;
}

} // namespace transmute::win64::media::ds
