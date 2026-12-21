#include "win64/graphics/vulkan.hpp"

#include "win64/abi/call.hpp"
#include "win64/runtime/vm.hpp"

#include <dlfcn.h>
#include <mach-o/dyld.h>

#include <algorithm>
#include <array>
#include <atomic>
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
#include <unordered_map>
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
    const char* name;
    Thunk thunk;
    Scope scope;
    bool exported;
};

// Per-thread bump storage for converted structures. Calls nest (a debug
// callback can issue Vulkan calls), so each call restores its mark.
class Arena {
    std::vector<std::unique_ptr<std::byte[]>> chunks_;
    std::vector<std::size_t> sizes_;
    std::size_t chunk_{}, used_{};
public:
    struct Mark { std::size_t chunk, used; };
    Mark mark() const { return {chunk_, used_}; }
    void reset(Mark m) { chunk_ = m.chunk; used_ = m.used; }
    std::byte* alloc(std::size_t n) {
        n = std::max<std::size_t>((n + 15) & ~std::size_t{15}, 16);
        for (;;) {
            if (chunk_ < chunks_.size() && used_ + n <= sizes_[chunk_]) {
                auto* p = chunks_[chunk_].get() + used_;
                used_ += n;
                return p;
            }
            const auto next = chunks_.empty() ? 0 : chunk_ + 1;
            if (next < chunks_.size() && n <= sizes_[next]) {
                chunk_ = next;
                used_ = 0;
                continue;
            }
            const auto size = std::max<std::size_t>(n, std::size_t{1} << 16);
            chunks_.insert(chunks_.begin() + std::ptrdiff_t(next), std::unique_ptr<std::byte[]>(new std::byte[size]));
            sizes_.insert(sizes_.begin() + std::ptrdiff_t(next), size);
            chunk_ = next;
            used_ = 0;
        }
    }
};

thread_local Arena arena;
thread_local Ctx* current = nullptr;

void fix(Ctx& x, std::uint16_t type, std::byte* s, bool out);

// Guest memory is mapped and checked through Memory; with flat guest memory
// an accessible range is handed to the host directly as base + VA.
struct Ctx {
    Call& c;
    Vulkan::Impl& vk;
    void* fn{};
    FlatView flat;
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

    Ctx(Call& call, Vulkan::Impl& impl) : c(call), vk(impl), flat(call.memory.flat()),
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
        for (std::size_t i = 0; i < count; ++i) list[i] = string_ptr(c.memory.read<Va>(g + 8 * i));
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

const std::unordered_map<std::string_view, std::uint16_t>& command_index() {
    static const auto table = [] {
        std::unordered_map<std::string_view, std::uint16_t> map;
        for (std::size_t i = 0; i < command_count; ++i) map.emplace(command_table[i].name, std::uint16_t(i));
        return map;
    }();
    return table;
}

int find_command(std::string_view name) {
    const auto& map = command_index();
    const auto it = map.find(name);
    return it == map.end() ? -1 : it->second;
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

struct Vulkan::Impl {
    Memory& memory;
    VirtualMemory& vm;
    std::function<Va(std::string_view)> register_service;
    Present present;

    std::once_flag loaded;
    void* library{};
    std::string load_error;
    using GetProc = void* (*)(void*, const char*);
    GetProc gipa{}, gdpa{};

    std::array<std::atomic<void*>, command_count> host_fns{};
    std::array<std::atomic<Va>, command_count> stubs{};

    mutable std::mutex mutex;
    std::vector<void*> instances;
    std::vector<std::string> unknown_stypes;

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
    struct Swapchain {
        std::uint64_t surface{};
        void* device{};
        unsigned width{}, height{};
        std::uint32_t format{};
        bool readable{};
    };
    std::map<std::uint64_t, Swapchain> swapchains;

    std::atomic<Va> calls{}, presents{}, window_frames{}, mapped_bytes{}, delivered{}, dropped{};
    std::atomic<Va> instance_count{}, device_count{};

    Impl(Memory& m, VirtualMemory& v) : memory(m), vm(v) {}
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
        const char* name = command_table[index].name;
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
        const auto text = std::to_string(stype);
        if (std::ranges::find(unknown_stypes, text) != unknown_stypes.end()) return;
        unknown_stypes.push_back(text);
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
    Va allocate_memory(Ctx& x, std::size_t index);
    Va free_memory(Ctx& x, std::size_t index);
    Va map_memory(Ctx& x, void* device, std::uint64_t memory, std::uint64_t offset, Va output);
    void unmap_memory(void* device, std::uint64_t memory, bool release_record);
    Va create_surface(Ctx& x);
    Va destroy_surface(Ctx& x, std::size_t index);
    void refresh_surface(std::uint64_t surface);
    Va create_swapchain(Ctx& x, std::size_t index);
    Va present_queue(Ctx& x, std::size_t index);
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
    // ppEnabledExtensionNames: VK_KHR_win32_surface becomes the Metal surface.
    const auto count = rd<std::uint32_t>(s + 48);
    auto* names = rd<const char**>(s + 56);
    auto* list = reinterpret_cast<const char**>(arena.alloc(8 * (std::size_t(count) + 1)));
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

Va Vulkan::Impl::create_device(Ctx& x, std::size_t index) {
    const Va g = x.arg(1);
    auto* s = x.copy_structs(g, std::uint16_t(Ctx::lookup(3u)), 1, false); // VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO
    if (!s) throw MemoryFault(g, Read);
    // VkDeviceCreateInfo: enabledExtensionCount at 48, names at 56.
    const auto count = rd<std::uint32_t>(s + 48);
    auto* names = rd<const char**>(s + 56);
    auto* list = reinterpret_cast<const char**>(arena.alloc(8 * (std::size_t(count) + 1)));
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
        std::lock_guard lock(mutex);
        swapchains[swapchain] = {surface, x.handle(0), rd<std::uint32_t>(s + 44), rd<std::uint32_t>(s + 48),
                                 rd<std::uint32_t>(s + 36), true};
    }
    return Va(std::uint32_t(r));
}

Va Vulkan::Impl::present_queue(Ctx& x, std::size_t index) {
    const auto result = command_table[index].thunk(x);
    const auto r = std::int32_t(result);
    if (r == vk_success || r == 1000001003) { // VK_SUBOPTIMAL_KHR
        // VkPresentInfoKHR.swapchainCount at 32.
        presents += x.c.memory.read<std::uint32_t>(x.arg(1) + 32);
    }
    return result;
}

Va Vulkan::Impl::dispatch(std::size_t index, Ctx& x) {
    const std::string_view name = command_table[index].name;
    ++calls;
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
    if (name == "vkDestroySwapchainKHR") {
        const auto result = command_table[index].thunk(x);
        std::lock_guard lock(mutex);
        swapchains.erase(x.arg(1));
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

Vulkan::Vulkan(Memory& memory, VirtualMemory& vm) : impl_(std::make_unique<Impl>(memory, vm)) {}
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
    impl_->register_service = std::move(register_service);
}

void Vulkan::bind_present(Present present) { impl_->present = std::move(present); }

std::optional<Va> Vulkan::dispatch(std::string_view name, Call& call) {
    const int index = find_command(name);
    if (index < 0) return std::nullopt;
    Ctx x(call, *impl_);
    return impl_->dispatch(std::size_t(index), x);
}

VulkanStats Vulkan::statistics() const {
    VulkanStats s;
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
