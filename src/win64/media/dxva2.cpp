#include "win64/media/mf.hpp"

#include <algorithm>
#include <cstddef>
#include <set>

// Sharing a Direct3D device between the parts of a video pipeline: the
// device managers of dxva2 and mfplat, and the surfaces and the blits of
// dxva2's video service. There is no hardware decoder.
namespace transmute::win64::media {
namespace {

constexpr Dword not_initialized = 0x80041000, new_device = 0x80041001, device_locked = 0x80041002;
constexpr Guid iid_device9 = guid(0xd0223b96, 0xbf7a, 0x43fd, {0x92, 0xbd, 0xa4, 0x3b, 0x0d, 0x82, 0xb9, 0xeb});
constexpr Guid iid_device11 = guid(0xdb6f6ddb, 0xac77, 0x4e88, {0x82, 0x53, 0x81, 0x9d, 0xf9, 0xbb, 0xf1, 0x40});
constexpr Guid iid_device12 = guid(0x189819f1, 0x1db6, 0x4b57, {0xbe, 0x54, 0x18, 0x21, 0x33, 0x9b, 0x85, 0xf7});

// Methods of IDirect3DDevice9 and IDirect3DStateBlock9.
enum : unsigned { stretch_rect = 34, color_fill = 35, create_plain_surface = 36, create_state_block = 59, block_apply = 5 };

Va video_service(Context& x, Va device, const Guid& id, Va out);

// ---- Device managers ---------------------------------------------------

struct Manager : Object {
    enum State { stale, open };
    Ptr device, saved; // `saved` is a state block
    std::map<Va, State> handles;
    Dword token{};
    Va next_handle{4};
    std::multiset<Va> locks; // the handles that hold the lock
    Va owner{};              // the thread, for managers whose lock is a critical section
    Va released{};           // event
    const bool nested;       // one thread may lock again

    explicit Manager(bool n) : nested(n) {}
    void closing(Context& x) override {
        saved.reset();
        device.reset();
        x.close(released);
    }

    Dword reset(Context& x, Va next, Dword given) {
        if (given != token || !next) return e_invalid_arg;
        const auto old = std::move(device);
        saved.reset();
        device = Ptr::add(x, next);
        if (old.get() != next) for (auto& h : handles) h.second = stale;
        return s_ok;
    }
    Dword create(Va& handle) {
        if (!device) return not_initialized;
        handle = next_handle;
        next_handle += 4;
        handles[handle] = open;
        return s_ok;
    }
    void leave(Context& x, Va handle) {
        const auto it = locks.find(handle);
        if (it == locks.end()) return;
        locks.erase(it);
        if (locks.empty() && released) x.set_event(released);
    }
    Dword drop(Context& x, Va handle) {
        if (!handles.erase(handle)) return e_handle;
        while (locks.contains(handle)) leave(x, handle);
        return s_ok;
    }
    Dword check(Va handle) const {
        if (!device) return not_initialized;
        const auto it = handles.find(handle);
        return it == handles.end() ? e_handle : it->second == stale ? new_device : s_ok;
    }
    Dword acquire(Context& x, Va handle, bool wait) {
        const auto thread = x.kernel("GetCurrentThreadId");
        for (;;) {
            if (const auto hr = check(handle)) return hr;
            if (locks.empty() || (nested && owner == thread)) break;
            if (!wait) return device_locked;
            if (!released) released = x.make_event(false);
            x.wait(released, infinite);
        }
        owner = thread;
        locks.insert(handle);
        return s_ok;
    }
};

// IDirect3DDeviceManager9
struct Manager9 : Manager {
    Manager9() : Manager(false) {}
    std::vector<const Interface*> interfaces() const override;

