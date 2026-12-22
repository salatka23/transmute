// The multimedia timers of WINMM, from
// https://learn.microsoft.com/windows/win32/multimedia/multimedia-timers.
// One guest thread of the highest priority waits for the next due time and
// calls the programs' functions or signals their events, as in Windows.
#include "win64/runtime/service_util.hpp"

#include <algorithm>
#include <chrono>

namespace transmute::win64 {
namespace {

using Context = CoreOps::Context;
using Dword = std::uint32_t;
using Clock = std::chrono::steady_clock;
constexpr std::string_view K = "kernel32.dll", L = "winmm.dll", P = "winmm.timers";
constexpr Dword periodic = 1, set_event = 0x10, pulse_event = 0x20, synchronous = 0x100, not_done = 97;
constexpr std::size_t limit = 16; // timers a process can have

struct Timer {
    Dword id{}, period{}, flags{};
    Va target{}, user{};
    Clock::time_point due{};
};
struct Timers {
    std::vector<Timer> list;
    Dword next{};
    Va wake{};          // an event, once a thread was started
    bool thread{};
    Dword running{};    // the timer whose function runs now
    Va runner{};        // and the thread it runs in
};
constexpr const char* key = "winmm.timers";
template <class F> auto with(Context& x, F&& f) { return CoreOps::with_state<Timers>(x,key,std::forward<F>(f)); }

// The body of the timer thread.
Va run(Context& x) {
    const auto wake = x.arg(0);
    const auto thread = CoreOps::invoke(x,K,"GetCurrentThreadId",{});
    while (!x.t.exited) { // the process may end while this thread waits
        std::optional<Timer> due;
        Dword wait = 5000;
        with(x,[&](Timers& s) {
            const auto first = std::ranges::min_element(s.list,{},&Timer::due);
            if (first == s.list.end()) return 0;
            const auto now = Clock::now();
            if (first->due > now) {
                const auto left = std::chrono::ceil<std::chrono::milliseconds>(first->due-now).count();
                wait = Dword(std::min<std::int64_t>(left,5000));
                return 0;
            }
            due = *first;
            if (first->flags & periodic) {
                // A late timer catches up, but not on more than a few turns.
                const auto period = std::chrono::milliseconds(first->period);
                first->due = std::max(first->due+period,now-4*period);
            } else if (first->flags & (set_event | pulse_event)) s.list.erase(first);
            else first->due = Clock::time_point::max();
            if (!(due->flags & (set_event | pulse_event))) { s.running = due->id; s.runner = thread; }
            return 0;
        });
        if (!due) {
            const auto idle = CoreOps::invoke(x,K,"WaitForSingleObject",{wake,wait}) != 0;
            if (x.t.exited) return 0;
            const bool over = with(x,[&](Timers& s) {
                if (!idle || !s.list.empty()) return false;
                s.thread = false; // the next timer starts another
                s.wake = 0;
                return true;
            });
            if (!over) continue;
            CoreOps::invoke(x,K,"CloseHandle",{wake});
            return 0;
        }
        if (due->flags & set_event) CoreOps::invoke(x,K,"SetEvent",{due->target});
        else if (due->flags & pulse_event) CoreOps::invoke(x,K,"PulseEvent",{due->target});
        else {
            const std::array<Va,5> args{due->id,0,due->user,0,0};
            x.c.callback(due->target,args);
            with(x,[&](Timers& s) {
                s.running = 0;
                if (!(due->flags & periodic)) std::erase_if(s.list,[&](const Timer& t) { return t.id == due->id; });
                return 0;
            });
        }
    }
    return 0;
}

Va start(Context& x) { // timeSetEvent(delay, resolution, function or event, user, flags)
    const auto delay = x.arg32(0), flags = x.arg32(4);
    if (!x.arg(2) || delay > 1'000'000) return 0;
    Timer timer;
    timer.period = std::max<Dword>(delay,1);
    timer.flags = flags;
    timer.target = x.arg(2);
    timer.user = x.arg(3);
    timer.due = Clock::now()+std::chrono::milliseconds(timer.period);
    const auto fresh = CoreOps::invoke(x,K,"CreateEventW",{0,0,0,0});
    if (!fresh) return 0;
    Va wake = 0;
    bool begin = false;
    const auto id = with(x,[&](Timers& s) -> Dword {
        if (s.list.size() >= limit) return 0;
        // An identifier is not used again soon.
        do s.next = s.next % 0xffff+1;
        while (std::ranges::find(s.list,s.next+0x10,&Timer::id) != s.list.end());
        timer.id = s.next+0x10;
        s.list.push_back(timer);
        begin = !s.thread;
        if (begin) { s.thread = true; s.wake = fresh; }
        wake = s.wake;
        return timer.id;
    });
    if (id && begin) {
        const auto thread = CoreOps::invoke(x,K,"CreateThread",{0,0,CoreOps::service_address(x,P,"run"),fresh,0,0});
        if (!thread) {
            with(x,[&](Timers& s) { s.list.clear(); s.thread = false; s.wake = 0; return 0; });
            CoreOps::invoke(x,K,"CloseHandle",{fresh});
            return 0;
        }
        CoreOps::invoke(x,K,"SetThreadPriority",{thread,15}); // THREAD_PRIORITY_TIME_CRITICAL
        CoreOps::invoke(x,K,"CloseHandle",{thread});
        return id;
    }
    if (id) CoreOps::invoke(x,K,"SetEvent",{wake});
    CoreOps::invoke(x,K,"CloseHandle",{fresh});
    return id;
}

Va stop(Context& x) { // timeKillEvent(id)
    const auto id = x.arg32(0);
    bool wait = false;
    const bool found = with(x,[&](Timers& s) {
        const auto it = std::ranges::find(s.list,id,&Timer::id);
        if (it == s.list.end()) return false;
        wait = it->flags & synchronous && s.running == id;
        s.list.erase(it);
        return true;
    });
    if (!found) return not_done;
    if (wait && with(x,[](Timers& s) { return s.runner; }) != CoreOps::invoke(x,K,"GetCurrentThreadId",{}))
        while (with(x,[&](Timers& s) { return s.running == id; })) CoreOps::invoke(x,K,"Sleep",{1});
    return 0;
}

} // namespace

std::span<const CoreOps::Entry> CoreOps::media_timers() {
    static constexpr Entry table[]{{L,"timeSetEvent",start},{L,"timeKillEvent",stop},{P,"run",run}};
    return table;
}

} // namespace transmute::win64
