#include "win64/media/am.hpp"
#include "win64/media/registry.hpp"

#include <algorithm>

// MediaStreamFilter, which ends a graph in the streams of a program.
namespace transmute::win64::media::am {
namespace {

constexpr Dword already_initialized = hresult(1247);

Ptr pin_of(Context& x, Va stream) { return x.query(stream, iid_pin); }

extern const Interface enum_type;

// The pins there were when it was made.
struct EnumStreamPins : Object {
    std::vector<Ptr> pins;
    std::size_t at{};
    std::vector<const Interface*> interfaces() const override { return {&enum_type}; }

    Va Next(Context& x) {
        const auto count = x.u32(1);
        if (!x.arg(2) || (!x.arg(3) && count != 1)) return e_pointer;
        Dword n = 0;
        for (; n < count && at < pins.size(); ++n, ++at) {
            x.memory.write(x.arg(2) + 8 * n, pins[at].get());
            x.add_ref(pins[at].get());
        }
        x.put(3, n);
        return n == count ? s_ok : s_false;
    }
    Va Skip(Context& x) {
        at = std::min<std::size_t>(at + x.u32(1), pins.size());
        return at == pins.size() ? s_false : s_ok;
    }
    Va Reset(Context&) { return at = 0, s_ok; }
    Va Clone(Context& x) {
        if (!x.arg(1)) return e_pointer;
        const auto copy = x.core.make<EnumStreamPins>();
        for (const auto& p : pins) copy->pins.push_back(Ptr::add(x, p.get()));
        copy->at = at;
        return x.give(x.arg(1), copy, enum_type);
    }
};
constexpr Method enum_methods[] = {MEDIA_METHOD(EnumStreamPins, Next), MEDIA_METHOD(EnumStreamPins, Skip), MEDIA_METHOD(EnumStreamPins, Reset),
                                   MEDIA_METHOD(EnumStreamPins, Clone)};
constexpr Interface enum_type{"StreamFilterEnumPins", iid_enum_pins, nullptr, enum_methods};

// Runs `body` with each stream, which may be released meanwhile.
template<class F> void each(Context& x, const std::vector<Ptr>& streams, F body) {
    std::vector<Ptr> all;
    for (const auto& s : streams) all.push_back(Ptr::add(x, s.get()));
    for (const auto& s : all) if (!body(s.get())) return;
}

} // namespace

// ---- Pins --------------------------------------------------------------

Va StreamFilter::EnumPins(Context& x) {
    if (!x.arg(1)) return e_pointer;
    const auto list = x.core.make<EnumStreamPins>();
    each(x, streams, [&](Va s) {
        if (auto pin = pin_of(x, s)) list->pins.push_back(std::move(pin));
        return true;
    });
    return x.give(x.arg(1), list, enum_type);
}

Va StreamFilter::FindPin(Context& x) {
    if (!x.arg(1) || !x.arg(2)) return e_pointer;
    x.put(2, Va{});
    const auto wanted = x.text(x.arg(1), true);
    Va result = e_not_found;
    each(x, streams, [&](Va s) {
        auto pin = pin_of(x, s);
        Scratch cell(x, 8);
        if (!pin || failed(Dword(x.invoke(pin.get(), 10, cell)))) return true;
        const auto id = x.memory.read<Va>(cell);
        const bool found = x.text(id, true) == wanted;
        x.task_free(id);
        if (!found) return true;
        x.put(2, pin.detach());
        result = s_ok;
        return false;
    });
    return result;
}

Va StreamFilter::JoinFilterGraph(Context& x) {
    const auto hr = Filter::JoinFilterGraph(x);
    each(x, streams, [&](Va s) { return x.invoke(s, 13, graph), true; });
    return hr;
}

// ---- Streams -----------------------------------------------------------

Va StreamFilter::AddMediaStream(Context& x) {
    const auto stream = x.arg(1);
    if (!stream) return e_pointer;
    streams.push_back(Ptr::add(x, stream));
    if (const auto hr = Dword(x.invoke(stream, 12, pointer(stream_filter_type))); failed(hr)) return hr;
    return Dword(x.invoke(stream, 13, graph));
}

Va StreamFilter::GetMediaStream(Context& x) {
    if (!x.arg(2)) return e_pointer;
    x.put(2, Va{});
    if (!x.arg(1)) return e_no_stream;
    const auto wanted = x.id(1);
    Va result = e_no_stream;
    each(x, streams, [&](Va s) {
        Scratch id(x, 16);
        if (failed(Dword(x.invoke(s, 4, id, 0))) || x.memory.read<Guid>(id) != wanted) return true;
        x.put(2, s);
        x.add_ref(s);
        result = s_ok;
        return false;
    });
    return result;
}

Va StreamFilter::EnumMediaStreams(Context& x) {
    const auto n = x.i32(1);
    if (n < 0 || std::size_t(n) >= streams.size()) return s_false;
    const auto s = streams[std::size_t(n)].get();
    if (!x.put(2, s)) return e_pointer;
    x.add_ref(s);
    return s_ok;
}

void StreamFilter::tell_streams(Context& x, State s) {
    each(x, streams, [&](Va stream) { return x.invoke(stream, 10, Dword(s)), true; });
}

// ---- Seeking -----------------------------------------------------------

Va StreamFilter::SupportSeeking(Context& x) {
    if (seekable) return already_initialized;
    Va result = e_no_interface;
    each(x, streams, [&](Va s) {
        auto pin = pin_of(x, s);
        const auto peer = pin ? connected_to(x, pin.get()) : Ptr();
        const auto seeking = peer ? x.query(peer.get(), iid_seeking) : Ptr();
        Scratch cell(x, 8);
        if (!seeking || failed(Dword(x.invoke(seeking.get(), 10, cell)))) return true;
        seekable = s;
        pin_ = std::move(pin);
        result = s_ok;
        return false;
    });
    return result;
}

// ---- State -------------------------------------------------------------

Dword StreamFilter::pausing(Context& x, State) {
    tell_streams(x, State::paused);
    return s_ok;
}
Dword StreamFilter::running(Context& x) {
    tell_streams(x, State::running);
    check_ends(x);
    return s_ok;
}
void StreamFilter::stopping(Context& x) {
    tell_streams(x, State::stopped); // first, so that nothing goes on once it need not wait
    cancel_waits(x);
    ends = 0;
}
void StreamFilter::closing(Context& x) {
    for (const auto& s : streams)
        if (const auto own = x.core.as<Stream>(s.get()); own && own->filter == pointer(stream_filter_type)) own->filter = own->graph = 0;
    pin_.reset();
    streams.clear();
    Filter::closing(x);
}

void StreamFilter::end_of_stream(Context& x) {
    ++ends;
    if (state == State::running) check_ends(x);
}
Va StreamFilter::EndOfStream(Context& x) { return end_of_stream(x), s_ok; }

// Once all streams have ended the graph hears of it, but only when it counts this filter as a renderer.
void StreamFilter::check_ends(Context& x) {
    if (!seekable) return;
    int connected = 0;
    each(x, streams, [&](Va s) {
        const auto pin = pin_of(x, s);
        if (pin && connected_to(x, pin.get())) ++connected;
        return true;
    });
    if (ends != connected) return;
    notify(x, ec_complete, s_ok, pointer(stream_filter_type));
    if (finished) x.set_event(finished);
}

void StreamFilter::flush(Context& x, bool ended_before) {
    if (ended_before) --ends;
    cancel_waits(x);
}
Va StreamFilter::Flush(Context& x) { return flush(x, x.u32(1)), s_ok; }

// ---- Time --------------------------------------------------------------

Va StreamFilter::ReferenceTimeToStreamTime(Context& x) {
    if (!clock) return s_false;
    if (!x.arg(1)) return e_pointer;
    x.put(1, Time(std::uint64_t(x.memory.read<Time>(x.arg(1))) - std::uint64_t(start)));
    return s_ok;
}

Dword StreamFilter::now(Context& x, Va out) {
    if (!out) return e_pointer;
    if (!clock || state != State::running) return x.memory.write(out, Time{}), s_false;
    // A clock that fails leaves what was there.
    const auto from = Ptr::add(x, clock.get());
    x.invoke(from.get(), 3, out);
    x.memory.write(out, std::uint64_t(x.memory.read<Time>(out)) - std::uint64_t(start));
    return s_ok;
}
Va StreamFilter::GetCurrentStreamTime(Context& x) { return now(x, x.arg(1)); }

Dword StreamFilter::wait_until(Context& x, Time t) {
    if (!clock) return e_fail;
    const auto from = Ptr::add(x, clock.get());
    const auto wait = std::make_shared<Wait>();
    wait->clock = from.get();
    waits_.push_back(wait);
    const auto event = x.make_event(false);
    wait->event = event;
    Dword hr = s_ok;
    if (!wait->cancelled) {
        Scratch cell(x, 8);
        x.memory.write(cell, Va{});
        hr = Dword(x.invoke(from.get(), 4, Va(t), Va(start), event, cell));
        wait->cookie = x.memory.read<Va>(cell);
        if (!failed(hr)) {
            if (wait->cancelled) x.invoke(from.get(), 6, wait->cookie);
            else {
                wait->advised = true;
                x.wait(event, infinite);
            }
        }
    }
    while (wait->busy) x.sleep(1);
    std::erase(waits_, wait);
    x.close(event);
    return failed(hr) ? hr : wait->cancelled ? s_false : s_ok;
}
Va StreamFilter::WaitUntil(Context& x) { return wait_until(x, Time(x.arg(1))); }

void StreamFilter::cancel_waits(Context& x) {
    const auto all = waits_;
    for (const auto& w : all) {
        if (w->cancelled) continue;
        w->cancelled = w->busy = true; // it stays until this is done with it
        if (std::exchange(w->advised, false)) x.invoke(w->clock, 6, w->cookie);
        if (w->event) x.set_event(w->event);
        w->busy = false;
    }
}

// ---- Interfaces --------------------------------------------------------

namespace {
constexpr Method filter_methods[] = {
    MEDIA_METHOD(StreamFilter, AddMediaStream), MEDIA_METHOD(StreamFilter, GetMediaStream), MEDIA_METHOD(StreamFilter, EnumMediaStreams),
    MEDIA_METHOD(StreamFilter, SupportSeeking), MEDIA_METHOD(StreamFilter, ReferenceTimeToStreamTime), MEDIA_METHOD(StreamFilter, GetCurrentStreamTime),
    MEDIA_METHOD(StreamFilter, WaitUntil), MEDIA_METHOD(StreamFilter, Flush), MEDIA_METHOD(StreamFilter, EndOfStream)};
} // namespace
constexpr Interface stream_filter_type{"IMediaStreamFilter", iid_stream_filter, &filter_type, filter_methods};

} // namespace transmute::win64::media::am