    Va ResetDevice(Context& x) { return reset(x, x.arg(1), x.u32(2)); }
    Va OpenDeviceHandle(Context& x) {
        Va handle{};
        const auto hr = create(handle);
        x.put(1, handle);
        return hr;
    }
    Va CloseDeviceHandle(Context& x) { return drop(x, x.arg(1)); }
    Va TestDevice(Context& x) { return check(x.arg(1)); }
    Va LockDevice(Context& x) {
        if (const auto hr = acquire(x, x.arg(1), x.u32(3))) return hr;
        if (saved) {
            x.invoke(saved.get(), block_apply);
            saved.reset();
        }
        x.put(2, Ptr::add(x, device.get()).detach());
        return s_ok;
    }
    Va UnlockDevice(Context& x) {
        if (!locks.contains(x.arg(1))) return e_invalid_arg;
        if (x.u32(2)) {
            Scratch cell(x, 8);
            if (!failed(Dword(x.invoke(device.get(), create_state_block, 1, cell)))) saved = Ptr::take(x.memory.read<Va>(cell));
        }
        leave(x, x.arg(1));
        return s_ok;
    }
    Va GetVideoService(Context& x) {
        if (const auto hr = check(x.arg(1))) return hr;
        return video_service(x, device.get(), x.id(2), x.arg(3));
    }
};
constexpr Method manager9_methods[] = {MEDIA_METHOD(Manager9, ResetDevice), MEDIA_METHOD(Manager9, OpenDeviceHandle), MEDIA_METHOD(Manager9, CloseDeviceHandle),
                                       MEDIA_METHOD(Manager9, TestDevice), MEDIA_METHOD(Manager9, LockDevice), MEDIA_METHOD(Manager9, UnlockDevice),
                                       MEDIA_METHOD(Manager9, GetVideoService)};
constexpr Interface manager9_type{"IDirect3DDeviceManager9", guid(0xa0cade0f, 0x06d5, 0x4cf4, {0xa1, 0xc7, 0xf3, 0xcd, 0xd7, 0x25, 0xaa, 0x75}), nullptr, manager9_methods};
std::vector<const Interface*> Manager9::interfaces() const { return {&manager9_type}; }

// IMFDXGIDeviceManager
struct DxgiManager : Manager {
    DxgiManager() : Manager(true) {}
    std::vector<const Interface*> interfaces() const override;

