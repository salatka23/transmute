#include "win64/media/ds_render.hpp"

#include <algorithm>

namespace transmute::win64::media::ds {

// ---- The pin -----------------------------------------------------------

Renderer& RendererInput::renderer() const { return static_cast<Renderer&>(filter()); }
Dword RendererInput::accept(Context& x, const Format& f) { return renderer().takes(x, f); }
std::vector<Format> RendererInput::formats(Context& x) { return renderer().wants(x); }
Dword RendererInput::joined(Context& x) { return renderer().taken(x); }
void RendererInput::parted(Context& x) {
    renderer().lost(x);
    InputPin::parted(x);
}
void RendererInput::format_changed(Context& x) { renderer().taken(x); }
Va RendererInput::Receive(Context& x) {
    const auto keep = filter().shared_from_this();
    if (x.arg(1)) if (const auto hr = ready(x)) return renderer().refused(hr);
    return InputPin::Receive(x);
}
Dword RendererInput::activate(Context& x) {
    if (allocator && renderer().commits()) x.invoke(allocator.get(), 5);
    return InputPin::activate(x);
}
void RendererInput::deactivate(Context& x) {
    if (renderer().commits()) InputPin::deactivate(x);
    flushing = false;
}
Dword RendererInput::receive(Context& x, Va, SampleInfo& info) {
    auto& r = renderer();
    if (ended) return r.after_end();
    ++r.busy;
    const auto hr = r.receive(x, info);
    --r.busy;
    return hr;
}
Dword RendererInput::end_of_stream(Context& x) {
    auto& r = renderer();
    r.arrive(x);
    if (r.state == State::running) r.finish(x);
    return s_ok;
}
void RendererInput::begin_flush(Context& x) {
    auto& r = renderer();
    r.flush(x);
    r.completed = false;
    if (r.waits_after_flush()) r.leave_ready(x);
}
void RendererInput::end_flush(Context&) { renderer().completed = false; }

// ---- The filter --------------------------------------------------------

void Renderer::setup(Context& x, std::u16string pin_name, std::u16string pin_id) {
    in = add_pin<RendererInput>(x, std::move(pin_name), std::move(pin_id));
    arrival = x.make_event(true);
}
void Renderer::closing(Context& x) {
    if (state != State::stopped) Stop(x);
    x.close(std::exchange(arrival, 0));
    Filter::closing(x);
}

void Renderer::arrive(Context& x) {
    if (std::exchange(arrived, true)) return;
    x.set_event(arrival);
}
void Renderer::leave_ready(Context& x) {
    if (std::exchange(arrived, false)) x.reset_event(arrival);
}
void Renderer::complete(Context& x) {
    if (std::exchange(completed, true)) return;
    notify(x, ec_complete, s_ok, Object::pointer(filter_type));
}

Dword Renderer::settled(Context& x, Dword milliseconds) {
    if (state == State::stopped || !in->connected() || arrived) return s_ok;
    if (milliseconds) x.wait(arrival, milliseconds);
    return arrived || state == State::stopped ? Dword(s_ok) : Dword(s_intermediate);
}

Dword Renderer::pausing(Context& x, State from) {
    completed = false;
    if (!in->connected()) return s_ok;
    if (from == State::stopped) {
        leave_ready(x);
        if (const auto hr = begin(x); failed(hr)) {
            Stop(x);
            return hr;
        }
        begun = true;
    } else {
        halt(x);
    }
    return arrived ? s_ok : s_false;
}
Dword Renderer::running(Context& x) {
    if (!in->connected()) {
        completed = false;
        complete(x);
        return s_ok;
    }
    run(x);
    if (in->ended && state == State::running) finish(x);
    return arrived ? s_ok : s_false;
}
void Renderer::stopping(Context& x) {
    if (!std::exchange(begun, false)) return;
    flush(x);
    while (busy) x.sleep(1);
    end(x);
    completed = false;
    leave_ready(x);
}

// ---- With one sample at a time ------------------------------------------

void TimedRenderer::setup(Context& x, std::u16string pin_name, std::u16string pin_id) {
    Renderer::setup(x, std::move(pin_name), std::move(pin_id));
    change = x.make_event(false);
}
void TimedRenderer::closing(Context& x) {
    Renderer::closing(x);
    x.close(std::exchange(change, 0));
}
void TimedRenderer::run(Context& x) {
    ++runs;
    x.set_event(change);
}
void TimedRenderer::halt(Context& x) {
    ++runs;
    if (!busy && !in->ended) leave_ready(x);
    x.set_event(change);
}
void TimedRenderer::flush(Context& x) {
    ++generation, ++runs;
    last_stop.reset(), position.reset();
    x.set_event(change);
}
Dword TimedRenderer::receive(Context& x, SampleInfo& info) {
    const auto mine = generation;
    if (const auto hr = arrived_sample(x, info); hr != s_ok) return hr;
    position = info.start ? std::optional(*info.start + in->segment.start) : std::nullopt;
    last_stop = info.stop;
    arrive(x);
    for (;;) {
        if (mine != generation || state == State::stopped) return s_ok;
        if (state == State::paused) {
            x.wait(change, infinite);
            continue;
        }
        const auto now = info.start ? stream_time(x) : std::nullopt;
        if (mine != generation || state != State::running) continue;
        if (!now || *now >= *info.start) {
            due(x, info, now ? std::optional(*now - *info.start) : std::nullopt);
            return s_ok;
        }
        x.wait(change, Dword(std::clamp<Time>((*info.start - *now) / 10'000, 1, 100)));
    }
}
void TimedRenderer::finish(Context& x) {
    const auto now = stream_time(x);
    if (!last_stop || !now || *now >= *last_stop) return complete(x);
    x.close(x.spawn([this, keep = shared_from_this(), mine = runs, until = *last_stop](Context& c) {
        while (mine == runs && state == State::running) {
            const auto t = stream_time(c);
            if (mine != runs) return;
            if (!t || *t >= until) return complete(c);
            c.sleep(Dword(std::clamp<Time>((until - *t) / 10'000, 1, 20)));
        }
    }));
}
Va TimedRenderer::GetCurrentPosition(Context& x) {
    if (!position) return Passing::GetCurrentPosition(x);
    return x.put(1, *position) ? s_ok : e_pointer;
}

namespace {
constexpr Method filter_quality_methods[] = {{"Notify", bound<Renderer, &Renderer::QualityNotify>}, {"SetSink", bound<Renderer, &Renderer::QualitySetSink>}};
} // namespace
constexpr Interface filter_quality_type{"RendererQualityControl", iid_quality, nullptr, filter_quality_methods};

} // namespace transmute::win64::media::ds
