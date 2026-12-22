#include "win64/media/mf.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>

// The system time, time sources and the presentation clock.
namespace transmute::win64::media::mf {

Time system_time() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count() / 100;
}

// ---- Timeline ----------------------------------------------------------

Time Timeline::at(Time system) const { return state == ClockState::running ? base_ + Time(std::llround(double(system) * rate_)) : base_; }
void Timeline::start(Time system, Time position) {
    if (position == current_position) {
        if (state == ClockState::running) return;
        position = base_; // zero unless it is paused
    }
    base_ = position - Time(std::llround(double(system) * rate_));
    state = ClockState::running;
}
void Timeline::pause(Time system) {
    base_ = at(system);
    state = ClockState::paused;
}
void Timeline::restart(Time system) { start(system, base_); }
void Timeline::set_rate(Time system, double rate) {
    const auto position = at(system);
    rate_ = rate;
    if (state == ClockState::running) base_ = position - Time(std::llround(double(system) * rate));
}

namespace {

struct ClockProperties {
    Va correlation_rate{};
    Guid id{};
    Dword flags{}, unused{};
    Va frequency{10'000'000};
    Dword tolerance{50'000}, jitter{1}; // unknown, in parts of a billion
};
static_assert(sizeof(ClockProperties) == 48);

enum : Dword { mhz10 = 2, always_running = 4, system_clock = 8 };

// ---- System time -------------------------------------------------------

struct Clock {
    virtual ~Clock() = default;
    virtual Va GetClockCharacteristics(Context& x) = 0;
    virtual Va GetCorrelatedTime(Context& x) = 0;
    virtual Va GetContinuityKey(Context& x) { return x.put(1, Dword(0)) ? s_ok : e_pointer; }
    virtual Va GetState(Context& x) = 0;
    virtual Va GetProperties(Context& x) { return x.put(1, ClockProperties{}) ? s_ok : e_pointer; }
};
constexpr Method clock_methods[] = {
    MEDIA_METHOD(Clock, GetClockCharacteristics), MEDIA_METHOD(Clock, GetCorrelatedTime), MEDIA_METHOD(Clock, GetContinuityKey),
    MEDIA_METHOD(Clock, GetState), MEDIA_METHOD(Clock, GetProperties),
};
constexpr Interface clock_type{"IMFClock", iid_clock, nullptr, clock_methods};

struct SystemClock : Object, Clock {
    std::vector<const Interface*> interfaces() const override { return {&clock_type}; }
    Va GetClockCharacteristics(Context& x) override { return x.put(1, Dword(mhz10 | always_running | system_clock)) ? s_ok : e_pointer; }
    Va GetCorrelatedTime(Context& x) override {
        const auto now = system_time();
        x.put(2, now);
        x.put(3, now);
        return s_ok;
    }
    Va GetState(Context& x) override { return x.put(2, ClockState::running) ? s_ok : e_pointer; }
};

struct SystemTimeSource : Object, Clock {
    Timeline line;
    Ptr underlying;
    std::vector<const Interface*> interfaces() const override;

    Va GetClockCharacteristics(Context& x) override { return x.put(1, Dword(mhz10 | system_clock)) ? s_ok : e_pointer; }
    Va GetCorrelatedTime(Context& x) override {
        const auto now = system_time();
        x.put(2, line.at(now));
        x.put(3, now);
        return s_ok;
    }
    Va GetState(Context& x) override { return x.put(2, line.state) ? s_ok : e_pointer; }
    Va GetUnderlyingClock(Context& x) {
        if (!x.arg(1)) return e_pointer;
        x.add_ref(underlying.get());
        x.put(1, underlying.get());
        return s_ok;
    }