    Va CloseDeviceHandle(Context& x) { return drop(x, x.arg(1)); }
    Va GetVideoService(Context& x) {
        if (const auto hr = check(x.arg(1))) return hr;
        return x.invoke(device.get(), 0, x.arg(2), x.arg(3));
    }
    Va LockDevice(Context& x) {
        if (const auto hr = acquire(x, x.arg(1), x.u32(4))) return hr;
        const auto hr = Dword(x.invoke(device.get(), 0, x.arg(2), x.arg(3)));
        if (failed(hr)) leave(x, x.arg(1));
        return hr;
    }
    Va OpenDeviceHandle(Context& x) {
        Va handle{};
        const auto hr = create(handle);
        x.put(1, handle);
        return hr;
    }
    Va ResetDevice(Context& x) {
        if (x.u32(2) != token || !x.arg(1)) return e_invalid_arg;
        if (!x.query(x.arg(1), iid_device11) && !x.query(x.arg(1), iid_device12)) return e_invalid_arg;
        return reset(x, x.arg(1), x.u32(2));
    }
    Va TestDevice(Context& x) { return check(x.arg(1)); }
    Va UnlockDevice(Context& x) {
        if (!handles.contains(x.arg(1))) return e_fail;
        if (!locks.contains(x.arg(1))) return e_invalid_arg;
        leave(x, x.arg(1));
        return s_ok;
    }
};
constexpr Method dxgi_methods[] = {MEDIA_METHOD(DxgiManager, CloseDeviceHandle), MEDIA_METHOD(DxgiManager, GetVideoService), MEDIA_METHOD(DxgiManager, LockDevice),
                                   MEDIA_METHOD(DxgiManager, OpenDeviceHandle), MEDIA_METHOD(DxgiManager, ResetDevice), MEDIA_METHOD(DxgiManager, TestDevice),
                                   MEDIA_METHOD(DxgiManager, UnlockDevice)};
constexpr Interface dxgi_type{"IMFDXGIDeviceManager", mf::iid_dxgi_manager, nullptr, dxgi_methods};
std::vector<const Interface*> DxgiManager::interfaces() const { return {&dxgi_type}; }

struct Managers : State {
    Dword next_token{0x1000};
    std::shared_ptr<DxgiManager> shared; // MFLockDXGIDeviceManager
    int users{};
};
Dword make_token(Context& x) { return x.core.state<Managers>().next_token += 0x11; }

Va create_manager9(Context& x) {
    if (!x.arg(0) || !x.arg(1)) return e_invalid_arg;
    const auto m = x.core.make<Manager9>();
    x.put(0, m->token = make_token(x));
    return x.give(x.arg(1), m, manager9_type);
}
Va create_dxgi_manager(Context& x) {
    if (!x.arg(0) || !x.arg(1)) return e_pointer;
    const auto m = x.core.make<DxgiManager>();
    x.put(0, m->token = make_token(x));
    return x.give(x.arg(1), m, dxgi_type);
}
Va lock_dxgi_manager(Context& x) {
    if (!x.arg(1)) return e_pointer;
    auto& m = x.core.state<Managers>();
    if (!m.shared) {
        m.shared = x.core.make<DxgiManager>();
        m.shared->token = make_token(x);
    } else m.shared->add_ref();
    ++m.users;
    x.put(0, m.shared->token);
    m.shared->add_ref();
    x.put(1, m.shared->pointer(dxgi_type));
    return s_ok;
}
Va unlock_dxgi_manager(Context& x) {
    auto& m = x.core.state<Managers>();
    if (!m.users) return s_ok;
    const auto manager = m.shared;
    if (!--m.users) m.shared.reset();
    x.core.release(x, *manager);
    return s_ok;
}

// ---- The video service of a Direct3D 9 device --------------------------

constexpr Guid software_device = guid(0x4553d47f, 0xee7e, 0x4e3f, {0x94, 0x75, 0xdb, 0xf1, 0x37, 0x6c, 0x48, 0x10});
constexpr Guid iid_processor_service = guid(0xfc51a552, 0xd5e7, 0x11d9, {0xaf, 0x55, 0x00, 0x05, 0x4e, 0x43, 0xff, 0x02});
constexpr Guid iid_acceleration_service = guid(0xfc51a550, 0xd5e7, 0x11d9, {0xaf, 0x55, 0x00, 0x05, 0x4e, 0x43, 0xff, 0x02});
constexpr Guid iid_decoder_service = guid(0xfc51a551, 0xd5e7, 0x11d9, {0xaf, 0x55, 0x00, 0x05, 0x4e, 0x43, 0xff, 0x02});
constexpr Dword a8r8g8b8 = 21, x8r8g8b8 = 22;
constexpr std::size_t desc_size = 56, format_at = 12; // DXVA2_VideoDesc

bool processed(Dword format) {
    return format == a8r8g8b8 || format == x8r8g8b8 || format == fourcc('Y', 'U', 'Y', '2') || format == fourcc('A', 'Y', 'U', 'V');
}
struct Caps { Dword device, pool, forward, backward, reserved, deinterlace, proc_amp, operations, noise, detail; };
constexpr Caps software_caps{4, 2, 0, 0, 0, 0, 0, 0x10f7, 0, 0};

struct VideoService : Object {
    Ptr device;
    std::vector<const Interface*> interfaces() const override;
    void closing(Context& x) override;

    Va CreateSurface(Context& x) {
        const auto count = x.u32(3) + 1;
        if (!x.arg(8)) return e_invalid_arg;
        for (Dword i = 0; i < count; ++i) {
            const auto cell = x.arg(8) + 8 * i;
            if (const auto hr = Dword(x.invoke(device.get(), create_plain_surface, x.u32(1), x.u32(2), x.u32(4), x.u32(5), cell, 0)); failed(hr)) {
                for (Dword j = 0; j < i; ++j) x.release(x.memory.read<Va>(x.arg(8) + 8 * j));
                return hr;
            }
        }
        return s_ok;
    }

    // Decoders: none.
    Va GetDecoderDeviceGuids(Context& x) {
        x.put(1, Dword(0));
        x.put(2, Va{});
        return s_ok;
    }

