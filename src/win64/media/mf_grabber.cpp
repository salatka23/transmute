#include "win64/media/mf_renderer.hpp"

// The sample grabber, which hands samples to the program, and the standard
// quality manager.
namespace transmute::win64::media::mf {
namespace {

constexpr Guid grabber_unclocked = guid(0x0efda2c0, 0x2b69, 0x4e2e, {0xab, 0x8d, 0x46, 0xdc, 0xbf, 0xf7, 0xd2, 0x5d});
constexpr Guid grabber_offset = guid(0x62e3d776, 0x8100, 0x4e03, {0xa6, 0xe8, 0xbd, 0x38, 0x57, 0xac, 0x9c, 0x47});

// Slots of IMFSampleGrabberSinkCallback after those of IMFClockStateSink.
enum : unsigned { on_start = 3, on_stop, on_pause, on_restart, on_rate, on_clock, on_sample, on_shutdown };

struct GrabberStream : TimedStream {
    Ptr callback, wanted; // wanted: the type the grabber was made with
    Ptr clock;

    void closing(Context& x) override {
        callback.reset();
        wanted.reset();
        clock.reset();
        TimedStream::closing(x);
    }
    void present(Context& x, Va sample) override {
        if (!callback) return;
        const auto to = Ptr::add(x, callback.get());
        std::vector<Byte> data;
        if (failed(read_sample(x, sample, data))) return;
        const Scratch s(x, 40), bytes(x, data.size() + 1);
        x.memory.write(bytes, data.data(), data.size());
        const auto items = read_items(x, type.get());
        x.memory.write(s, items.id(mt_major_type).value_or(null_guid));
        constexpr auto none = std::numeric_limits<Time>::max();
        x.memory.write(s + 16, none);
        x.memory.write(s + 24, none);
        x.memory.write(s + 32, Dword{});
        x.invoke(sample, 35, s + 16);
        x.invoke(sample, 37, s + 24);
        x.invoke(sample, 33, s + 32);
        x.invoke(to.get(), on_sample, s, x.memory.read<Dword>(s + 32), x.memory.read<Va>(s + 16), x.memory.read<Va>(s + 24), bytes, data.size());
    }
    // The type it was made with counts as it is now, also when it changed.
    Dword accepts(Context& x, Va media_type) override {
        const auto has = read_items(x, media_type), needs = read_items(x, wanted.get());
        return satisfies_all(has, needs) ? Dword(s_ok) : e_media_type;
    }
    static bool satisfies_all(const Items& has, const Items& needs) {
        for (const auto& [key, value] : needs.list)
            if (const auto* v = has.find(key); !v || !(*v == value)) return false;
        return true;
    }
    Va IsMediaTypeSupported(Context& x) override {
        if (removed) return e_sink_removed;
        return x.arg(1) ? accepts(x, x.arg(1)) : e_pointer;
    }
    Va GetMediaTypeCount(Context& x) override { return x.put(1, Dword{}) ? s_ok : e_pointer; }
    Va GetMediaTypeByIndex(Context& x) override { return x.arg(2) ? e_no_more_types : e_pointer; }
    Va SetCurrentMediaType(Context& x) override { return removed ? e_sink_removed : TimedStream::SetCurrentMediaType(x); }
};

struct Grabber : Renderer {
    Ptr callback;
    std::vector<const Interface*> interfaces() const override {
        return {&media_sink_type, &clock_sink_type, &event_generator_type, &renderer_service_type, &renderer_rate_type};
    }
    GrabberStream& only() const { return static_cast<GrabberStream&>(*streams[0]); }
    Dword characteristics() const override { return sink_fixed | (only().unclocked ? sink_rateless : 0); }

