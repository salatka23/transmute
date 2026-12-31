#include "win64/runtime/hot_services.hpp"

#include "win64/runtime/crt_math.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>

namespace transmute::win64 {
namespace {

using Op = UserSync::Op;
using Quick = VirtualMemory::Quick;

// Bytes that can be read from here without entering another page. A string
// that ends inside a page must not touch the next one.
Va readable(Va address, Va limit) { return std::min<Va>(limit,page_size - address % page_size); }

constexpr std::size_t block_bytes = 256, copy_bytes = 4096;

// A second guest thread permanently switches the VM to ordered accesses.
// Keep the original load/store rules then. In plain mode check the entire
// span before using any host pointer, including the last partial page.
FlatView direct(GuestThread& t) {
    return t.memory.ordered() ? FlatView{} : t.memory.flat();
}

std::byte* accessible(FlatView view, Va start, Va bytes, std::uint8_t permission) {
    if (!view.base || !bytes || start >= flat_span || bytes > flat_span - start) return nullptr;
    const auto last = (start + bytes - 1) / page_size;
    for (auto page = start / page_size; page <= last; ++page)
        if (!(__atomic_load_n(&view.table[page],__ATOMIC_RELAXED) & permission)) return nullptr;
    return view.base + start;
}

template<class Unit> Unit unit(const std::byte* data, Va index) {
    Unit value;
    std::memcpy(&value,data + index * sizeof(Unit),sizeof(Unit));
    return value;
}

template<class Unit> bool length(Runtime&, GuestThread& t) {
    const auto start = t.argument(0);
    if (start % sizeof(Unit)) return false;
    const auto view = direct(t);
    Va at = start;
    for (;;) {
        const auto bytes = readable(at,page_size);
        const auto* data = accessible(view,at,bytes,fast_read);
        if (!data) break;
        if constexpr (sizeof(Unit) == 1) {
            if (const auto* end = static_cast<const std::byte*>(std::memchr(data,0,bytes))) {
                t.complete(at - start + Va(end - data));
                return true;
            }
        } else {
            for (Va i = 0; i < bytes / sizeof(Unit); ++i)
                if (!unit<Unit>(data,i)) {
                    t.complete((at - start) / sizeof(Unit) + i);
                    return true;
                }
        }
        at += bytes;
    }
    std::array<Unit,block_bytes / sizeof(Unit)> block;
    // The first read is short because most strings are.
    for (Va step = 32;; step = block_bytes) {
        const auto bytes = readable(at,step);
        t.memory.read(at,block.data(),bytes);
        const auto end = block.begin() + bytes / sizeof(Unit);
        const auto found = std::find(block.begin(),end,Unit{});
        if (found != end) {
            t.complete((at - start) / sizeof(Unit) + Va(found - block.begin()));
            return true;
        }
        at += bytes;
    }
}

template<class Unit, bool Counted> bool compare(Runtime&, GuestThread& t) {
    Va a = t.argument(0), b = t.argument(1);
    if ((a | b) % sizeof(Unit)) return false;
    Va left = Counted ? t.argument(2) : ~Va{};
    const auto view = direct(t);
    std::array<std::byte,block_bytes> first, second;
    for (Va step = 32; left; step = block_bytes) {
        auto bytes = readable(b,readable(a,page_size));
        if (left < bytes / sizeof(Unit)) bytes = left * sizeof(Unit);
        const auto* lhs = accessible(view,a,bytes,fast_read);
        const auto* rhs = accessible(view,b,bytes,fast_read);
        if (!lhs || !rhs) {
            bytes = std::min(bytes,step);
            t.memory.read(a,first.data(),bytes);
            t.memory.read(b,second.data(),bytes);
            lhs = first.data();
            rhs = second.data();
        }
        const auto count = bytes / sizeof(Unit);
        for (std::size_t i = 0; i < count; ++i) {
            const auto x = unit<Unit>(lhs,i), y = unit<Unit>(rhs,i);
            if (x != y) {
                // As in Windows and in crt::strings: wcsncmp returns the
                // difference of the units, the others only the order.
                if (Counted && sizeof(Unit) == 2) t.complete(unsigned(x) - unsigned(y));
                else t.complete(x < y ? 0xffffffffu : 1u);
                return true;
            }
            if (!x) { t.complete(0); return true; }
        }
        a += bytes;
        b += bytes;
        left -= count;
    }
    t.complete(0);
    return true;
}

// The whole source is read before the first store, so ranges may overlap.
bool copy(Runtime&, GuestThread& t) {
    const auto to = t.argument(0), from = t.argument(1), bytes = t.argument(2);
    const auto view = direct(t);
    const auto* src = accessible(view,from,bytes,fast_read);
    auto* dst = accessible(view,to,bytes,fast_write);
    if (src && dst) std::memmove(dst,src,bytes);
    else if (bytes) {
        if (bytes > copy_bytes) return false;
        std::array<std::byte,copy_bytes> data;
        t.memory.read(from,data.data(),bytes);
        t.memory.write(to,data.data(),bytes);
    }
    t.complete(to);
    return true;
}
bool fill(Runtime&, GuestThread& t) {
    const auto to = t.argument(0), bytes = t.argument(2);
    if (auto* dst = accessible(direct(t),to,bytes,fast_write))
        std::memset(dst,int(t.argument(1)),bytes);
    else if (bytes) {
        if (bytes > copy_bytes) return false;
        std::array<std::byte,copy_bytes> data;
        std::memset(data.data(),int(t.argument(1)),bytes);
        t.memory.write(to,data.data(),bytes);
    }
    t.complete(to);
    return true;
}
bool compare_bytes(Runtime&, GuestThread& t) {
    const auto a = t.argument(0), b = t.argument(1), bytes = t.argument(2);
    const auto view = direct(t);
    const auto* lhs = accessible(view,a,bytes,fast_read);
    const auto* rhs = accessible(view,b,bytes,fast_read);
    if (lhs && rhs) {
        t.complete(std::uint32_t(std::memcmp(lhs,rhs,bytes)));
        return true;
    }
    if (bytes > copy_bytes) return false;
    std::array<std::byte,copy_bytes> first, second;
    if (bytes) {
        t.memory.read(a,first.data(),bytes);
        t.memory.read(b,second.data(),bytes);
    }
    t.complete(std::uint32_t(std::memcmp(first.data(),second.data(),bytes)));
    return true;
}

} // namespace

template<Op O, bool Zero> bool HotServices::synchronize(Runtime& r, GuestThread& t) {
    Call call(t);
    const auto result = r.threads_.user_sync(O,call);
    if (!t.exited) t.complete(Zero ? 0 : result);
    return true;
}

template<Quick Q> bool HotServices::heap(Runtime& r, GuestThread& t) {
    if (r.heap_locks_.load(std::memory_order_acquire)) return false;
    Call call(t);
    const auto result = r.vm_.quick(Q,call);
    if (result) t.complete(*result);
    return result.has_value();
}

template<bool Fiber, bool Store> bool HotServices::slot(Runtime& r, GuestThread& t) {
    const auto index = unsigned(t.argument(0));
    const auto& live = Fiber ? r.fls_live_ : r.tls_live_;
    if (index >= live.size() || !live[index].load(std::memory_order_acquire)) return false;
    const auto address = Runtime::tls_slot(t.cpu.gs_base,Fiber,index);
    if (Store) {
        t.memory.write(address,t.argument(1));
        t.complete(1);
        return true;
    }
    if (!Fiber) t.memory.write(t.cpu.gs_base + 0x68,0u); // a stored zero is no failure
    t.complete(t.memory.read<Va>(address));
    return true;
}

bool HotServices::process_heap(Runtime&, GuestThread& t) {
    t.complete(VirtualMemory::process_heap);
    return true;
}
bool HotServices::last_error(Runtime&, GuestThread& t) {
    t.complete(t.memory.read<unsigned>(t.cpu.gs_base + 0x68));
    return true;
}
bool HotServices::set_last_error(Runtime&, GuestThread& t) {
    t.memory.write(t.cpu.gs_base + 0x68,unsigned(t.argument(0)));
    t.complete(0);
    return true;
}
bool HotServices::thread_id(Runtime&, GuestThread& t) {
    t.complete(t.memory.read<unsigned>(t.cpu.gs_base + 0x48));
    return true;
}
bool HotServices::counter(Runtime&, GuestThread& t) {
    using namespace std::chrono;
    if (!t.argument(0)) return false;
    t.memory.write<Va>(t.argument(0),Va(duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count()));
    t.complete(1);
    return true;
}
bool HotServices::error_cell(Runtime& r, GuestThread& t) {
    if (!t.errno_cell) {
        Call call(t);
        const auto cell = r.streams_.dispatch("_errno",call,t.cpu.gs_base);
        if (!cell) return false;
        t.errno_cell = *cell;
    }
    t.complete(t.errno_cell);
    return true;
}
bool HotServices::math(Runtime& r, GuestThread& t) {
    Call call(t);
    const auto* service = r.service_index_.find(t.cpu.rip);
    call.msvcrt = call.legacy_crt = service->library == "msvcrt.dll";
    const auto result = crt::math(service->name,call,t,r.streams_);
    if (result) t.complete(*result);
    return result.has_value();
}

Runtime::HotService HotServices::find(std::string_view library, std::string_view name) {
    using Hot = Runtime::HotService;
    struct Entry { std::string_view name; Hot::Handler service; };
    static constexpr Entry system[]{
        {"EnterCriticalSection",synchronize<Op::EnterSection,false>},
        {"LeaveCriticalSection",synchronize<Op::LeaveSection,false>},
        {"TryEnterCriticalSection",synchronize<Op::TryEnterSection,false>},
        {"AcquireSRWLockExclusive",synchronize<Op::AcquireExclusive,false>},
        {"AcquireSRWLockShared",synchronize<Op::AcquireShared,false>},
        {"ReleaseSRWLockExclusive",synchronize<Op::ReleaseExclusive,false>},
        {"ReleaseSRWLockShared",synchronize<Op::ReleaseShared,false>},
        {"TryAcquireSRWLockExclusive",synchronize<Op::TryAcquireExclusive,false>},
        {"TryAcquireSRWLockShared",synchronize<Op::TryAcquireShared,false>},
        {"SleepConditionVariableSRW",synchronize<Op::SleepLock,false>},
        {"SleepConditionVariableCS",synchronize<Op::SleepSection,false>},
        {"WakeConditionVariable",synchronize<Op::WakeOne,false>},
        {"WakeAllConditionVariable",synchronize<Op::WakeAll,false>},
        {"WaitOnAddress",synchronize<Op::WaitAddress,false>},
        {"WakeByAddressSingle",synchronize<Op::WakeAddressOne,false>},
        {"WakeByAddressAll",synchronize<Op::WakeAddressAll,false>},
        {"RtlEnterCriticalSection",synchronize<Op::EnterSection,true>},
        {"RtlLeaveCriticalSection",synchronize<Op::LeaveSection,true>},
        {"RtlAcquireSRWLockExclusive",synchronize<Op::AcquireExclusive,true>},
        {"RtlAcquireSRWLockShared",synchronize<Op::AcquireShared,true>},
        {"RtlReleaseSRWLockExclusive",synchronize<Op::ReleaseExclusive,true>},
        {"RtlReleaseSRWLockShared",synchronize<Op::ReleaseShared,true>},
        {"HeapAlloc",heap<Quick::HeapAlloc>},{"RtlAllocateHeap",heap<Quick::HeapAlloc>},
        {"HeapFree",heap<Quick::HeapFree>},{"RtlFreeHeap",heap<Quick::HeapFree>},
        {"GetProcessHeap",process_heap},
        {"TlsGetValue",slot<false,false>},{"TlsSetValue",slot<false,true>},
        {"FlsGetValue",slot<true,false>},{"FlsSetValue",slot<true,true>},
        {"GetLastError",last_error},{"RtlGetLastWin32Error",last_error},{"SetLastError",set_last_error},
        {"GetCurrentThreadId",thread_id},{"QueryPerformanceCounter",counter},
    };
    static constexpr Entry crt_names[]{
        {"malloc",heap<Quick::Malloc>},{"free",heap<Quick::Free>},{"calloc",heap<Quick::Calloc>},
        {"realloc",heap<Quick::Realloc>},
        {"memcpy",copy},{"memmove",copy},{"memset",fill},{"memcmp",compare_bytes},
        {"strlen",length<std::uint8_t>},{"wcslen",length<std::uint16_t>},
        {"strcmp",compare<std::uint8_t,false>},{"wcscmp",compare<std::uint16_t,false>},
        {"strncmp",compare<std::uint8_t,true>},{"wcsncmp",compare<std::uint16_t,true>},
        {"_errno",error_cell},
    };
    const auto lookup = [&](std::span<const Entry> entries) -> Hot::Handler {
        const auto it = std::ranges::find(entries,name,&Entry::name);
        return it == entries.end() ? nullptr : it->service;
    };
    if (library == "user32.dll" &&
        (name == "PeekMessageW" || name == "PeekMessageA" || name == "GetMessageW" ||
         name == "GetMessageA" || name == "DispatchMessageW" || name == "DispatchMessageA")) {
        return {.ordinary = [](Runtime& r, Call& c, std::string_view op) {
            return r.gui_.dispatch(op,c,true);
        }};
    }
    if ((library == "kernel32.dll" || library == "kernelbase.dll") &&
        (name == "SetFilePointer" || name == "SetFilePointerEx")) {
        return {.ordinary = [](Runtime& r, Call& c, std::string_view op) -> std::optional<Va> {
            if (const auto index = r.process_.standard_stream(c.arg(0))) return r.file_api_.stream(op,c,*index);
            return r.file_api_.dispatch(op,c);
        }};
    }
    if (library == "kernel32.dll" || library == "kernelbase.dll" || library == "ntdll.dll")
        return {.handler = lookup(system)};
    if (library != "ucrtbase.dll" && library != "msvcrt.dll" && !library.starts_with("vcruntime140")) return {};
    if (const auto service = lookup(crt_names)) return {.handler = service};
    if (const auto scalar = crt::bind_scalar(name)) return {.scalar = scalar};
    return {.handler = crt::math_export(name) ? math : nullptr};
}

} // namespace transmute::win64