    Va GetVideoProcessorDeviceGuids(Context& x) {
        if (!x.arg(1) || !x.arg(2) || !x.arg(3)) return e_invalid_arg;
        if (!processed(x.memory.read<Dword>(x.arg(1) + format_at))) return e_fail;
        const auto list = x.task_alloc(16);
        x.memory.write(list, software_device);
        x.put(2, Dword(1));
        x.put(3, list);
        return s_ok;
    }
    static bool known(Context& x) { return x.id(1) == software_device && processed(x.memory.read<Dword>(x.arg(2) + format_at)); }
    Va formats(Context& x, unsigned count_arg) {
        if (!known(x)) return e_fail;
        const auto list = x.task_alloc(8);
        x.memory.write(list, std::array{x8r8g8b8, a8r8g8b8});
        x.put(count_arg, Dword(2));
        x.put(count_arg + 1, list);
        return s_ok;
    }
    Va GetVideoProcessorRenderTargets(Context& x) { return formats(x, 3); }
    Va GetVideoProcessorSubStreamFormats(Context& x) { return formats(x, 4); }
    Va GetVideoProcessorCaps(Context& x) {
        if (!known(x)) return e_fail;
        return x.put(4, software_caps) ? s_ok : e_invalid_arg;
    }
    Va CreateVideoProcessor(Context& x);
};
constexpr Method surface_methods[] = {MEDIA_METHOD(VideoService, CreateSurface)};
constexpr Interface acceleration_type{"IDirectXVideoAccelerationService", iid_acceleration_service, nullptr, surface_methods};
constexpr Method processor_service_methods[] = {
    MEDIA_MISSING(RegisterVideoProcessorSoftwareDevice), MEDIA_METHOD(VideoService, GetVideoProcessorDeviceGuids),
    MEDIA_METHOD(VideoService, GetVideoProcessorRenderTargets), MEDIA_METHOD(VideoService, GetVideoProcessorSubStreamFormats),
    MEDIA_METHOD(VideoService, GetVideoProcessorCaps), MEDIA_MISSING(GetProcAmpRange), MEDIA_MISSING(GetFilterPropertyRange),
    MEDIA_METHOD(VideoService, CreateVideoProcessor)};
constexpr Interface processor_service_type{"IDirectXVideoProcessorService", iid_processor_service, &acceleration_type, processor_service_methods};
constexpr Method decoder_service_methods[] = {MEDIA_METHOD(VideoService, GetDecoderDeviceGuids), MEDIA_MISSING(GetDecoderRenderTargets),
                                              MEDIA_MISSING(GetDecoderConfigurations), MEDIA_MISSING(CreateVideoDecoder)};
constexpr Interface decoder_service_type{"IDirectXVideoDecoderService", iid_decoder_service, &acceleration_type, decoder_service_methods};
std::vector<const Interface*> VideoService::interfaces() const { return {&processor_service_type, &decoder_service_type}; }

struct Processor : Object {
    Ptr service, device;
    std::array<Byte, desc_size> desc{};
    Dword format{}, streams{};
    std::vector<const Interface*> interfaces() const override;
    void closing(Context&) override {
        service.reset();
        device.reset();
    }