    Va OnClockStart(Context& x) { return line.start(Time(x.arg(1)), Time(x.arg(2))), s_ok; }
    Va OnClockStop(Context&) {
        if (line.state != ClockState::invalid) line.stop();
        return s_ok;
    }
    Va OnClockPause(Context& x) {
        if (line.state == ClockState::paused || line.state == ClockState::stopped) return e_invalid_request;
        return line.pause(Time(x.arg(1))), s_ok;
    }
    Va OnClockRestart(Context& x) {
        if (line.state != ClockState::paused) return e_invalid_request;
        return line.restart(Time(x.arg(1))), s_ok;
    }
    Va OnClockSetRate(Context& x) { return line.set_rate(Time(x.arg(1)), x.call.fp<float>(2)), s_ok; }
};
constexpr Method time_source_methods[] = {MEDIA_METHOD(SystemTimeSource, GetUnderlyingClock)};
constexpr Interface time_source_type{"IMFPresentationTimeSource", iid_time_source, &clock_type, time_source_methods};
constexpr Method sink_methods[] = {
    MEDIA_METHOD(SystemTimeSource, OnClockStart), MEDIA_METHOD(SystemTimeSource, OnClockStop), MEDIA_METHOD(SystemTimeSource, OnClockPause),
    MEDIA_METHOD(SystemTimeSource, OnClockRestart), MEDIA_METHOD(SystemTimeSource, OnClockSetRate),
};
constexpr Interface sink_type{"IMFClockStateSink.System", iid_clock_sink, nullptr, sink_methods};
std::vector<const Interface*> SystemTimeSource::interfaces() const { return {&time_source_type, &sink_type}; }

// ---- Presentation clock ------------------------------------------------

struct PresentationClock : Object, Clock {
    enum Change : unsigned { started = 3, stopped, paused, restarted, rate_changed }; // slots of IMFClockStateSink
    struct Alarm {
        Time due;
        Ptr result;
        Va key{}; // of the job that waits for it
    };
    Ptr source, source_sink;
    std::vector<Ptr> sinks;
    std::vector<std::shared_ptr<Alarm>> alarms;
    ClockState state{};
    float rate{1};
    bool down{};
    std::vector<const Interface*> interfaces() const override;

    Dword forward(Context& x, unsigned slot, std::initializer_list<Va> args) {
        if (!source) return e_no_time_source;
        std::vector<Va> all{source.get()};
        all.insert(all.end(), args);
        return Dword(x.guest(x.memory.read<Va>(x.memory.read<Va>(source.get()) + 8 * slot), all));
    }
    Va GetClockCharacteristics(Context& x) override { return forward(x, 3, {x.arg(1)}); }
    Va GetCorrelatedTime(Context& x) override { return forward(x, 4, {x.arg(1), x.arg(2), x.arg(3)}); }
    Va GetState(Context& x) override { return x.put(2, state) ? s_ok : e_pointer; }
    Va GetProperties(Context& x) override { return forward(x, 7, {x.arg(1)}); }

    Va SetTimeSource(Context& x) {
        if (!x.arg(1)) return e_invalid_arg;
        auto sink = x.query(x.arg(1), iid_clock_sink);
        if (!sink) return e_no_interface;
        source = Ptr::add(x, x.arg(1));
        source_sink = std::move(sink);
        return s_ok;
    }
    Va GetTimeSource(Context& x) {
        if (!x.arg(1)) return e_invalid_arg;
        if (!source) return e_no_time_source;
        x.add_ref(source.get());
        x.put(1, source.get());
        return s_ok;
    }
    Dword time(Context& x, Time& now) {
        const Scratch s(x, 16);
        const auto hr = forward(x, 4, {0, s, s + 8});
        now = x.memory.read<Time>(s);
        return hr;
    }
    Va GetTime(Context& x) {
        if (!x.arg(1)) return e_pointer;
        Time now{};
        const auto hr = time(x, now);
        if (!failed(hr)) x.put(1, now);
        return hr;
    }
    Va AddClockStateSink(Context& x) {
        if (!x.arg(1)) return e_invalid_arg;
        if (std::ranges::find(sinks, x.arg(1), &Ptr::get) != sinks.end()) return e_invalid_arg;
        const auto now = system_time();
        sinks.push_back(Ptr::add(x, x.arg(1)));
        // A late one learns where the clock is.
        const auto sink = x.arg(1);
        if (state == ClockState::running) return Dword(x.invoke(sink, started, now, current_position));
        if (state == ClockState::paused) return Dword(x.invoke(sink, paused, now));
        return s_ok;
    }
    Va RemoveClockStateSink(Context& x) {
        if (!x.arg(1)) return e_invalid_arg;
        std::erase_if(sinks, [&](const Ptr& p) { return p.get() == x.arg(1); });
        return s_ok;
    }

