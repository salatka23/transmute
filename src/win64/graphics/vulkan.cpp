#include "win64/graphics/vulkan.hpp"

#include "win64/abi/call.hpp"
#include "win64/runtime/vm.hpp"

#include <dlfcn.h>
#include <pthread.h>
#include <mach-o/dyld.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <map>
#include <mutex>
#include <shared_mutex>
#include <stdexcept>
#include <string>
#include <vector>

#ifndef TRANSMUTE_MOLTENVK_DEFAULT
#define TRANSMUTE_MOLTENVK_DEFAULT ""
#endif

namespace transmute::win64 {

namespace vulkan_metal {
// vulkan_layer.mm: a standalone CAMetalLayer for VK_EXT_metal_surface.
void* create_layer(unsigned width, unsigned height);
void resize_layer(void* layer, unsigned width, unsigned height);
void release_layer(void* layer);
} // namespace vulkan_metal

namespace vulkan_detail {

template<class T> T rd(const std::byte* p) { T v; std::memcpy(&v, p, sizeof v); return v; }
template<class T> void wr(std::byte* p, T v) { std::memcpy(p, &v, sizeof v); }

constexpr std::int32_t vk_success = 0, vk_incomplete = 5,
    vk_error_initialization = -3, vk_error_map_failed = -5, vk_error_layer = -6,
    vk_error_incompatible_driver = -9;
constexpr std::uint32_t stype_metal_surface = 1000217000u;
constexpr std::uint64_t whole_size = ~std::uint64_t{0};
constexpr std::size_t max_elements = std::size_t{1} << 24;

enum class Scope : std::uint8_t { Global, Instance, Device, Unknown };
enum class Callback : std::uint8_t { DebugUtils, DebugReport };

struct Ctx;
using Fixer = void (*)(Ctx&, std::byte*, bool);
using Thunk = Va (*)(Ctx&);
struct StructInfo {
    const char* name;
    std::uint32_t size, stype;
    Fixer fix;
    std::uint16_t first, count; // pointer_offsets[first, first+count)
    bool chained, needs;
};
struct CommandInfo {
    std::string_view name;
    Thunk thunk;
    Scope scope;
    bool exported;
};

// Per-thread bump storage for converted structures. Calls nest (a debug
// callback can issue Vulkan calls), so each call restores its mark.
class Arena {
    struct Chunk { std::unique_ptr<std::byte[]> data; std::size_t size; };
    static constexpr std::size_t budget = 256u << 10;
    std::vector<Chunk> chunks_;
    std::byte* base_{};
    std::size_t capacity_{}, chunk_{}, used_{}, allocated_{};

    void select(std::size_t index) {
        chunk_ = index;
        base_ = chunks_[index].data.get();
        capacity_ = chunks_[index].size;
    }

    void grow(std::size_t n) {
        const auto next = chunks_.empty() ? 0 : chunk_ + 1;
        if (next == chunks_.size() || n > chunks_[next].size) {
            const auto size = std::max<std::size_t>(n, std::size_t{1} << 16);
            chunks_.insert(chunks_.begin() + std::ptrdiff_t(next), Chunk{std::unique_ptr<std::byte[]>(new std::byte[size]), size});
            allocated_ += size;
        }
        select(next);
        used_ = 0;
    }

    void trim() {
        std::size_t keep = 0;
        allocated_ = 0;
        if (chunks_.capacity() > 64) std::vector<Chunk>().swap(chunks_);
        while (keep < chunks_.size() && chunks_[keep].size <= budget - allocated_)
            allocated_ += chunks_[keep++].size;
        chunks_.resize(keep);
        if (!keep) {
            base_ = nullptr;
            capacity_ = 0;
        }
    }

public:
    struct Mark { std::size_t chunk, used; };
    Mark mark() const { return {chunk_, used_}; }
    void reset(Mark m) {
        used_ = m.used;
        if (chunk_ != m.chunk) select(m.chunk);
        // A callback can still be using any earlier chunk. Trim only
        // when there are no outstanding allocations on this thread.
        if (allocated_ > budget && !chunk_ && !used_) [[unlikely]] trim();
    }
    std::byte* alloc(std::size_t n) {
        n = std::max<std::size_t>((n + 15) & ~std::size_t{15}, 16);
        if (n > capacity_ - used_) [[unlikely]] grow(n);
        auto* p = base_ + used_;
        used_ += n;
        return p;
    }
};

Arena& thread_arena() {
    thread_local Arena storage;
    return storage;
}
thread_local Ctx* current = nullptr;

void fix(Ctx& x, std::uint16_t type, std::byte* s, bool out);

// Guest memory is mapped and checked through Memory; with flat guest memory
// an accessible range is handed to the host directly as base + VA.
struct Ctx {
    Call& c;
    Vulkan::Impl& vk;
    void* fn{};
    FlatView flat;
    Arena& arena;
    Arena::Mark mark;
    Ctx* outer;
    struct Back {
        Va guest;
        std::byte* host;
        std::size_t size;
        int type; // -1: plain bytes
        std::size_t count;
    };
    std::vector<Back> backs;

    Ctx(Call& call, Vulkan::Impl& impl) : c(call), vk(impl), flat(call.memory.flat()), arena(thread_arena()),
        mark(arena.mark()), outer(current) { current = this; }
    ~Ctx() { arena.reset(mark); current = outer; }
    Ctx(const Ctx&) = delete;
    Ctx& operator=(const Ctx&) = delete;

    Va arg(unsigned i) const { return c.arg(i); }
    void* handle(unsigned i) const { return reinterpret_cast<void*>(c.arg(i)); }
    template<class T> T fp(unsigned i) const { return c.fp<T>(i); }

    bool direct(Va g, std::size_t n, std::uint8_t need) const {
        if (!flat.base || !flat.table || g >= flat_span || n > flat_span - g) return false;
        const auto last = (g + (n ? n : 1) - 1) / page_size;
        for (auto p = g / page_size; p <= last; ++p)
            if ((flat.table[p] & need) != need) return false;
        return true;
    }
    void* host(Va g) const { return g && flat.base ? static_cast<void*>(flat.base + g) : reinterpret_cast<void*>(g); }
    Va guest(const void* h) const {
        const auto* p = static_cast<const std::byte*>(h);
        if (!p) return 0;
        if (flat.base && p >= flat.base && p < flat.base + flat_span) return Va(p - flat.base);
        return 0;
    }
    bool fetch(Va g, void* dst, std::size_t n) {
        if (!n) return true;
        if (direct(g, n, fast_read)) {
            std::memcpy(dst, flat.base + g, n);
            return true;
        }
        try {
            c.memory.read(g, dst, n);
            return true;
        } catch (const MemoryFault&) {
            return false;
        }
    }

    // ---- structures ----------------------------------------------------
    static int lookup(std::uint32_t stype);
    std::byte* copy_structs(Va g, std::uint16_t type, std::size_t count, bool output);
    void fix(std::uint16_t type, std::byte* s, bool output);
    void next(std::byte* field, bool output);
    void structs(std::byte* field, std::uint16_t type, std::uint64_t count, bool output) {
        const Va g = rd<Va>(field);
        if (!g) return;
        if (!count) { wr(field, host(g)); return; }
        if (auto* s = copy_structs(g, type, count, output)) wr(field, s);
        else wr(field, host(g)); // an ignored member may hold any value
    }
    void* data_ptr(Va g, std::uint64_t bytes, bool output) {
        if (!g) return nullptr;
        if (direct(g, bytes, output ? fast_read | fast_write : fast_read)) return flat.base + g;
        if (bytes > (std::uint64_t{1} << 31)) throw std::runtime_error("oversized Vulkan guest buffer");
        auto* s = arena.alloc(bytes);
        if (!fetch(g, s, bytes)) {
            if (!output) return host(g); // ignored by the implementation
            std::memset(s, 0, bytes);
        }
        if (output) backs.push_back({g, s, std::size_t(bytes), -1, 0});
        return s;
    }
    void data(std::byte* field, std::uint64_t bytes, bool output) {
        if (const Va g = rd<Va>(field)) wr(field, data_ptr(g, bytes, output));
    }
    const char* string_ptr(Va g) {
        if (!g) return nullptr;
        std::string text;
        try {
            text = c.narrow(g, 1u << 16);
        } catch (const std::exception&) {
            return nullptr;
        }
        auto* s = arena.alloc(text.size() + 1);
        std::memcpy(s, text.c_str(), text.size() + 1);
        return reinterpret_cast<const char*>(s);
    }
    void string(std::byte* field) {
        if (const Va g = rd<Va>(field)) wr(field, string_ptr(g));
    }
    void strings(std::byte* field, std::uint64_t count) {
        const Va g = rd<Va>(field);
        if (!g || !count) return;
        if (count > 4096) throw std::runtime_error("too many Vulkan names");
        auto* list = reinterpret_cast<const char**>(arena.alloc(8 * count));
        c.memory.read(g, list, 8 * count);
        for (std::size_t i = 0; i < count; ++i) list[i] = string_ptr(rd<Va>(reinterpret_cast<std::byte*>(list + i)));
        wr(field, list);
    }
    void raw(std::byte* field) {
        if (const Va g = rd<Va>(field)) wr(field, host(g));
    }
    void function(std::byte* field, const char* what);
    void unsupported(std::byte* field, const char* what) {
        if (rd<Va>(field)) throw std::runtime_error(std::string("unsupported Vulkan pointer member ") + what);
    }
    void callback(std::byte* pfn, std::byte* user, Callback kind);

