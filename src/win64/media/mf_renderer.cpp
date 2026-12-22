#include "win64/media/mf_renderer.hpp"

#include <algorithm>
#include <cmath>

namespace transmute::win64::media::mf {

// ---- Sinks -------------------------------------------------------------

Dword Renderer::service(Context& x, const Guid& service, const Guid& interface, Va out) {
    return service == service_rate_control ? query(x, interface, out) : e_service;
}
Va Renderer::GetService(Context& x) {
    if (!x.arg(1) || !x.arg(2) || !x.arg(3)) return e_pointer;
    x.put(3, Va{});
    return down() ? e_shutdown : service(x, x.id(1), x.id(2), x.arg(3));
}
Va Renderer::limit(Context& x, bool fastest) {
    if (down() && !(pointer_first() && !x.arg(3))) return e_shutdown;
    if (!x.arg(3)) return e_pointer;
    float low{}, high{};
    if (const auto hr = rates(x.u32(2), low, high); failed(hr) && (fastest || hr != e_invalid_request)) return hr;
    const auto r = fastest ? high : low;
    x.put(3, x.i32(1) && r != 0 ? -r : r); // MFRATE_REVERSE
    return s_ok;
}
Va Renderer::GetSlowestRate(Context& x) { return limit(x, false); }
Va Renderer::GetFastestRate(Context& x) { return limit(x, true); }
Va Renderer::IsRateSupported(Context& x) {
    if (down()) return e_shutdown;
    const auto wanted = x.call.fp<float>(2);
    float low{}, high{};
    auto hr = rates(x.u32(1), low, high);
    if (hr == e_invalid_request && x.u32(1)) hr = s_ok;
    if (hr == e_not_initialized) return hr;
    if (failed(hr)) return x.put(3, wanted), hr;
    if (high > 0 && std::abs(wanted) > high) return x.put(3, wanted < 0 ? -high : high), e_rate;
    x.put(3, wanted);
    return s_ok;
}

namespace {
constexpr Method service_methods[] = {MEDIA_METHOD(Renderer, GetService)};
constexpr Method rate_methods[] = {
    MEDIA_METHOD(Renderer, GetSlowestRate), MEDIA_METHOD(Renderer, GetFastestRate), MEDIA_METHOD(Renderer, IsRateSupported),
};
} // namespace
constexpr Interface renderer_service_type{"IMFGetService.Renderer", iid_get_service, nullptr, service_methods};
constexpr Interface renderer_rate_type{"IMFRateSupport.Renderer", iid_rate_support, nullptr, rate_methods};

// ---- Streams on time ---------------------------------------------------

namespace {
constexpr unsigned get_time = 10; // of IMFPresentationClock
std::optional<Time> sample_time(Context& x, Va sample) {
    const Scratch s(x, 8);
    if (failed(Dword(x.invoke(sample, 35, s)))) return {};
    return x.memory.read<Time>(s);
}
} // namespace

unsigned TimedStream::requests_at_start() {
    const auto have = asked + std::ranges::count_if(waiting, [](const Item& i) { return bool(i.sample); });
    const auto n = have < depth ? unsigned(depth - have) : 0;
    asked += n;
    return n;
}
void TimedStream::changed(Context& x, ClockState, Time) {
    const auto owner = sink.lock();
    if (owner && owner->state == ClockState::stopped) {
        drop(x);
        asked = 0;
    }
    wake(x);
}
void TimedStream::closing(Context& x) {
    closed_ = true;
    waiting.clear();
    if (alarm_) cancel_job(x, std::exchange(alarm_, 0));
    if (work_) free_queue(x, std::exchange(work_, 0));
    StreamSink::closing(x);
}
void TimedStream::drop(Context& x) {
    for (auto& i : std::exchange(waiting, {}))
        if (!i.sample) queue(x, me_sink_marker, e_abort, std::move(i.context));
}
void TimedStream::wake(Context& x) {
    if (closed_ || waiting.empty()) return;
    if (!work_ && failed(allocate_queue(x, work_))) return;
    run_later(x, work_, [self = std::static_pointer_cast<TimedStream>(shared_from_this())](Context& x) { self->run(x); });
}
void TimedStream::run(Context& x) {
    if (alarm_) cancel_job(x, std::exchange(alarm_, 0));
    while (!closed_ && !removed && !waiting.empty()) {
        const auto owner = std::static_pointer_cast<Renderer>(sink.lock());
        if (!owner || owner->down()) return;
        auto& next = waiting.front();
        if (!next.sample) {
            if (holds(x, next.marker)) return;
            if (waiting.empty() || waiting.front().sample) continue; // dropped meanwhile
            auto& next = waiting.front();
            auto context = std::move(next.context);
            waiting.pop_front();
            queue(x, me_sink_marker, s_ok, std::move(context));
            continue;
        }
        if (owner->state != ClockState::running) return;
        if (!unclocked && next.time && owner->clock) {
            const auto due = *next.time + offset;
            const auto clock = Ptr::add(x, owner->clock.get());
            const Scratch s(x, 8);
            if (!failed(Dword(x.invoke(clock.get(), get_time, s)))) {
                if (waiting.empty()) return; // dropped meanwhile
                const auto rate = owner->rate;
                const auto left = rate < 0 ? x.memory.read<Time>(s) - due : due - x.memory.read<Time>(s);
                if (left > 0 && rate == 0) return;
                if (left > 0) {
                    // Looks again now and then, as the clock may have jumped.
                    const auto wait = std::clamp(std::ceil(double(left) / std::abs(rate) / 10'000), 1., 1000.);
                    alarm_ = run_after(x, Dword(wait), [self = std::weak_ptr(shared_from_this())](Context& x) {
                        if (const auto s = std::dynamic_pointer_cast<TimedStream>(self.lock())) s->alarm_ = 0, s->wake(x);
                    });
                    return;
                }
            }
        }
        const auto item = std::move(waiting.front());
        waiting.pop_front();
        if (!(skips && passed(x, *owner))) present(x, item.sample.get());
        if (closed_ || removed || owner->down()) return;
        if (owner->state == ClockState::running && asked + waiting.size() < depth) {
            ++asked;
            queue(x, me_sink_request);
        }
        x.settle();
    }
}
bool TimedStream::passed(Context& x, const Renderer& owner) const {
    if (unclocked || waiting.empty() || !waiting.front().sample || !waiting.front().time || !owner.clock || owner.rate <= 0) return false;
    const auto due = *waiting.front().time + offset;
    const auto clock = Ptr::add(x, owner.clock.get());
    const Scratch s(x, 8);
    return !failed(Dword(x.invoke(clock.get(), get_time, s))) && x.memory.read<Time>(s) >= due;
}
Va TimedStream::ProcessSample(Context& x) {
    if (removed) return e_sink_removed;
    if (!x.arg(1)) return e_pointer;
    if (!type) return e_not_initialized;
    const auto time = sample_time(x, x.arg(1));
    if (asked) --asked;
    Item item;
    item.sample = Ptr::add(x, x.arg(1));
    item.time = time;
    waiting.push_back(std::move(item));
    wake(x);
    return s_ok;
}
Va TimedStream::PlaceMarker(Context& x) {
    if (removed) return e_sink_removed;
    Item item;
    item.marker = x.u32(1);
    if (x.arg(3)) item.context = read_variant(x, x.arg(3));
    waiting.push_back(std::move(item));
    wake(x);
    return s_ok;
}
Va TimedStream::Flush(Context& x) {
    if (removed) return e_sink_removed;
    drop(x);
    return s_ok;
}

// ---- Activation --------------------------------------------------------

Va SinkActivate::ActivateObject(Context& x) { return closed ? e_shutdown : Activate::ActivateObject(x); }
Va SinkActivate::ShutdownObject(Context& x) {
    if (shuts_sink) {
        if (object) x.invoke(object.get(), 11); // IMFMediaSink::Shutdown
    } else {
        closed = true;
        object.reset();
    }
    return s_ok;
}
std::vector<const Interface*> SinkActivate::interfaces() const { return {&activate_type}; }

} // namespace transmute::win64::media::mf