    Dword tell(Context& x, Change change, Time now, Va argument = 0) {
        const auto one = [&](Va sink) -> Dword {
            if (change == rate_changed) return Dword(x.invoke_fp(sink, change, {Va(now), argument}, {{0, 0, 4, 0}, 0}));
            if (change == started) return Dword(x.invoke(sink, change, now, argument));
            return Dword(x.invoke(sink, change, now));
        };
        if (const auto hr = one(source_sink.get()); failed(hr)) return hr;
        std::vector<Ptr> all; // sinks may come and go
        for (const auto& sink : sinks)
            if (sink.get() != source_sink.get()) all.push_back(Ptr::add(x, sink.get()));
        Dword hr{};
        for (const auto& sink : all)
            if (const auto r = one(sink.get()); failed(r) && !failed(hr)) hr = r;
        return hr;
    }
    Va Start(Context& x) {
        if (!source) return e_no_time_source;
        const auto position = Time(x.arg(1));
        const auto change = state == ClockState::paused && position == current_position ? restarted : started;
        state = ClockState::running;
        const auto hr = tell(x, change, system_time(), Va(position));
        for (const auto list = alarms; const auto& alarm : list) arm(x, alarm);
        return hr;
    }
    Va Stop(Context& x) {
        if (!source) return e_no_time_source;
        if (state == ClockState::stopped) return e_clock_state;
        state = ClockState::stopped;
        return tell(x, stopped, system_time());
    }
    Va Pause(Context& x) {
        if (!source) return e_no_time_source;
        if (state == ClockState::paused) return e_clock_state;
        if (state != ClockState::running) return e_invalid_request;
        state = ClockState::paused;
        return tell(x, paused, system_time());
    }

    Va SetRate(Context& x) {
        const auto wanted = x.call.fp<float>(2);
        if (!source) return e_no_time_source;
        if (x.u32(1)) return e_thinning;
        rate = wanted;
        const auto hr = tell(x, rate_changed, system_time(), std::bit_cast<Dword>(wanted));
        for (const auto list = alarms; const auto& alarm : list) arm(x, alarm);
        return hr;
    }
    Va GetRate(Context& x) {
        if (!x.arg(2)) return e_invalid_arg;
        x.put(1, Dword(0));
        x.put(2, rate);
        return s_ok;
    }