    // ---- parameters ------------------------------------------------------
    const void* in_structs(unsigned i, std::uint16_t type, std::uint64_t count) {
        const Va g = arg(i);
        if (!g || !count) return host(g);
        auto* s = copy_structs(g, type, count, false);
        if (!s) throw MemoryFault(g, Read);
        return s;
    }
    void* out_structs(unsigned i, std::uint16_t type, std::uint64_t count) {
        const Va g = arg(i);
        if (!g || !count) return host(g);
        auto* s = copy_structs(g, type, count, true);
        if (!s) throw MemoryFault(g, Write);
        return s;
    }
    const void* in_data(unsigned i, std::uint64_t bytes) { return data_ptr(arg(i), bytes, false); }
    void* out_data(unsigned i, std::uint64_t bytes) { return data_ptr(arg(i), bytes, true); }
    const char* in_string(unsigned i) { return string_ptr(arg(i)); }
    void* raw_arg(unsigned i) const { return host(arg(i)); }
    const void* allocator(unsigned i);
    std::uint64_t count(unsigned i, unsigned size) const {
        const Va g = arg(i);
        if (!g) return 0;
        return size == 8 ? c.memory.read<std::uint64_t>(g) : c.memory.read<std::uint32_t>(g);
    }
    std::uint64_t member(unsigned i, unsigned offset, unsigned size) const {
        const Va g = arg(i);
        if (!g) return 0;
        return size == 8 ? c.memory.read<std::uint64_t>(g + offset) : c.memory.read<std::uint32_t>(g + offset);
    }
    void finish();
};

void fix(Ctx& x, std::uint16_t type, std::byte* s, bool out) { x.fix(type, s, out); }

#define VULKAN_STRUCT_FIXERS
#include "win64/graphics/vulkan_table.inc"
#undef VULKAN_STRUCT_FIXERS
#define VULKAN_STRUCT_TABLE
#include "win64/graphics/vulkan_table.inc"
#undef VULKAN_STRUCT_TABLE
#define VULKAN_COMMANDS
#include "win64/graphics/vulkan_table.inc"
#undef VULKAN_COMMANDS

constexpr std::size_t command_count = std::size(command_table);

// Use the generated table as the key store. Only a compact array of
// one-based indices is needed, with no allocation on DLL export probes.
int find_command(std::string_view name) {
    if (!name.starts_with("vk")) return -1;
    constexpr auto capacity = std::bit_ceil(command_count * 2);
    static_assert(command_count < UINT16_MAX);
    static const auto slots = [] {
        std::array<std::uint16_t,capacity> result{};
        for (std::size_t i = 0; i < command_count; ++i) {
            auto slot = std::hash<std::string_view>{}(command_table[i].name) % capacity;
            while (result[slot]) slot = (slot + 1) % capacity;
            result[slot] = std::uint16_t(i + 1);
        }
        return result;
    }();
    auto slot = std::hash<std::string_view>{}(name) % capacity;
    while (const auto i = slots[slot]) {
        if (command_table[i - 1].name == name) return i - 1;
        slot = (slot + 1) % capacity;
    }
    return -1;
}

// The guest sees a Windows loader. The Metal surface and MoltenVK's own
// extensions are replaced by VK_KHR_win32_surface. The portability subset
// is enabled on every device, as the specification requires.
constexpr std::string_view hidden_instance[]{
    "VK_EXT_metal_surface", "VK_MVK_macos_surface", "VK_MVK_moltenvk", "VK_EXT_layer_settings",
};
constexpr std::string_view hidden_device[]{
    "VK_KHR_portability_subset", "VK_EXT_metal_objects", "VK_EXT_external_memory_metal",
};
constexpr std::string_view hidden_commands[]{
    "vkCreateMetalSurfaceEXT", "vkCreateMacOSSurfaceMVK", "vkExportMetalObjectsEXT",
};
bool contains(std::span<const std::string_view> list, std::string_view name) {
    return std::ranges::find(list, name) != list.end();
}

struct ExtensionProperties {
    char name[256];
    std::uint32_t version;
};
static_assert(sizeof(ExtensionProperties) == 260);

} // namespace vulkan_detail

using namespace vulkan_detail;

int Ctx::lookup(std::uint32_t stype) {
    const auto* begin = std::begin(stype_table);
    const auto* end = std::end(stype_table);
    const auto* it = std::lower_bound(begin, end, stype, [](const auto& e, std::uint32_t v) { return e.first < v; });
    return it != end && it->first == stype ? it->second : -1;
}

void Ctx::fix(std::uint16_t type, std::byte* s, bool output) {
    const auto& info = struct_table[type];
    if (info.fix) info.fix(*this, s, output);
    else if (info.chained) next(s + 8, output);
}

std::byte* Ctx::copy_structs(Va g, std::uint16_t type, std::size_t count, bool output) {
    const auto& info = struct_table[type];
    if (count > max_elements) throw std::runtime_error("oversized Vulkan structure array");
    const std::size_t bytes = std::size_t(info.size) * count;
    auto* s = arena.alloc(bytes);
    if (!fetch(g, s, bytes)) return nullptr;
    if (output) backs.push_back({g, s, bytes, int(type), count});
    if (info.needs)
        for (std::size_t i = 0; i < count; ++i) fix(type, s + i * info.size, output);
    return s;
}

namespace vulkan_detail { std::size_t index_of(std::string_view name); }

struct Vulkan::Impl {
    Memory& memory;
    VirtualMemory& vm;
    std::function<Va(std::string_view)>& register_service;
    Present& present;

    std::once_flag loaded;
    void* library{};
    std::string load_error;
    using GetProc = void* (*)(void*, const char*);
    GetProc gipa{}, gdpa{};

    std::array<std::atomic<void*>, command_count> host_fns{};
    std::array<std::atomic<Va>, command_count> stubs{};

    mutable std::mutex mutex;
    std::vector<void*> instances;
    std::vector<std::uint32_t> unknown_stypes;

    struct CallbackRecord {
        Callback kind;
        Va function, user;
    };
    std::deque<CallbackRecord> callbacks;
    struct AllocatorRecord {
        std::array<Va, 6> guest; // pUserData, pfnAllocation, pfnReallocation, pfnFree, internal x2
        std::array<void*, 6> host;
    };
    std::deque<AllocatorRecord> allocators;

    struct MemoryRecord {
        void* device{};
        std::uint64_t size{};
        Va view{};          // guest base of the aliased host pages
        std::size_t view_size{};
        Va pointer{};       // guest address of host mapping offset 0
        bool mapped{};
    };
    std::map<std::uint64_t, MemoryRecord> memories;
    Va next_view{};

    struct Surface {
        Va window{};
        void* layer{};
        unsigned width{}, height{};
    };
    std::map<std::uint64_t, Surface> surfaces;
    // Presented images are copied into a host-visible buffer and handed to
    // the guest window, since no HWND shows a CAMetalLayer.
    struct Readback {
        std::uint32_t family{~0u};
        std::uint64_t pool{}, buffer{}, memory{}, semaphore{}, fence{};
        void* commands{};
        const std::byte* pixels{};
        void* queue{};
    };
    struct Swapchain {
        std::uint64_t surface{};
        void* device{};
        unsigned width{}, height{};
        std::uint32_t format{};
        Va window{};
        std::vector<std::uint64_t> images;
        Readback readback;
    };
    std::map<std::uint64_t, Swapchain> swapchains;
    struct QueueRecord {
        void* device{};
        std::uint32_t family{};
    };
    std::map<void*, QueueRecord> queues;
    std::map<void*, void*> device_gpus; // logical device -> physical device

    // Frames presented off the GUI thread wait for it here, newest only.
    struct Frame {
        unsigned width{}, height{};
        bool bgra{};
        std::vector<std::byte> data;
    };
    std::mutex frame_mutex;
    std::map<Va, Frame> pending_frames;
    std::atomic<bool> frames_waiting{};

    std::atomic<Va> calls{}, presents{}, window_frames{}, mapped_bytes{}, delivered{}, dropped{};
    std::atomic<Va> instance_count{}, device_count{};

    explicit Impl(Vulkan& v) : memory(v.memory_), vm(v.vm_), register_service(v.register_service_), present(v.present_) {}
    ~Impl() {
        for (auto& [handle, surface] : surfaces) vulkan_metal::release_layer(surface.layer);
    }

    bool load() {
        std::call_once(loaded, [&] {
            // MoltenVK logs to the host stderr, which belongs to the runner.
            // Its errors also reach the guest's debug messengers, so stay
            // quiet unless the user asks for the driver log explicitly.
            setenv("MVK_CONFIG_LOG_LEVEL", "0", 0);
            const auto path = driver_path();
            library = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
            if (!library) {
                const char* error = dlerror();
                load_error = path + ": " + (error ? error : "dlopen failed");
                std::fprintf(stderr, "transmute-win64: vulkan-1.dll: cannot load the host Vulkan driver %s\n",
                             load_error.c_str());
                return;
            }
            gipa = reinterpret_cast<GetProc>(dlsym(library, "vkGetInstanceProcAddr"));
            gdpa = reinterpret_cast<GetProc>(dlsym(library, "vkGetDeviceProcAddr"));
            if (!gipa || !gdpa) {
                load_error = path + ": no vkGetInstanceProcAddr";
                library = nullptr;
            }
        });
        return library != nullptr;
    }

    // Host entry point for a command. MoltenVK returns the same function
    // for every instance and device, so one pointer per name suffices.
    void* host_function(std::size_t index, void* instance = nullptr, void* device = nullptr) {
        if (auto* fn = host_fns[index].load(std::memory_order_acquire)) return fn;
        if (!load()) return nullptr;
        const char* name = command_table[index].name.data();
        void* fn = nullptr;
        if (device) fn = gdpa(device, name);
        if (!fn && instance) fn = gipa(instance, name);
        if (!fn) fn = gipa(nullptr, name);
        if (!fn) fn = dlsym(library, name);
        if (!fn) {
            std::lock_guard lock(mutex);
            for (auto* i : instances)
                if ((fn = gipa(i, name))) break;
        }
        if (fn) host_fns[index].store(fn, std::memory_order_release);
        return fn;
    }

    Va stub(std::size_t index) {
        if (const auto va = stubs[index].load(std::memory_order_acquire)) return va;
        const auto va = register_service(command_table[index].name);
        Va expected = 0;
        if (!stubs[index].compare_exchange_strong(expected, va)) return expected;
        return va;
    }