    Va GetVideoProcessorService(Context& x) { return x.put(1, Ptr::add(x, service.get()).detach()) ? s_ok : e_invalid_arg; }
    Va GetCreationParameters(Context& x) {
        if (!x.arg(1) && !x.arg(2) && !x.arg(3) && !x.arg(4)) return e_invalid_arg;
        x.put(1, software_device);
        x.put(2, desc);
        x.put(3, format);
        x.put(4, streams);
        return s_ok;
    }
    Va GetVideoProcessorCaps(Context& x) { return x.put(1, software_caps) ? s_ok : e_invalid_arg; }
    // The samples in order, each stretched into its place.
    Va VideoProcessBlt(Context& x) {
        struct Params { mf::Time frame; std::array<Long, 4> target; Long width, height; Dword flags; std::array<Word, 4> background; Dword format; };
        struct Sample { mf::Time start, end; Dword format, reserved; Va surface; std::array<Long, 4> source, target; std::array<Byte, 16> palette; Dword alpha, data; };
        static_assert(sizeof(Sample) == 88 && offsetof(Sample, surface) == 24 && offsetof(Params, target) == 8);
        const auto target = x.arg(1), samples = x.arg(3);
        const auto count = x.u32(4);
        if (!target || !x.arg(2) || !samples || count > streams + 1) return e_invalid_arg;
        const auto params = x.memory.read<Params>(x.arg(2));
        Scratch rects(x, 32);
        x.memory.write(rects, params.target);
        if (count) x.invoke(device.get(), color_fill, target, rects, 0xff000000);
        for (Dword i = 0; i < count; ++i) {
            const auto s = x.memory.read<Sample>(samples + sizeof(Sample) * i);
            x.memory.write(rects, s.source);
            x.memory.write(rects + 16, s.target);
            if (const auto hr = Dword(x.invoke(device.get(), stretch_rect, s.surface, rects, target, rects + 16, 2)); failed(hr)) return hr;
        }
        return s_ok;
    }
};
constexpr Method processor_methods[] = {MEDIA_METHOD(Processor, GetVideoProcessorService), MEDIA_METHOD(Processor, GetCreationParameters),
                                        MEDIA_METHOD(Processor, GetVideoProcessorCaps), MEDIA_MISSING(GetProcAmpRange), MEDIA_MISSING(GetFilterPropertyRange),
                                        MEDIA_METHOD(Processor, VideoProcessBlt)};
constexpr Interface processor_type{"IDirectXVideoProcessor", guid(0x8c3a39f0, 0x916e, 0x4690, {0x80, 0x4f, 0x4c, 0x80, 0x01, 0x35, 0x5d, 0x25}), nullptr, processor_methods};
std::vector<const Interface*> Processor::interfaces() const { return {&processor_type}; }

Va VideoService::CreateVideoProcessor(Context& x) {
    if (!x.arg(5) || x.u32(4) > 15) return e_invalid_arg; // DXVA2 allows 16 streams with the main one
    if (!known(x) || (x.u32(3) != a8r8g8b8 && x.u32(3) != x8r8g8b8)) return e_fail;
    const auto p = x.core.make<Processor>();
    p->service = Ptr::add(x, pointer(processor_service_type));
    p->device = Ptr::add(x, device.get());
    p->desc = x.memory.read<std::array<Byte, desc_size>>(x.arg(2));
    p->format = x.u32(3);
    p->streams = x.u32(4);
    return x.give(x.arg(5), p, processor_type);
}

// A device has one service, as long as it is in use.
struct Services : State { std::map<Va, VideoService*> by_device; };
void VideoService::closing(Context& x) {
    x.core.state<Services>().by_device.erase(device.get());
    device.reset();
}
Va video_service(Context& x, Va device, const Guid& id, Va out) {
    if (!out) return e_pointer;
    auto& known = x.core.state<Services>().by_device;
    if (const auto it = known.find(device); it != known.end()) return it->second->query(x, id, out);
    const auto s = x.core.make<VideoService>();
    s->device = Ptr::add(x, device);
    known[device] = s.get();
    return x.give(out, s, id);
}
Va create_video_service(Context& x) {
    if (!x.arg(0) || !x.arg(2)) return e_invalid_arg;
    const auto device = x.query(x.arg(0), iid_device9);
    if (!device) return e_invalid_arg;
    return video_service(x, device.get(), x.id(1), x.arg(2));
}

constexpr Export exports[] = {
    {"dxva2.dll", "DXVA2CreateDirect3DDeviceManager9", create_manager9}, {"dxva2.dll", "DXVA2CreateVideoService", create_video_service},
    {"mfplat.dll", "MFCreateDXGIDeviceManager", create_dxgi_manager}, {"mfplat.dll", "MFLockDXGIDeviceManager", lock_dxgi_manager},
    {"mfplat.dll", "MFUnlockDXGIDeviceManager", unlock_dxgi_manager},
};

} // namespace

std::span<const Export> dxva2_exports() { return exports; }

} // namespace transmute::win64::media