    void changed(Context& x, ClockState before, Time position) override {
        const auto now = system_time();
        const auto to = Ptr::add(x, callback.get());
        if (state == ClockState::stopped) x.invoke(to.get(), on_stop, now);
        else if (state == ClockState::paused) x.invoke(to.get(), on_pause, now);
        else if (before == ClockState::paused && position == current_position) x.invoke(to.get(), on_restart, now);
        else x.invoke(to.get(), on_start, now, position);
    }
    void rate_changed(Context& x, float r) override {
        rate = r;
        x.invoke_fp(callback.get(), on_rate, {Va(system_time()), std::bit_cast<Dword>(r)}, {{0, 0, 4, 0}, 0});
        if (!streams.empty()) only().wake(x);
    }
    Dword clock_set(Context& x) override {
        only().clock = Ptr::add(x, clock.get());
        return Dword(x.invoke(callback.get(), on_clock, clock.get()));
    }
    void shutting(Context& x) override {
        if (!streams.empty()) {
            only().clock.reset();
            only().wanted.reset();
            only().type.reset();
        }
        if (const auto last = std::move(callback); last && !down()) x.invoke(last.get(), on_shutdown);
    }
};

Va create_grabber(Context& x) {
    if (!x.arg(0) || !x.arg(1) || !x.arg(2)) return e_pointer;
    const auto activate = x.core.make<SinkActivate>();
    activate->shuts_sink = false;
    const auto type = std::make_shared<Ptr>(Ptr::add(x, x.arg(0))), callback = std::make_shared<Ptr>(Ptr::add(x, x.arg(1)));
    activate->create = [type, callback](Context& x, Activate& a, Ptr& out) -> Dword {
        const auto sink = x.core.make<Grabber>();
        const auto stream = x.core.make<GrabberStream>();
        out = Ptr::take(sink->pointer(media_sink_type));
        sink->callback = Ptr::add(x, callback->get());
        stream->callback = Ptr::add(x, callback->get());
        stream->wanted = Ptr::add(x, type->get());
        stream->unclocked = a.items.u32(grabber_unclocked, 0);
        stream->offset = Time(a.items.u64(grabber_offset).value_or(0));
        sink->append(stream, 0, Ptr::add(x, type->get()));
        return s_ok;
    };
    return x.give(x.arg(2), activate, activate_type);
}

// ---- The quality manager -----------------------------------------------

// Everything is presented here as soon as it can be, so there is nothing to
// drop; it only keeps what it is told.
struct QualityManager : Object {
    Ptr topology, clock;
    bool down{};
    std::vector<const Interface*> interfaces() const override;

    void leave(Context& x) {
        if (const auto c = std::move(clock)) x.invoke(c.get(), 12, pointer(*interfaces()[1])); // RemoveClockStateSink
    }
    Va NotifyTopology(Context& x) {
        if (down) return e_shutdown;
        topology = Ptr::add(x, x.arg(1));
        return s_ok;
    }
    Va NotifyPresentationClock(Context& x) {
        if (down) return e_shutdown;
        if (!x.arg(1)) return e_pointer;
        leave(x);
        clock = Ptr::add(x, x.arg(1));
        return Dword(x.invoke(clock.get(), 11, pointer(*interfaces()[1]))); // AddClockStateSink
    }
    Va accept(Context&) { return down ? e_shutdown : s_ok; }
    Va nothing(Context&) { return s_ok; }
    Va Shutdown(Context& x) {
        if (std::exchange(down, true)) return s_ok;
        leave(x);
        topology.reset();
        return s_ok;
    }
};
constexpr auto accepted = &bound<QualityManager, &QualityManager::accept>, ignored = &bound<QualityManager, &QualityManager::nothing>;
constexpr Method manager_methods[] = {
    MEDIA_METHOD(QualityManager, NotifyTopology), MEDIA_METHOD(QualityManager, NotifyPresentationClock), {"NotifyProcessInput", accepted},
    {"NotifyProcessOutput", accepted}, {"NotifyQualityEvent", accepted}, MEDIA_METHOD(QualityManager, Shutdown),
};
constexpr Interface manager_type{"IMFQualityManager", iid_quality_manager, nullptr, manager_methods};
constexpr Method manager_sink_methods[] = {
    {"OnClockStart", ignored}, {"OnClockStop", ignored}, {"OnClockPause", ignored}, {"OnClockRestart", ignored}, {"OnClockSetRate", ignored},
};
constexpr Interface manager_sink_type{"IMFClockStateSink.Quality", iid_clock_sink, nullptr, manager_sink_methods};
std::vector<const Interface*> QualityManager::interfaces() const { return {&manager_type, &manager_sink_type}; }

Va create_manager(Context& x) { return x.arg(0) ? x.give(x.arg(0), x.core.make<QualityManager>(), manager_type) : e_pointer; }

constexpr Export exports[] = {
    {"mf.dll", "MFCreateSampleGrabberSinkActivate", create_grabber},
    {"mf.dll", "MFCreateStandardQualityManager", create_manager},
};

} // namespace
} // namespace transmute::win64::media::mf

namespace transmute::win64::media {
std::span<const Export> mf_grabber_exports() { return mf::exports; }
} // namespace transmute::win64::media
