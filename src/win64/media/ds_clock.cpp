#include "win64/media/ds.hpp"

#include <algorithm>

// The system clock, and events and semaphores it signals at given times.
namespace transmute::win64::media::ds {
namespace {

extern const Interface clock_type;

// Shared with the thread that signals.
struct Advises {
    struct Advise { Va id; Time due, period; Va target; };
    std::vector<Advise> list;
    Va changed{};
    bool running{}, closed{};
};

Time clock_time(Context& x) { return Time(Dword(x.system("winmm.dll", "timeGetTime"))) * 10'000; }

void signal_loop(Context& x, const std::shared_ptr<Advises>& a) {
    while (!a->closed) {
        const auto now = clock_time(x);
        Dword wait = infinite;
        for (std::size_t i = 0; !a->closed && i < a->list.size();) {
            auto& advise = a->list[i];
            if (advise.due > now) {
                wait = std::min(wait, Dword(std::min<Time>((advise.due - now + 9'999) / 10'000, 0x7fffffff)));
                ++i;
                continue;
            }
            const auto target = advise.target;
            if (const auto period = advise.period) {
                advise.due += period;
                x.kernel("ReleaseSemaphore", target, 1, 0);
            } else {
                a->list.erase(a->list.begin() + std::ptrdiff_t(i));
                x.set_event(target);
            }
            // The list may have changed meanwhile.
            i = 0, wait = infinite;
        }
        if (!a->closed) x.wait(a->changed, wait);
    }
    x.close(std::exchange(a->changed, 0));
}

struct SystemClock : Object {
    std::shared_ptr<Advises> advises = std::make_shared<Advises>();
    Va next{1};
    std::optional<Time> last;
    std::vector<const Interface*> interfaces() const override { return {&clock_type}; }

    Va GetTime(Context& x) {
        if (!x.arg(1)) return e_pointer;
        const auto now = clock_time(x);
        const bool moved = last != now;
        last = now;
        x.put(1, now);
        return moved ? s_ok : s_false;
    }
    Va advise(Context& x, Time due, Time period, Va target) {
        auto a = advises;
        if (!a->running) {
            a->running = true;
            a->changed = x.make_event(false);
            x.close(x.spawn([a](Context& c) { signal_loop(c, a); }));
        }
        a->list.push_back({next, due, period, target});
        x.put(4, next++);
        x.set_event(a->changed);
        return s_ok;
    }
    Va AdviseTime(Context& x) {
        if (!x.arg(4)) return e_pointer;
        const auto due = Time(x.arg(1) + x.arg(2));
        if (due <= 0) return e_invalid_arg;
        return advise(x, due, 0, x.arg(3));
    }
    Va AdvisePeriodic(Context& x) {
        if (!x.arg(4)) return e_pointer;
        if (Time(x.arg(1)) <= 0 || Time(x.arg(2)) <= 0) return e_invalid_arg;
        return advise(x, Time(x.arg(1)), Time(x.arg(2)), x.arg(3));
    }
    Va Unadvise(Context& x) {
        return std::erase_if(advises->list, [&](const auto& a) { return a.id == x.arg(1); }) ? s_ok : s_false;
    }
    void closing(Context& x) override {
        advises->closed = true;
        advises->list.clear();
        if (advises->changed) x.set_event(advises->changed);
    }
};

constexpr Method clock_methods[] = {MEDIA_METHOD(SystemClock, GetTime), MEDIA_METHOD(SystemClock, AdviseTime), MEDIA_METHOD(SystemClock, AdvisePeriodic),
                                    MEDIA_METHOD(SystemClock, Unadvise)};
constexpr Interface clock_type{"SystemReferenceClock", iid_clock, nullptr, clock_methods};

} // namespace

std::span<const Class> ds_clock_classes() {
    static constexpr Class classes[] = {{class_system_clock, [](Context& x) -> std::shared_ptr<Object> { return x.core.make<SystemClock>(); }}};
    return classes;
}

} // namespace transmute::win64::media::ds