    // Alarms wait on the platform's timer for the time they are due and
    // look again then. Those of a clock that stands wait for it to start.
    void arm(Context& x, const std::shared_ptr<Alarm>& alarm) {
        if (alarm->key) cancel_job(x, std::exchange(alarm->key, 0));
        if (state != ClockState::running || std::ranges::find(alarms, alarm) == alarms.end()) return;
        Time now{};
        if (failed(time(x, now))) return;
        const auto left = rate < 0 ? now - alarm->due : alarm->due - now;
        if (left <= 0) {
            std::erase(alarms, alarm);
            put_item(x, standard_queue, alarm->result.get());
            return;
        }
        if (rate == 0) return;
        const auto wait = std::min(1000., std::ceil(double(left) / std::abs(rate) / 10'000));
        alarm->key = run_after(x, Dword(wait), [self = std::static_pointer_cast<PresentationClock>(shared_from_this()), alarm](Context& x) {
            alarm->key = 0;
            self->arm(x, alarm);
        });
    }
    Va SetTimer(Context& x) {
        if (!x.arg(3)) return e_pointer;
        if (!source) return e_no_time_source;
        const auto result = make_result(x, 0, x.arg(3), x.arg(4));
        auto due = Time(x.arg(2));
        if (Time now{}; x.u32(1) & 1 && !failed(time(x, now))) due += now; // MFTIMER_RELATIVE
        const auto alarm = std::make_shared<Alarm>(Alarm{due, Ptr::take(result->pointer(async_result_type))});
        alarms.push_back(alarm);
        if (x.arg(5)) {
            result->add_ref();
            x.put(5, result->pointer(async_result_type));
        }
        arm(x, alarm);
        return state == ClockState::running ? s_ok : s_clock_stopped;
    }
    Va CancelTimer(Context& x) {
        const auto it = std::ranges::find_if(alarms, [&](const auto& a) { return a->result.get() == x.arg(1); });
        if (it == alarms.end()) return s_ok;
        const auto alarm = *it;
        alarms.erase(it);
        if (alarm->key) cancel_job(x, alarm->key);
        return s_ok;
    }
    void closing(Context& x) override {
        for (const auto& alarm : alarms)
            if (alarm->key) cancel_job(x, alarm->key);
        alarms.clear();
    }

    Va Shutdown(Context&) { return down = true, s_ok; }
    Va GetShutdownStatus(Context& x) {
        if (!x.arg(1)) return e_invalid_arg;
        if (!down) return e_invalid_request;
        x.put(1, Dword(1)); // MFSHUTDOWN_COMPLETED
        return s_ok;
    }
};
constexpr Method presentation_clock_methods[] = {
    MEDIA_METHOD(PresentationClock, SetTimeSource), MEDIA_METHOD(PresentationClock, GetTimeSource), MEDIA_METHOD(PresentationClock, GetTime),
    MEDIA_METHOD(PresentationClock, AddClockStateSink), MEDIA_METHOD(PresentationClock, RemoveClockStateSink), MEDIA_METHOD(PresentationClock, Start),
    MEDIA_METHOD(PresentationClock, Stop), MEDIA_METHOD(PresentationClock, Pause),
};
constexpr Method clock_rate_methods[] = {MEDIA_METHOD(PresentationClock, SetRate), MEDIA_METHOD(PresentationClock, GetRate)};
constexpr Method clock_timer_methods[] = {MEDIA_METHOD(PresentationClock, SetTimer), MEDIA_METHOD(PresentationClock, CancelTimer)};
constexpr Method clock_shutdown_methods[] = {MEDIA_METHOD(PresentationClock, Shutdown), MEDIA_METHOD(PresentationClock, GetShutdownStatus)};
constexpr Interface presentation_clock_type{"IMFPresentationClock", iid_presentation_clock, &clock_type, presentation_clock_methods};
constexpr Interface clock_rate_type{"IMFRateControl.Clock", iid_rate_control, nullptr, clock_rate_methods};
constexpr Interface clock_timer_type{"IMFTimer.Clock", iid_timer, nullptr, clock_timer_methods};
constexpr Interface clock_shutdown_type{"IMFShutdown.Clock", iid_shutdown, nullptr, clock_shutdown_methods};
std::vector<const Interface*> PresentationClock::interfaces() const {
    return {&presentation_clock_type, &clock_rate_type, &clock_timer_type, &clock_shutdown_type};
}

// ---- Exports -----------------------------------------------------------

Va MFGetSystemTime(Context&) { return Va(system_time()); }
Va create_system_source(Context& x) {
    if (!x.arg(0)) return e_pointer;
    const auto source = x.core.make<SystemTimeSource>();
    source->underlying = Ptr::take(x.core.make<SystemClock>()->pointer(clock_type));
    return x.give(x.arg(0), source, time_source_type);
}
Va create_clock(Context& x) {
    return x.arg(0) ? x.give(x.arg(0), x.core.make<PresentationClock>(), presentation_clock_type) : e_pointer;
}

constexpr Export exports[] = {
    {"mfplat.dll", "MFGetSystemTime", MFGetSystemTime},
    {"mfplat.dll", "MFCreateSystemTimeSource", create_system_source},
    {"mf.dll", "MFCreatePresentationClock", create_clock},
};

} // namespace
} // namespace transmute::win64::media::mf

namespace transmute::win64::media {
std::span<const Export> mf_clock_exports() { return mf::exports; }
} // namespace transmute::win64::media