    void unknown_stype(std::uint32_t stype) {
        std::lock_guard lock(mutex);
        if (unknown_stypes.size() >= 256 || std::ranges::find(unknown_stypes, stype) != unknown_stypes.end()) return;
        unknown_stypes.push_back(stype);
        std::fprintf(stderr, "transmute-win64: vulkan-1.dll: dropped unknown pNext sType %u\n", stype);
    }

    CallbackRecord* callback_record(Callback kind, Va function, Va user) {
        std::lock_guard lock(mutex);
        for (auto& r : callbacks)
            if (r.kind == kind && r.function == function && r.user == user) return &r;
        return &callbacks.emplace_back(CallbackRecord{kind, function, user});
    }

    // ---- handwritten commands -------------------------------------------
    Va dispatch(std::size_t index, Ctx& x);
    Va get_proc(Ctx& x, bool device);
    Va enumerate_extensions(Ctx& x, bool device);
    Va create_instance(Ctx& x, std::size_t index);
    Va create_device(Ctx& x, std::size_t index);
    // Core features the guest is told about beyond the driver's own.
    std::atomic<std::uint64_t> profile_features{};
    void apply_profile(const std::byte* application);
    std::uint64_t reported_features() const;
    bool geometry_pipeline(Ctx& x);
    Va allocate_memory(Ctx& x, std::size_t index);
    Va free_memory(Ctx& x, std::size_t index);
    Va map_memory(Ctx& x, void* device, std::uint64_t memory, std::uint64_t offset, Va output);
    void unmap_memory(void* device, std::uint64_t memory, bool release_record);
    Va create_surface(Ctx& x);
    Va destroy_surface(Ctx& x, std::size_t index);
    void refresh_surface(std::uint64_t surface);
    Va create_swapchain(Ctx& x, std::size_t index);
    Va destroy_swapchain(Ctx& x, std::size_t index);
    Va present_queue(Ctx& x, std::size_t index);
    template <class F> F host(std::string_view name) {
        return reinterpret_cast<F>(host_function(index_of(name)));
    }
    bool prepare_readback(Swapchain& chain, void* queue, std::uint32_t family);
    void release_readback(Swapchain& chain);
    void deliver(Va window, unsigned width, unsigned height, bool bgra, std::span<const std::byte> data);
    void flush_frames();
};

void Ctx::function(std::byte* field, const char* what) {
    if (!rd<Va>(field)) return;
    std::fprintf(stderr, "transmute-win64: vulkan-1.dll: ignoring guest callback %s\n", what);
    wr<Va>(field, 0);
}

void Ctx::next(std::byte* field, bool output) {
    Va g = rd<Va>(field);
    while (g) {
        std::byte head[16];
        if (!fetch(g, head, sizeof head)) break;
        const int type = lookup(rd<std::uint32_t>(head));
        if (type < 0) {
            vk.unknown_stype(rd<std::uint32_t>(head));
            g = rd<Va>(head + 8);
            continue;
        }
        auto* s = copy_structs(g, std::uint16_t(type), 1, output);
        if (!s) break;
        wr(field, s);
        return;
    }
    wr<Va>(field, 0);
}

void Ctx::finish() {
    for (const auto& b : backs) {
        if (b.type < 0) {
            c.memory.write(b.guest, b.host, b.size);
            continue;
        }
        // Copy the structure back, keeping the guest's own pointers.
        const auto& info = struct_table[b.type];
        if (info.count) {
            auto* original = arena.alloc(b.size);
            c.memory.read(b.guest, original, b.size);
            for (std::size_t e = 0; e < b.count; ++e)
                for (std::uint16_t k = 0; k < info.count; ++k) {
                    const auto at = e * info.size + pointer_offsets[info.first + k];
                    std::memcpy(b.host + at, original + at, 8);
                }
        }
        c.memory.write(b.guest, b.host, b.size);
    }
    backs.clear();
}

// ---- guest callbacks -----------------------------------------------------

namespace vulkan_detail {

Ctx* callback_context(Vulkan::Impl& vk) {
    auto* x = current;
    if (!x || &x->vk != &vk) {
        ++vk.dropped;
        return nullptr;
    }
    ++vk.delivered;
    return x;
}

// Writes a self-contained copy of host data into one guest heap block.
struct GuestBlock {
    std::vector<std::byte> bytes;
    std::vector<std::pair<std::size_t, std::size_t>> fixups; // pointer field -> offset in block
    std::size_t put(const void* data, std::size_t n) {
        const auto at = (bytes.size() + 15) & ~std::size_t{15};
        bytes.resize(at + n);
        if (data) std::memcpy(bytes.data() + at, data, n);
        return at;
    }
    std::size_t string(const char* text) {
        if (!text) return SIZE_MAX;
        return put(text, std::strlen(text) + 1);
    }
    void pointer(std::size_t field, std::size_t target) {
        if (target != SIZE_MAX) fixups.emplace_back(field, target);
    }
    Va commit(Ctx& x, VirtualMemory& vm) {
        const auto base = vm.allocate(std::max<std::size_t>(bytes.size(), 16), true);
        if (!base) return 0;
        for (auto [field, target] : fixups) wr<Va>(bytes.data() + field, base + target);
        x.c.memory.write(base, bytes.data(), bytes.size());
        return base;
    }
};

std::uint32_t debug_utils_trampoline(std::uint32_t severity, std::uint32_t types, const std::byte* data, void* user) {
    auto* record = static_cast<Vulkan::Impl::CallbackRecord*>(user);
    auto* x = current;
    if (!x || !data) return 0;
    if (!callback_context(x->vk)) return 0;
    // VkDebugUtilsMessengerCallbackDataEXT and its labels and objects.
    GuestBlock block;
    const auto head = block.put(data, 96);
    wr<Va>(block.bytes.data() + head + 8, 0);
    block.pointer(head + 24, block.string(rd<const char*>(data + 24)));
    block.pointer(head + 40, block.string(rd<const char*>(data + 40)));
    auto labels = [&](std::size_t count_at, std::size_t list_at) {
        const auto count = rd<std::uint32_t>(data + count_at);
        const auto* list = rd<const std::byte*>(data + list_at);
        if (!count || !list) { wr<Va>(block.bytes.data() + head + list_at, 0); return; }
        const auto array = block.put(list, 40 * std::size_t(count));
        block.pointer(head + list_at, array);
        for (std::uint32_t i = 0; i < count; ++i) {
            wr<Va>(block.bytes.data() + array + 40 * i + 8, 0);
            wr<Va>(block.bytes.data() + array + 40 * i + 16, 0);
            block.pointer(array + 40 * i + 16, block.string(rd<const char*>(list + 40 * i + 16)));
        }
    };
    labels(48, 56);
    labels(64, 72);
    {
        const auto count = rd<std::uint32_t>(data + 80);
        const auto* list = rd<const std::byte*>(data + 88);
        if (!count || !list) wr<Va>(block.bytes.data() + head + 88, 0);
        else {
            const auto array = block.put(list, 40 * std::size_t(count));
            block.pointer(head + 88, array);
            for (std::uint32_t i = 0; i < count; ++i) {
                wr<Va>(block.bytes.data() + array + 40 * i + 8, 0);
                wr<Va>(block.bytes.data() + array + 40 * i + 32, 0);
                block.pointer(array + 40 * i + 32, block.string(rd<const char*>(list + 40 * i + 32)));
            }
        }
    }
    // Clear host pointers that were not replaced above.
    for (auto at : {head + 24, head + 40, head + 56, head + 72, head + 88})
        if (std::ranges::none_of(block.fixups, [&](auto f) { return f.first == at; }))
            wr<Va>(block.bytes.data() + at, 0);
    const auto guest = block.commit(*x, x->vk.vm);
    if (!guest) return 0;
    const std::array<Va, 4> args{severity, types, guest, record->user};
    const auto result = x->c.callback(record->function, args);
    x->vk.vm.release(guest);
    return std::uint32_t(result);
}

std::uint32_t debug_report_trampoline(std::uint32_t flags, std::int32_t object_type, std::uint64_t object,
                                      std::uint64_t location, std::int32_t code, const char* prefix,
                                      const char* message, void* user) {
    auto* record = static_cast<Vulkan::Impl::CallbackRecord*>(user);
    auto* x = current;
    if (!x || !callback_context(x->vk)) return 0;
    GuestBlock block;
    const auto p = block.string(prefix ? prefix : "");
    const auto m = block.string(message ? message : "");
    const auto guest = block.commit(*x, x->vk.vm);
    if (!guest) return 0;
    const std::array<Va, 8> args{flags, std::uint32_t(object_type), object, location, std::uint32_t(code),
                                 guest + p, guest + m, record->user};
    const auto result = x->c.callback(record->function, args);
    x->vk.vm.release(guest);
    return std::uint32_t(result);
}

// VkAllocationCallbacks: guest allocators return guest heap memory, which
// the host addresses through the flat window. Outside a guest call (a
// driver thread) the host heap is used and freed by address range.
using AllocatorRecord = Vulkan::Impl::AllocatorRecord;

void* allocation_trampoline(void* user, std::size_t size, std::size_t alignment, std::int32_t scope) {
    auto* record = static_cast<AllocatorRecord*>(user);
    auto* x = current;
    if (!x || !x->flat.base || !callback_context(x->vk)) {
        void* p = nullptr;
        return posix_memalign(&p, std::max<std::size_t>(alignment, sizeof(void*)), size) ? nullptr : p;
    }
    const std::array<Va, 4> args{record->guest[0], size, alignment, std::uint32_t(scope)};
    const auto va = x->c.callback(record->guest[1], args);
    return va ? x->host(va) : nullptr;
}

void free_trampoline(void* user, void* memory) {
    auto* record = static_cast<AllocatorRecord*>(user);
    if (!memory) return;
    auto* x = current;
    const auto flat = x ? x->flat.base : nullptr;
    const auto* p = static_cast<std::byte*>(memory);
    if (!flat || p < flat || p >= flat + flat_span) {
        std::free(memory);
        return;
    }
    if (!callback_context(x->vk)) return; // guest memory outside a guest call: leak
    const std::array<Va, 2> args{record->guest[0], Va(p - flat)};
    x->c.callback(record->guest[3], args);
}

void* reallocation_trampoline(void* user, void* original, std::size_t size, std::size_t alignment, std::int32_t scope) {
    auto* record = static_cast<AllocatorRecord*>(user);
    auto* x = current;
    const auto flat = x ? x->flat.base : nullptr;
    const auto* p = static_cast<std::byte*>(original);
    const bool guest_block = flat && p >= flat && p < flat + flat_span;
    if (!original) return allocation_trampoline(user, size, alignment, scope);
    if (!guest_block) {
        if (!size) { std::free(original); return nullptr; }
        return std::realloc(original, size);
    }
    if (!callback_context(x->vk)) return nullptr;
    const std::array<Va, 5> args{record->guest[0], Va(p - flat), size, alignment, std::uint32_t(scope)};
    const auto va = x->c.callback(record->guest[2], args);
    return va ? x->host(va) : nullptr;
}

void internal_trampoline(AllocatorRecord* record, unsigned slot, std::size_t size, std::int32_t type, std::int32_t scope) {
    auto* x = current;
    if (!record->guest[slot] || !x || !callback_context(x->vk)) return;
    const std::array<Va, 4> args{record->guest[0], size, std::uint32_t(type), std::uint32_t(scope)};
    x->c.callback(record->guest[slot], args);
}
void internal_allocation(void* user, std::size_t size, std::int32_t type, std::int32_t scope) {
    internal_trampoline(static_cast<AllocatorRecord*>(user), 4, size, type, scope);
}
void internal_free(void* user, std::size_t size, std::int32_t type, std::int32_t scope) {
    internal_trampoline(static_cast<AllocatorRecord*>(user), 5, size, type, scope);
}

} // namespace

void Ctx::callback(std::byte* pfn, std::byte* user, Callback kind) {
    const Va function = rd<Va>(pfn);
    if (!function) return;
    auto* record = vk.callback_record(kind, function, rd<Va>(user));
    void* trampoline = kind == Callback::DebugUtils ? reinterpret_cast<void*>(&debug_utils_trampoline)
                                                    : reinterpret_cast<void*>(&debug_report_trampoline);
    wr(pfn, trampoline);
    wr(user, static_cast<void*>(record));
}

const void* Ctx::allocator(unsigned i) {
    const Va g = arg(i);
    if (!g) return nullptr;
    std::array<Va, 6> guest_fns{};
    c.memory.read(g, guest_fns.data(), sizeof guest_fns);
    // Without a flat window the host cannot address guest allocations.
    if (!flat.base || !guest_fns[1] || !guest_fns[2] || !guest_fns[3]) return nullptr;
    std::lock_guard lock(vk.mutex);
    for (auto& r : vk.allocators)
        if (r.guest == guest_fns) return &r.host;
    auto& r = vk.allocators.emplace_back();
    r.guest = guest_fns;
    // VkAllocationCallbacks: pUserData, then five host functions.
    r.host = {&r, reinterpret_cast<void*>(&allocation_trampoline), reinterpret_cast<void*>(&reallocation_trampoline),
              reinterpret_cast<void*>(&free_trampoline), reinterpret_cast<void*>(&internal_allocation),
              reinterpret_cast<void*>(&internal_free)};
    return &r.host;
}

// ---- handwritten commands ------------------------------------------------

namespace vulkan_detail {

std::size_t index_of(std::string_view name) {
    const int i = find_command(name);
    if (i < 0) throw std::logic_error("Vulkan command missing from the generated table");
    return std::size_t(i);
}

// Copy a filtered extension list with the usual count/VK_INCOMPLETE rules.
Va write_extensions(Ctx& x, const std::vector<ExtensionProperties>& list, Va count_va, Va out_va) {
    if (!count_va) return Va(std::uint32_t(-3));
    if (!out_va) {
        x.c.memory.write<std::uint32_t>(count_va, std::uint32_t(list.size()));
        return vk_success;
    }
    const auto capacity = x.c.memory.read<std::uint32_t>(count_va);
    const auto n = std::min<std::size_t>(capacity, list.size());
    if (n) x.c.memory.write(out_va, list.data(), n * sizeof(ExtensionProperties));
    x.c.memory.write<std::uint32_t>(count_va, std::uint32_t(n));
    return n < list.size() ? vk_incomplete : vk_success;
}

ExtensionProperties extension(std::string_view name, std::uint32_t version) {
    ExtensionProperties e{};
    std::memcpy(e.name, name.data(), std::min<std::size_t>(name.size(), 255));
    e.version = version;
    return e;
}

} // namespace

Va Vulkan::Impl::enumerate_extensions(Ctx& x, bool device) {
    // (pLayerName, pCount, pProperties) or (physicalDevice, pLayerName, ...).
    const unsigned base = device ? 1 : 0;
    if (x.arg(base)) return Va(std::uint32_t(vk_error_layer));
    if (!load()) return Va(std::uint32_t(vk_error_initialization));
    using Enumerate = std::int32_t (*)(void*, const char*, std::uint32_t*, ExtensionProperties*);
    using EnumerateGlobal = std::int32_t (*)(const char*, std::uint32_t*, ExtensionProperties*);
    std::uint32_t n = 0;
    std::vector<ExtensionProperties> host;
    if (device) {
        auto fn = reinterpret_cast<Enumerate>(gipa(nullptr, "vkEnumerateDeviceExtensionProperties"));
        if (!fn) fn = reinterpret_cast<Enumerate>(dlsym(library, "vkEnumerateDeviceExtensionProperties"));
        fn(x.handle(0), nullptr, &n, nullptr);
        host.resize(n);
        fn(x.handle(0), nullptr, &n, host.data());
    } else {
        auto fn = reinterpret_cast<EnumerateGlobal>(gipa(nullptr, "vkEnumerateInstanceExtensionProperties"));
        fn(nullptr, &n, nullptr);
        host.resize(n);
        fn(nullptr, &n, host.data());
    }
    host.resize(n);
    std::vector<ExtensionProperties> list;
    for (const auto& e : host) {
        const std::string_view name(e.name, strnlen(e.name, sizeof e.name));
        if (device ? contains(hidden_device, name) : contains(hidden_instance, name)) continue;
        list.push_back(e);
    }
    if (!device) list.push_back(extension("VK_KHR_win32_surface", 6));
    return write_extensions(x, list, x.arg(base + 1), x.arg(base + 2));
}

Va Vulkan::Impl::get_proc(Ctx& x, bool device) {
    const auto name = x.c.narrow(x.arg(1), 256);
    const int index = find_command(name);
    if (index < 0 || contains(hidden_commands, name)) return 0;
    const auto& info = command_table[std::size_t(index)];
    if (!load()) return 0;
    void* handle = x.handle(0);
    static constexpr std::string_view local[]{
        "vkGetInstanceProcAddr", "vkGetDeviceProcAddr", "vkCreateWin32SurfaceKHR",
        "vkGetPhysicalDeviceWin32PresentationSupportKHR", "vkEnumerateInstanceLayerProperties",
        "vkEnumerateDeviceLayerProperties", "vkEnumerateInstanceExtensionProperties",
        "vkEnumerateDeviceExtensionProperties",
    };
    if (device) {
        if (!handle || (info.scope != Scope::Device && name != "vkGetDeviceProcAddr")) return 0;
        if (name != "vkGetDeviceProcAddr" && !host_function(std::size_t(index), nullptr, handle)) return 0;
        return stub(std::size_t(index));
    }
    if (!handle && info.scope != Scope::Global) return 0;
    if (!contains(local, name) && !host_function(std::size_t(index), handle)) return 0;
    return stub(std::size_t(index));
}

Va Vulkan::Impl::create_instance(Ctx& x, std::size_t index) {
    if (!load()) return Va(std::uint32_t(vk_error_incompatible_driver));
    auto* info = const_cast<std::byte*>(static_cast<const std::byte*>(x.in_structs(0, 0, 0)));
    (void)info;
    const Va g = x.arg(0);
    auto* s = x.copy_structs(g, std::uint16_t(Ctx::lookup(1u)), 1, false); // VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO
    if (!s) throw MemoryFault(g, Read);
    apply_profile(rd<const std::byte*>(s + 24)); // pApplicationInfo
    // ppEnabledExtensionNames: VK_KHR_win32_surface becomes the Metal surface.
    const auto count = rd<std::uint32_t>(s + 48);
    auto* names = rd<const char**>(s + 56);
    auto* list = reinterpret_cast<const char**>(x.arena.alloc(8 * (std::size_t(count) + 1)));
    std::uint32_t n = 0;
    bool surface = false;
    for (std::uint32_t i = 0; i < count; ++i) {
        if (!names[i]) continue;
        if (std::string_view(names[i]) == "VK_KHR_win32_surface") {
            if (!surface) list[n++] = "VK_EXT_metal_surface";
            surface = true;
            continue;
        }
        list[n++] = names[i];
    }
    wr(s + 48, n);
    wr(s + 56, list);
    auto fn = reinterpret_cast<std::int32_t (*)(const void*, const void*, void*)>(host_function(index));
    void* instance = nullptr;
    const auto r = fn(s, x.allocator(1), &instance);
    x.finish();
    if (r == vk_success) {
        x.c.memory.write<Va>(x.arg(2), Va(reinterpret_cast<std::uintptr_t>(instance)));
        std::lock_guard lock(mutex);
        instances.push_back(instance);
        ++instance_count;
    }
    return Va(std::uint32_t(r));
}

// ---- reported features ------------------------------------------------------
// VkPhysicalDeviceFeatures members that the guest sees although the driver
// lacks them. They are stripped again before vkCreateDevice, and a pipeline
// with a geometry stage fails with VK_ERROR_FEATURE_NOT_PRESENT. Two sources:
// - Application profiles, keyed on VkApplicationInfo as in GPU drivers, for
//   programs that insist on a feature their shaders do without.
// - TRANSMUTE_VULKAN_PRETEND=geometryShader,... which only measures what a
//   client (DXVK, vkd3d-proton) requires beyond the driver.
struct ApplicationProfile {
    std::string_view application;
    std::uint64_t features;
};
constexpr unsigned geometry_shader = 4;
// Blender 5 refuses a device without geometry shaders, but only uses them
// where VK_KHR_fragment_shader_barycentric is missing. MoltenVK has that.
constexpr ApplicationProfile application_profiles[]{{"Blender",std::uint64_t(1) << geometry_shader}};
constexpr std::string_view core_features[55]{
    "robustBufferAccess", "fullDrawIndexUint32", "imageCubeArray", "independentBlend", "geometryShader",
    "tessellationShader", "sampleRateShading", "dualSrcBlend", "logicOp", "multiDrawIndirect",
    "drawIndirectFirstInstance", "depthClamp", "depthBiasClamp", "fillModeNonSolid", "depthBounds", "wideLines",
    "largePoints", "alphaToOne", "multiViewport", "samplerAnisotropy", "textureCompressionETC2",
    "textureCompressionASTC_LDR", "textureCompressionBC", "occlusionQueryPrecise", "pipelineStatisticsQuery",
    "vertexPipelineStoresAndAtomics", "fragmentStoresAndAtomics", "shaderTessellationAndGeometryPointSize",
    "shaderImageGatherExtended", "shaderStorageImageExtendedFormats", "shaderStorageImageMultisample",
    "shaderStorageImageReadWithoutFormat", "shaderStorageImageWriteWithoutFormat",
    "shaderUniformBufferArrayDynamicIndexing", "shaderSampledImageArrayDynamicIndexing",
    "shaderStorageBufferArrayDynamicIndexing", "shaderStorageImageArrayDynamicIndexing", "shaderClipDistance",
    "shaderCullDistance", "shaderFloat64", "shaderInt64", "shaderInt16", "shaderResourceResidency",
    "shaderResourceMinLod", "sparseBinding", "sparseResidencyBuffer", "sparseResidencyImage2D",
    "sparseResidencyImage3D", "sparseResidency2Samples", "sparseResidency4Samples", "sparseResidency8Samples",
    "sparseResidency16Samples", "sparseResidencyAliased", "variableMultisampleRate", "inheritedQueries"};

static std::uint64_t diagnostic_features() {
    static const std::uint64_t mask = [] {
        std::uint64_t result = 0;
        const char* value = std::getenv("TRANSMUTE_VULKAN_PRETEND");
        std::string_view text = value ? value : "";
        while (!text.empty()) {
            const auto comma = text.find(',');
            const auto name = text.substr(0, comma);
            for (unsigned i = 0; i < std::size(core_features); ++i)
                if (core_features[i] == name) result |= std::uint64_t(1) << i;
            text = comma == text.npos ? std::string_view{} : text.substr(comma + 1);
        }
        if (result)
            std::fprintf(stderr, "transmute-win64: vulkan-1.dll: pretending %d unsupported core features "
                                 "(TRANSMUTE_VULKAN_PRETEND, diagnostics only)\n", std::popcount(result));
        return result;
    }();
    return mask;
}

void Vulkan::Impl::apply_profile(const std::byte* application) {
    // VkApplicationInfo.pApplicationName
    const auto* name = application ? rd<const char*>(application + 16) : nullptr;
    if (!name) return;
    for (const auto& profile : application_profiles) {
        if (profile.application != name || (profile_features.fetch_or(profile.features) & profile.features)) continue;
        std::fprintf(stderr, "transmute-win64: vulkan-1.dll: application profile \"%s\" reports", name);
        for (unsigned i = 0; i < std::size(core_features); ++i)
            if (profile.features >> i & 1) std::fprintf(stderr, " %s", core_features[i].data());
        std::fprintf(stderr, ", which the driver lacks\n");
    }
}

std::uint64_t Vulkan::Impl::reported_features() const { return diagnostic_features() | profile_features.load(); }

template <class Visit> static void each_feature(std::uint64_t mask, Visit visit) {
    for (; mask; mask &= mask - 1) visit(unsigned(std::countr_zero(mask)));
}

// VkGraphicsPipelineCreateInfo: 144 bytes, stageCount at 20, pStages at 24.
// VkPipelineShaderStageCreateInfo: 48 bytes, stage at 20.
bool Vulkan::Impl::geometry_pipeline(Ctx& x) {
    const auto count = std::uint32_t(x.arg(2));
    for (std::uint32_t i = 0; i < count; ++i) {
        const Va info = x.arg(3) + 144ull * i;
        const auto stages = x.c.memory.read<std::uint32_t>(info + 20);
        const auto first = x.c.memory.read<Va>(info + 24);
        for (std::uint32_t s = 0; first && s < stages; ++s)
            if (x.c.memory.read<std::uint32_t>(first + 48ull * s + 20) == 8) return true;
    }
    return false;
}

Va Vulkan::Impl::create_device(Ctx& x, std::size_t index) {
    const Va g = x.arg(1);
    auto* s = x.copy_structs(g, std::uint16_t(Ctx::lookup(3u)), 1, false); // VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO
    if (!s) throw MemoryFault(g, Read);
    if (const auto reported = reported_features()) {
        const auto strip_features = [&](std::byte* features) {
            if (features) each_feature(reported,[&](unsigned i) { wr<std::uint32_t>(features + 4 * i, 0); });
        };
        // pEnabledFeatures at 64, or a VkPhysicalDeviceFeatures2 in the chain.
        strip_features(rd<std::byte*>(s + 64));
        for (auto* next = rd<std::byte*>(s + 8); next; next = rd<std::byte*>(next + 8))
            if (rd<std::uint32_t>(next) == 1000059000u) strip_features(next + 16);
    }
    // VkDeviceCreateInfo: enabledExtensionCount at 48, names at 56.
    const auto count = rd<std::uint32_t>(s + 48);
    auto* names = rd<const char**>(s + 56);
    auto* list = reinterpret_cast<const char**>(x.arena.alloc(8 * (std::size_t(count) + 1)));
    std::uint32_t n = 0;
    bool portability = false;
    for (std::uint32_t i = 0; i < count; ++i) {
        if (!names[i]) continue;
        portability |= std::string_view(names[i]) == "VK_KHR_portability_subset";
        list[n++] = names[i];
    }
    if (!portability) list[n++] = "VK_KHR_portability_subset";
    wr(s + 48, n);
    wr(s + 56, list);
    auto fn = reinterpret_cast<std::int32_t (*)(void*, const void*, const void*, void*)>(host_function(index));
    void* device = nullptr;
    auto r = fn(x.handle(0), s, x.allocator(2), &device);
    if (r == -7 && !portability) { // not exposed: retry without it
        wr(s + 48, n - 1);
        r = fn(x.handle(0), s, x.allocator(2), &device);
    }
    x.finish();
    if (r == vk_success) {
        x.c.memory.write<Va>(x.arg(3), Va(reinterpret_cast<std::uintptr_t>(device)));
        ++device_count;
        std::lock_guard lock(mutex);
        device_gpus[device] = x.handle(0);
    }
    return Va(std::uint32_t(r));
}

Va Vulkan::Impl::allocate_memory(Ctx& x, std::size_t index) {
    const auto result = command_table[index].thunk(x);
    if (std::int32_t(result) != vk_success || !x.arg(3)) return result;
    MemoryRecord record;
    record.device = x.handle(0);
    record.size = x.c.memory.read<std::uint64_t>(x.arg(1) + 16); // VkMemoryAllocateInfo.allocationSize
    const auto handle = x.c.memory.read<std::uint64_t>(x.arg(3));
    std::lock_guard lock(mutex);
    memories[handle] = record;
    return result;
}

Va Vulkan::Impl::free_memory(Ctx& x, std::size_t index) {
    const auto handle = x.arg(1);
    if (handle) unmap_memory(x.handle(0), handle, true);
    return command_table[index].thunk(x);
}

namespace vulkan_detail {

// Host pages of a Vulkan mapping, aliased into flat guest memory. Writes
// go straight to the host pages; the GPU sees them as coherent memory.
class HostFence final : public MemoryFence {
    std::mutex mutex_;
public:
    Key key() const noexcept override { return {Va(reinterpret_cast<std::uintptr_t>(this)), 0}; }
    Va stamp() const noexcept override { return 0; }
    void lock() override { mutex_.lock(); }
    void unlock() noexcept override { mutex_.unlock(); }
};
class HostView final : public MemoryView {
    std::span<std::byte> bytes_;
    mutable HostFence fence_;
public:
    explicit HostView(std::span<std::byte> bytes) : bytes_(bytes) {}
    std::span<std::byte> bytes() const noexcept override { return bytes_; }
    MemoryFence& fence() const noexcept override { return fence_; }
    bool copy_on_write() const noexcept override { return false; }
    Va revision() const noexcept override { return 0; }
    void changed() noexcept override {}
    void flush(std::size_t, std::size_t) override {}
    bool direct_writes() const noexcept override { return true; }
};

// Guest addresses for Vulkan mappings, apart from file views and heaps.
constexpr Va map_window = 0x320000000000, map_limit = 0x3c0000000000;
constexpr Va host_page = 16384;

} // namespace

Va Vulkan::Impl::map_memory(Ctx& x, void* device, std::uint64_t handle, std::uint64_t offset, Va output) {
    std::unique_lock lock(mutex);
    auto it = memories.find(handle);
    if (it == memories.end()) return Va(std::uint32_t(vk_error_map_failed));
    auto& record = it->second;
    if (!record.mapped) {
        lock.unlock();
        using Map = std::int32_t (*)(void*, std::uint64_t, std::uint64_t, std::uint64_t, std::uint32_t, void**);
        auto fn = reinterpret_cast<Map>(host_function(index_of("vkMapMemory")));
        void* pointer = nullptr;
        const auto r = fn(device, handle, 0, whole_size, 0, &pointer);
        if (r != vk_success) return Va(std::uint32_t(r));
        const auto address = reinterpret_cast<std::uintptr_t>(pointer);
        const auto first = address & ~std::uintptr_t(host_page - 1);
        const auto last = (address + std::max<std::uint64_t>(record.size, 1) + host_page - 1) & ~std::uintptr_t(host_page - 1);
        const auto size = std::size_t(last - first);
        auto view = std::make_shared<HostView>(std::span(reinterpret_cast<std::byte*>(first), size));
        lock.lock();
        Va base = 0;
        for (int attempt = 0; attempt < 2 && !base; ++attempt) {
            for (Va at = attempt ? map_window : std::max(next_view, map_window); at < map_limit && size <= map_limit - at;) {
                const auto gap = memory.region(at);
                if (!gap.allocation_base && gap.end - at >= size) {
                    try {
                        memory.map_view(at, Read | Write, view);
                        base = at;
                        break;
                    } catch (const MemoryFault&) {}
                }
                at = (std::max(gap.end, at + host_page) + 0xffff) & ~Va{0xffff};
            }
        }
        if (!base) {
            lock.unlock();
            using Unmap = void (*)(void*, std::uint64_t);
            reinterpret_cast<Unmap>(host_function(index_of("vkUnmapMemory")))(device, handle);
            return Va(std::uint32_t(vk_error_map_failed));
        }
        next_view = base + ((size + 0xffff) & ~Va{0xffff});
        record.view = base;
        record.view_size = size;
        record.pointer = base + (address - first);
        record.mapped = true;
        mapped_bytes += size;
    }
    const auto pointer = record.pointer + offset;
    lock.unlock();
    x.c.memory.write<Va>(output, pointer);
    return vk_success;
}

void Vulkan::Impl::unmap_memory(void* device, std::uint64_t handle, bool release_record) {
    std::unique_lock lock(mutex);
    auto it = memories.find(handle);
    if (it == memories.end()) return;
    const bool mapped = it->second.mapped;
    if (mapped) {
        memory.unmap(it->second.view, it->second.view_size);
        it->second.mapped = false;
    }
    if (release_record) memories.erase(it);
    lock.unlock();
    if (mapped && !release_record) {
        using Unmap = void (*)(void*, std::uint64_t);
        reinterpret_cast<Unmap>(host_function(index_of("vkUnmapMemory")))(device, handle);
    }
}

Va Vulkan::Impl::create_surface(Ctx& x) {
    if (!load()) return Va(std::uint32_t(vk_error_initialization));
    // VkWin32SurfaceCreateInfoKHR: hinstance at 24, hwnd at 32.
    const Va window = x.c.memory.read<Va>(x.arg(1) + 32);
    unsigned width = 0, height = 0;
    if (!present || !present(window, width, height, false, {}) || !width || !height) {
        width = std::max(width, 1u);
        height = std::max(height, 1u);
    }
    void* layer = vulkan_metal::create_layer(width, height);
    if (!layer) return Va(std::uint32_t(vk_error_initialization));
    struct { std::uint32_t stype; std::uint32_t pad; const void* next; std::uint32_t flags; std::uint32_t pad2; const void* layer; }
        info{stype_metal_surface, 0, nullptr, 0, 0, layer};
    using Create = std::int32_t (*)(void*, const void*, const void*, std::uint64_t*);
    auto fn = reinterpret_cast<Create>(gipa(x.handle(0), "vkCreateMetalSurfaceEXT"));
    if (!fn) {
        vulkan_metal::release_layer(layer);
        return Va(std::uint32_t(-7)); // VK_ERROR_EXTENSION_NOT_PRESENT
    }
    std::uint64_t surface = 0;
    const auto r = fn(x.handle(0), &info, x.allocator(2), &surface);
    x.finish();
    if (r != vk_success) {
        vulkan_metal::release_layer(layer);
        return Va(std::uint32_t(r));
    }
    x.c.memory.write<std::uint64_t>(x.arg(3), surface);
    std::lock_guard lock(mutex);
    surfaces[surface] = {window, layer, width, height};
    return vk_success;
}

Va Vulkan::Impl::destroy_surface(Ctx& x, std::size_t index) {
    const auto result = command_table[index].thunk(x);
    std::lock_guard lock(mutex);
    if (auto it = surfaces.find(x.arg(1)); it != surfaces.end()) {
        vulkan_metal::release_layer(it->second.layer);
        surfaces.erase(it);
    }
    return result;
}

// The layer follows the guest window's client area, which MoltenVK
// reports as the surface's current extent.
void Vulkan::Impl::refresh_surface(std::uint64_t handle) {
    std::lock_guard lock(mutex);
    auto it = surfaces.find(handle);
    if (it == surfaces.end() || !present) return;
    unsigned width = 0, height = 0;
    if (!present(it->second.window, width, height, false, {}) || !width || !height) return;
    if (width == it->second.width && height == it->second.height) return;
    it->second.width = width;
    it->second.height = height;
    vulkan_metal::resize_layer(it->second.layer, width, height);
}

Va Vulkan::Impl::create_swapchain(Ctx& x, std::size_t index) {
    // VkSwapchainCreateInfoKHR: surface 24, imageFormat 36, extent 44, usage 56.
    const Va g = x.arg(1);
    auto* s = x.copy_structs(g, std::uint16_t(Ctx::lookup(1000001000u)), 1, false);
    if (!s) throw MemoryFault(g, Read);
    const auto surface = rd<std::uint64_t>(s + 24);
    refresh_surface(surface);
    // Presented frames are copied back into the guest window.
    wr<std::uint32_t>(s + 56, rd<std::uint32_t>(s + 56) | 1u); // VK_IMAGE_USAGE_TRANSFER_SRC_BIT
    auto fn = reinterpret_cast<std::int32_t (*)(void*, const void*, const void*, std::uint64_t*)>(host_function(index));
    std::uint64_t swapchain = 0;
    const auto r = fn(x.handle(0), s, x.allocator(2), &swapchain);
    x.finish();
    if (r == vk_success) {
        x.c.memory.write<std::uint64_t>(x.arg(3), swapchain);
        Swapchain chain;
        chain.surface = surface;
        chain.device = x.handle(0);
        chain.width = rd<std::uint32_t>(s + 44);
        chain.height = rd<std::uint32_t>(s + 48);
        chain.format = rd<std::uint32_t>(s + 36);
        using Images = std::int32_t (*)(void*, std::uint64_t, std::uint32_t*, std::uint64_t*);
        auto images = host<Images>("vkGetSwapchainImagesKHR");
        std::uint32_t count = 0;
        if (images(chain.device, swapchain, &count, nullptr) == vk_success && count) {
            chain.images.resize(count);
            if (images(chain.device, swapchain, &count, chain.images.data()) != vk_success) chain.images.clear();
        }
        std::lock_guard lock(mutex);
        if (auto it = surfaces.find(surface); it != surfaces.end()) chain.window = it->second.window;
        // A retired swapchain keeps presenting until the guest destroys it.
        swapchains[swapchain] = std::move(chain);
    }
    return Va(std::uint32_t(r));
}

Va Vulkan::Impl::destroy_swapchain(Ctx& x, std::size_t index) {
    Swapchain chain;
    {
        std::lock_guard lock(mutex);
        auto it = swapchains.find(x.arg(1));
        if (it != swapchains.end()) {
            chain = std::move(it->second);
            swapchains.erase(it);
        }
    }
    release_readback(chain);
    return command_table[index].thunk(x);
}

void Vulkan::Impl::release_readback(Swapchain& chain) {
    auto& rb = chain.readback;
    if (!chain.device || !rb.pool) return;
    // The presentation engine may still wait on the readback semaphore.
    if (rb.queue) host<std::int32_t (*)(void*)>("vkQueueWaitIdle")(rb.queue);
    using Destroy = void (*)(void*, std::uint64_t, const void*);
    host<Destroy>("vkDestroyCommandPool")(chain.device, rb.pool, nullptr);
    host<Destroy>("vkDestroyBuffer")(chain.device, rb.buffer, nullptr);
    host<Destroy>("vkFreeMemory")(chain.device, rb.memory, nullptr);
    host<Destroy>("vkDestroySemaphore")(chain.device, rb.semaphore, nullptr);
    host<Destroy>("vkDestroyFence")(chain.device, rb.fence, nullptr);
    rb = {};
}

bool Vulkan::Impl::prepare_readback(Swapchain& chain, void* queue, std::uint32_t family) {
    auto& rb = chain.readback;
    if (rb.pool && rb.family == family) {
        rb.queue = queue;
        return true;
    }
    release_readback(chain);
    void* gpu = nullptr;
    {
        std::lock_guard lock(mutex);
        if (auto it = device_gpus.find(chain.device); it != device_gpus.end()) gpu = it->second;
    }
    if (!gpu) return false;
    void* device = chain.device;
    const std::uint64_t bytes = std::uint64_t(chain.width) * chain.height * 4;
    struct Info { std::uint32_t stype, pad; const void* next; std::uint32_t flags, pad2; };
    struct PoolInfo { std::uint32_t stype, pad; const void* next; std::uint32_t flags, family; };
    struct CommandInfo { std::uint32_t stype, pad; const void* next; std::uint64_t pool; std::uint32_t level, count; };
    struct BufferInfo {
        std::uint32_t stype, pad; const void* next; std::uint32_t flags, pad2; std::uint64_t size;
        std::uint32_t usage, sharing, families, pad3; const void* family_list;
    };
    struct Requirements { std::uint64_t size, alignment; std::uint32_t bits, pad; };
    struct AllocateInfo { std::uint32_t stype, pad; const void* next; std::uint64_t size; std::uint32_t type, pad2; };
    struct MemoryProperties {
        std::uint32_t type_count; struct { std::uint32_t flags, heap; } types[32];
        std::uint32_t heap_count; struct { std::uint64_t size; std::uint32_t flags, pad; } heaps[16];
    };
    static_assert(sizeof(BufferInfo) == 56 && sizeof(MemoryProperties) == 520);
    using Create = std::int32_t (*)(void*, const void*, const void*, std::uint64_t*);
    const PoolInfo pool_info{39, 0, nullptr, 2, family}; // RESET_COMMAND_BUFFER
    if (host<Create>("vkCreateCommandPool")(device, &pool_info, nullptr, &rb.pool) != vk_success) return false;
    rb.family = family;
    rb.queue = queue;
    const CommandInfo command_info{40, 0, nullptr, rb.pool, 0, 1};
    using AllocateCommands = std::int32_t (*)(void*, const void*, void**);
    const BufferInfo buffer_info{12, 0, nullptr, 0, 0, bytes, 2, 0, 0, 0, nullptr}; // TRANSFER_DST
    const Info semaphore_info{9, 0, nullptr, 0, 0}, fence_info{8, 0, nullptr, 0, 0};
    static_assert(sizeof(Info) == 24 && sizeof(PoolInfo) == 24 && sizeof(CommandInfo) == 32);
    if (host<AllocateCommands>("vkAllocateCommandBuffers")(device, &command_info, &rb.commands) != vk_success ||
        host<Create>("vkCreateBuffer")(device, &buffer_info, nullptr, &rb.buffer) != vk_success ||
        host<Create>("vkCreateSemaphore")(device, &semaphore_info, nullptr, &rb.semaphore) != vk_success ||
        host<Create>("vkCreateFence")(device, &fence_info, nullptr, &rb.fence) != vk_success) {
        release_readback(chain);
        return false;
    }
    Requirements need{};
    host<void (*)(void*, std::uint64_t, Requirements*)>("vkGetBufferMemoryRequirements")(device, rb.buffer, &need);
    MemoryProperties properties{};
    host<void (*)(void*, MemoryProperties*)>("vkGetPhysicalDeviceMemoryProperties")(gpu, &properties);
    std::uint32_t type = ~0u;
    for (std::uint32_t i = 0; i < properties.type_count && type == ~0u; ++i)
        if ((need.bits >> i & 1) && (properties.types[i].flags & 6) == 6) type = i; // HOST_VISIBLE|COHERENT
    const AllocateInfo allocate{5, 0, nullptr, need.size, type, 0};
    void* mapped = nullptr;
    if (type == ~0u ||
        host<Create>("vkAllocateMemory")(device, &allocate, nullptr, &rb.memory) != vk_success ||
        host<std::int32_t (*)(void*, std::uint64_t, std::uint64_t, std::uint64_t)>("vkBindBufferMemory")(
            device, rb.buffer, rb.memory, 0) != vk_success ||
        host<std::int32_t (*)(void*, std::uint64_t, std::uint64_t, std::uint64_t, std::uint32_t, void**)>(
            "vkMapMemory")(device, rb.memory, 0, whole_size, 0, &mapped) != vk_success) {
        release_readback(chain);
        return false;
    }
    rb.pixels = static_cast<const std::byte*>(mapped);
    return true;
}

Va Vulkan::Impl::present_queue(Ctx& x, std::size_t index) {
    // VkPresentInfoKHR: waitSemaphoreCount 16, pWaitSemaphores 24,
    // swapchainCount 32, pSwapchains 40, pImageIndices 48, pResults 56.
    const Va g = x.arg(1);
    auto* s = x.copy_structs(g, std::uint16_t(Ctx::lookup(1000001001u)), 1, false);
    if (!s) throw MemoryFault(g, Read);
    void* queue = x.handle(0);
    const auto count = rd<std::uint32_t>(s + 32);
    const auto* chains = rd<const std::uint64_t*>(s + 40);
    const auto* indices = rd<const std::uint32_t*>(s + 48);

    QueueRecord owner{};
    {
        std::lock_guard lock(mutex);
        if (auto it = queues.find(queue); it != queues.end()) owner = it->second;
    }
    // Record one copy per window-backed swapchain, ordered after the
    // guest's wait semaphores and before the presentation engine.
    struct Copy { Swapchain* chain; std::uint64_t image; };
    std::vector<Copy> copies;
    if (owner.device && chains && indices) {
        std::lock_guard lock(mutex);
        for (std::uint32_t i = 0; i < count; ++i) {
            auto it = swapchains.find(chains[i]);
            if (it == swapchains.end() || !it->second.window || indices[i] >= it->second.images.size()) continue;
            const auto format = it->second.format;
            if (format != 37 && format != 43 && format != 44 && format != 50) continue; // 8-bit RGBA/BGRA
            copies.push_back({&it->second, it->second.images[indices[i]]});
        }
    }
    std::vector<void*> buffers;
    std::vector<std::uint64_t> fences;
    std::uint64_t signal = 0;
    for (auto& copy : copies) {
        auto& chain = *copy.chain;
        if (!prepare_readback(chain, queue, owner.family)) continue;
        auto& rb = chain.readback;
        struct Begin { std::uint32_t stype, pad; const void* next; std::uint32_t flags, pad2; const void* inherit; };
        static_assert(sizeof(Begin) == 32);
        struct Barrier {
            std::uint32_t stype, pad; const void* next; std::uint32_t src, dst, old_layout, new_layout, src_family,
                dst_family; std::uint64_t image; std::uint32_t aspect, mip, levels, layer, layers, pad2;
        };
        struct Region {
            std::uint64_t offset; std::uint32_t row, height, aspect, mip, layer, layers; std::int32_t origin[3];
            std::uint32_t extent[3];
        };
        static_assert(sizeof(Barrier) == 72 && sizeof(Region) == 56);
        const Begin begin{42, 0, nullptr, 1, 0, nullptr};
        constexpr std::uint32_t present_src = 1000001002, transfer_src = 6;
        const Barrier to_copy{45, 0, nullptr, 0, 0x800, present_src, transfer_src, ~0u, ~0u, copy.image, 1, 0, 1, 0, 1, 0};
        const Barrier back{45, 0, nullptr, 0x800, 0, transfer_src, present_src, ~0u, ~0u, copy.image, 1, 0, 1, 0, 1, 0};
        const Region region{0, 0, 0, 1, 0, 0, 1, {0, 0, 0}, {chain.width, chain.height, 1}};
        struct MemoryBarrier { std::uint32_t stype, pad; const void* next; std::uint32_t src, dst; };
        const MemoryBarrier host_read{46, 0, nullptr, 0x1000, 0x2000};
        using PipelineBarrier = void (*)(void*, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t,
                                         const void*, std::uint32_t, const void*, std::uint32_t, const void*);
        auto barrier = host<PipelineBarrier>("vkCmdPipelineBarrier");
        host<std::int32_t (*)(void*, std::uint32_t)>("vkResetCommandBuffer")(rb.commands, 0);
        if (host<std::int32_t (*)(void*, const void*)>("vkBeginCommandBuffer")(rb.commands, &begin) != vk_success)
            continue;
        barrier(rb.commands, 0x1000, 0x1000, 0, 0, nullptr, 0, nullptr, 1, &to_copy);
        host<void (*)(void*, std::uint64_t, std::uint32_t, std::uint64_t, std::uint32_t, const void*)>(
            "vkCmdCopyImageToBuffer")(rb.commands, copy.image, transfer_src, rb.buffer, 1, &region);
        barrier(rb.commands, 0x1000, 0x2000, 0, 0, nullptr, 0, nullptr, 1, &back);      // BOTTOM_OF_PIPE
        barrier(rb.commands, 0x1000, 0x4000, 0, 1, &host_read, 0, nullptr, 0, nullptr); // HOST
        if (host<std::int32_t (*)(void*)>("vkEndCommandBuffer")(rb.commands) != vk_success) continue;
        buffers.push_back(rb.commands);
        fences.push_back(rb.fence);
        if (!signal) signal = rb.semaphore;
    }
    std::uint32_t submitted = 0;
    if (!buffers.empty()) {
        struct Submit {
            std::uint32_t stype, pad; const void* next; std::uint32_t waits, pad2; const void* wait_list;
            const void* stages; std::uint32_t buffers, pad3; const void* buffer_list; std::uint32_t signals, pad4;
            const void* signal_list;
        };
        static_assert(sizeof(Submit) == 72);
        const auto waits = rd<std::uint32_t>(s + 16);
        std::vector<std::uint32_t> stages(waits, 0x1000); // TRANSFER
        using QueueSubmit = std::int32_t (*)(void*, std::uint32_t, const void*, std::uint64_t);
        auto submit = host<QueueSubmit>("vkQueueSubmit");
        // One fence per submission: every buffer goes in its own batch, the
        // first waits for the guest and the last signals the presenter.
        for (std::size_t i = 0; i < buffers.size(); ++i) {
            const bool first = i == 0, last = i + 1 == buffers.size();
            const Submit info{4, 0, nullptr, first ? waits : 0, 0, first ? rd<const void*>(s + 24) : nullptr,
                              first ? stages.data() : nullptr, 1, 0, &buffers[i], last ? 1u : 0u, 0,
                              last ? &signal : nullptr};
            if (submit(queue, 1, &info, fences[i]) == vk_success) ++submitted;
            else break;
        }
        if (submitted == buffers.size()) {
            wr<std::uint32_t>(s + 16, 1);
            wr(s + 24, &signal);
        } else if (submitted) {
            // A partial chain cannot hand the guest's semaphores on; drain it.
            host<std::int32_t (*)(void*)>("vkQueueWaitIdle")(queue);
            wr<std::uint32_t>(s + 16, 0);
        }
    }
    auto fn = reinterpret_cast<std::int32_t (*)(void*, const void*)>(host_function(index));
    const auto r = fn(queue, s);
    x.finish();
    if (r == vk_success || r == 1000001003) presents += count; // VK_SUBOPTIMAL_KHR
    if (submitted == buffers.size() && submitted) {
        using Wait = std::int32_t (*)(void*, std::uint32_t, const std::uint64_t*, std::uint32_t, std::uint64_t);
        void* device = copies.front().chain->device;
        if (host<Wait>("vkWaitForFences")(device, std::uint32_t(fences.size()), fences.data(), 1,
                                          5'000'000'000ull) == vk_success) {
            host<std::int32_t (*)(void*, std::uint32_t, const std::uint64_t*)>("vkResetFences")(
                device, std::uint32_t(fences.size()), fences.data());
            for (auto& copy : copies) {
                auto& chain = *copy.chain;
                if (!chain.readback.pixels) continue;
                const std::size_t bytes = std::size_t(chain.width) * chain.height * 4;
                deliver(chain.window, chain.width, chain.height, chain.format == 44 || chain.format == 50,
                        {chain.readback.pixels, bytes});
            }
        }
    } else if (submitted) {
        using Wait = std::int32_t (*)(void*, std::uint32_t, const std::uint64_t*, std::uint32_t, std::uint64_t);
        void* device = copies.front().chain->device;
        host<Wait>("vkWaitForFences")(device, submitted, fences.data(), 1, 5'000'000'000ull);
        host<std::int32_t (*)(void*, std::uint32_t, const std::uint64_t*)>("vkResetFences")(device, submitted,
                                                                                         fences.data());
    }
    return Va(std::uint32_t(r));
}

void Vulkan::Impl::deliver(Va window, unsigned width, unsigned height, bool bgra, std::span<const std::byte> data) {
    if (!present) return;
    if (pthread_main_np()) {
        if (present(window, width, height, bgra, data)) ++window_frames;
        return;
    }
    std::lock_guard lock(frame_mutex);
    auto& frame = pending_frames[window];
    frame.width = width;
    frame.height = height;
    frame.bgra = bgra;
    frame.data.assign(data.begin(), data.end());
    frames_waiting.store(true, std::memory_order_release);
}

void Vulkan::Impl::flush_frames() {
    std::map<Va, Frame> frames;
    {
        std::lock_guard lock(frame_mutex);
        frames.swap(pending_frames);
        frames_waiting.store(false, std::memory_order_relaxed);
    }
    for (auto& [window, frame] : frames) {
        unsigned width = frame.width, height = frame.height;
        if (present && present(window, width, height, frame.bgra, frame.data)) ++window_frames;
    }
}

Va Vulkan::Impl::dispatch(std::size_t index, Ctx& x) {
    const auto& command = command_table[index];
    const auto name = command.name;
    calls.fetch_add(1, std::memory_order_relaxed);
    // Recording commands have no loader or presentation overrides.
    if (name.starts_with("vkCmd") && command.thunk) {
        if (auto* fn = host_fns[index].load(std::memory_order_acquire)) {
            x.fn = fn;
            return command.thunk(x);
        }
    }
    if (name == "vkGetInstanceProcAddr") return get_proc(x, false);
    if (name == "vkGetDeviceProcAddr") return get_proc(x, true);
    if (name == "vkEnumerateInstanceExtensionProperties") return enumerate_extensions(x, false);
    if (name == "vkEnumerateDeviceExtensionProperties") return enumerate_extensions(x, true);
    if (name == "vkEnumerateInstanceLayerProperties" || name == "vkEnumerateDeviceLayerProperties") {
        const auto count = x.arg(name == "vkEnumerateInstanceLayerProperties" ? 0 : 1);
        if (count) x.c.memory.write<std::uint32_t>(count, 0);
        return vk_success;
    }
    if (name == "vkGetPhysicalDeviceWin32PresentationSupportKHR") return 1;
    if (name == "vkCreateWin32SurfaceKHR") return create_surface(x);
    if (name == "vkEnumerateInstanceVersion" && !load()) {
        x.c.memory.write<std::uint32_t>(x.arg(0), (1u << 22));
        return vk_success;
    }
    if (!load()) {
        if (name == "vkCreateInstance") return Va(std::uint32_t(vk_error_incompatible_driver));
        throw std::runtime_error("vulkan-1.dll: no host Vulkan driver: " + load_error);
    }
    if (name == "vkCreateInstance") return create_instance(x, index);
    void* fn = host_function(index, nullptr, nullptr);
    if (!fn) throw std::runtime_error(std::string("vulkan-1.dll: host driver lacks ") + std::string(name));
    x.fn = fn;
    if (name == "vkCreateDevice") return create_device(x, index);
    if (name == "vkGetPhysicalDeviceFeatures" || name.starts_with("vkGetPhysicalDeviceFeatures2")) {
        const auto result = command_table[index].thunk(x);
        const Va features = x.arg(1) + (name == "vkGetPhysicalDeviceFeatures" ? 0 : 16);
        if (x.arg(1)) each_feature(reported_features(),[&](unsigned i) {
            x.c.memory.write<std::uint32_t>(features + 4 * i, 1);
        });
        return result;
    }
    if (name == "vkCreateGraphicsPipelines" && (reported_features() >> geometry_shader & 1) && geometry_pipeline(x)) {
        std::fprintf(stderr, "transmute-win64: vulkan-1.dll: refused a pipeline with a geometry shader\n");
        for (std::uint32_t i = 0; i < std::uint32_t(x.arg(2)); ++i) x.c.memory.write<Va>(x.arg(5) + 8ull * i, 0);
        return Va(std::uint32_t(-8)); // VK_ERROR_FEATURE_NOT_PRESENT
    }
    if (name == "vkAllocateMemory") return allocate_memory(x, index);
    if (name == "vkFreeMemory") return free_memory(x, index);
    if (name == "vkMapMemory") return map_memory(x, x.handle(0), x.arg(1), x.arg(2), x.arg(5));
    if (name == "vkMapMemory2" || name == "vkMapMemory2KHR") {
        // VkMemoryMapInfo: flags 16, memory 24, offset 32, size 40.
        const Va info = x.arg(1);
        return map_memory(x, x.handle(0), x.c.memory.read<std::uint64_t>(info + 24),
                          x.c.memory.read<std::uint64_t>(info + 32), x.arg(2));
    }
    if (name == "vkUnmapMemory") {
        unmap_memory(x.handle(0), x.arg(1), false);
        return 0;
    }
    if (name == "vkUnmapMemory2" || name == "vkUnmapMemory2KHR") {
        unmap_memory(x.handle(0), x.c.memory.read<std::uint64_t>(x.arg(1) + 24), false);
        return vk_success;
    }
    if (name == "vkDestroySurfaceKHR") return destroy_surface(x, index);
    if (name == "vkGetPhysicalDeviceSurfaceCapabilitiesKHR") refresh_surface(x.arg(1));
    if (name == "vkGetPhysicalDeviceSurfaceCapabilities2KHR" && x.arg(1))
        refresh_surface(x.c.memory.read<std::uint64_t>(x.arg(1) + 16));
    if (name == "vkCreateSwapchainKHR") return create_swapchain(x, index);
    if (name == "vkDestroySwapchainKHR") return destroy_swapchain(x, index);
    if (name == "vkGetDeviceQueue" || name == "vkGetDeviceQueue2") {
        const auto result = command_table[index].thunk(x);
        const bool second = name == "vkGetDeviceQueue2";
        const Va out = x.arg(second ? 2 : 3);
        // VkDeviceQueueInfo2.queueFamilyIndex at 20.
        const auto family = second ? x.c.memory.read<std::uint32_t>(x.arg(1) + 20) : std::uint32_t(x.arg(1));
        if (const auto queue = out ? x.c.memory.read<Va>(out) : 0) {
            std::lock_guard lock(mutex);
            queues[reinterpret_cast<void*>(queue)] = {x.handle(0), family};
        }
        return result;
    }
    if (name == "vkQueuePresentKHR") return present_queue(x, index);
    if (name == "vkDestroyInstance") {
        const auto result = command_table[index].thunk(x);
        std::lock_guard lock(mutex);
        std::erase(instances, x.handle(0));
        return result;
    }
    if (!command_table[index].thunk) throw std::runtime_error(std::string("vulkan-1.dll: no thunk for ") + std::string(name));
    return command_table[index].thunk(x);
}

// ---- public interface ----------------------------------------------------

Vulkan::Vulkan(Memory& memory, VirtualMemory& vm) : memory_(memory), vm_(vm) {}
Vulkan::~Vulkan() = default;

bool Vulkan::exports(std::string_view name) {
    const int index = find_command(name);
    return index >= 0 && command_table[std::size_t(index)].exported && !contains(hidden_commands, name);
}

std::string Vulkan::driver_path() {
    if (const char* path = std::getenv("TRANSMUTE_MOLTENVK"); path && *path) return path;
    std::uint32_t size = 0;
    _NSGetExecutablePath(nullptr, &size);
    std::string exe(size, '\0');
    if (size && _NSGetExecutablePath(exe.data(), &size) == 0) {
        exe.resize(std::strlen(exe.c_str()));
        std::error_code error;
        const auto beside = std::filesystem::path(exe).parent_path() / "libMoltenVK.dylib";
        if (std::filesystem::exists(beside, error)) return beside.string();
    }
    std::error_code error;
    if (*TRANSMUTE_MOLTENVK_DEFAULT && std::filesystem::exists(TRANSMUTE_MOLTENVK_DEFAULT, error))
        return TRANSMUTE_MOLTENVK_DEFAULT;
    return "libMoltenVK.dylib";
}

void Vulkan::bind(std::function<Va(std::string_view)> register_service) {
    register_service_ = std::move(register_service);
}

void Vulkan::bind_present(Present present) { present_ = std::move(present); }

std::optional<Va> Vulkan::dispatch(std::string_view name, Call& call) {
    const int index = find_command(name);
    if (index < 0) return std::nullopt;
    if (!ready_.load(std::memory_order_acquire)) {
        std::call_once(once_, [this] {
            impl_ = std::make_unique<Impl>(*this);
            ready_.store(true, std::memory_order_release);
        });
    }
    Ctx x(call, *impl_);
    return impl_->dispatch(std::size_t(index), x);
}

bool Vulkan::frames_waiting() const {
    return ready_.load(std::memory_order_acquire) && impl_->frames_waiting.load(std::memory_order_acquire);
}

void Vulkan::flush_frames() { if (ready_.load(std::memory_order_acquire)) impl_->flush_frames(); }

VulkanStats Vulkan::statistics() const {
    VulkanStats s;
    if (!ready_.load(std::memory_order_acquire)) return s;
    s.calls = impl_->calls;
    s.presents = impl_->presents;
    s.window_frames = impl_->window_frames;
    s.mapped_bytes = impl_->mapped_bytes;
    s.callbacks = impl_->delivered;
    s.dropped_callbacks = impl_->dropped;
    s.instances = impl_->instance_count;
    s.devices = impl_->device_count;
    return s;
}

} // namespace transmute::win64
