#include "win64/runtime/hot_services.hpp"

#include "win64/runtime/crt_ctype.hpp"
#include "win64/runtime/crt_math.hpp"
#include "win64/runtime/crt_numbers.hpp"
#include "win64/runtime/crt_strings.hpp"
#include "win64/runtime/nt_io.hpp"
#include "win64/runtime/text.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstring>
#include <memory>
#include <new>
#include <thread>
#include <utility>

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

// Single-page fast check: caller guarantees `start` and `start + bytes - 1`
// lie within the same 4 KiB page (and `bytes > 0`).
inline std::byte* accessible_page(FlatView view, Va start, std::uint8_t permission) noexcept {
    if (!view.base || start >= flat_span) return nullptr;
    return (__atomic_load_n(&view.table[start >> 12],__ATOMIC_RELAXED) & permission) == permission
        ? view.base + start : nullptr;
}

std::byte* accessible(FlatView view, Va start, Va bytes, std::uint8_t permission) {
    if (!view.base || !bytes || start >= flat_span || bytes > flat_span - start) return nullptr;
    const auto last = (start + bytes - 1) / page_size;
    for (auto page = start / page_size; page <= last; ++page)
        if ((__atomic_load_n(&view.table[page],__ATOMIC_RELAXED) & permission) != permission) return nullptr;
    return view.base + start;
}

template<class T> T fast_read_val(GuestThread& t, Va address) {
    const auto view = direct(t);
    const std::byte* p = (address & (page_size - 1)) <= page_size - sizeof(T)
        ? accessible_page(view,address,fast_read)
        : accessible(view,address,sizeof(T),fast_read);
    if (p) [[likely]] {
        T value;
        std::memcpy(&value,p,sizeof(T));
        return value;
    }
    return t.memory.read<T>(address);
}

template<class T> void fast_write_val(GuestThread& t, Va address, const T& value) {
    const auto view = direct(t);
    std::byte* p = (address & (page_size - 1)) <= page_size - sizeof(T)
        ? accessible_page(view,address,fast_write)
        : accessible(view,address,sizeof(T),fast_write);
    if (p) [[likely]] {
        std::memcpy(p,&value,sizeof(T));
        return;
    }
    t.memory.write(address,value);
}

template<class Unit> Unit unit(const std::byte* data, Va index) {
    Unit value;
    std::memcpy(&value,data + index * sizeof(Unit),sizeof(Unit));
    return value;
}

template<class Unit, bool Bounded> bool length(Runtime&, GuestThread& t) {
    const auto start = t.argument(0);
    if (start % sizeof(Unit)) return false;
    Va left = Bounded ? t.argument(1) : ~Va{};
    if (!left) { t.complete(0); return true; }
    const auto view = direct(t);
    Va at = start;
    while (left) {
        auto bytes = readable(at,page_size);
        if (left < bytes / sizeof(Unit)) bytes = left * sizeof(Unit);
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
        left -= bytes / sizeof(Unit);
    }
    if (!left) { t.complete((at - start) / sizeof(Unit)); return true; }
    std::array<Unit,block_bytes / sizeof(Unit)> block;
    // The first read is short because most strings are.
    for (Va step = 32; left; step = block_bytes) {
        auto bytes = readable(at,step);
        if (left < bytes / sizeof(Unit)) bytes = left * sizeof(Unit);
        t.memory.read(at,block.data(),bytes);
        const auto count = bytes / sizeof(Unit);
        const auto end = block.begin() + count;
        const auto found = std::find(block.begin(),end,Unit{});
        if (found != end) {
            t.complete((at - start) / sizeof(Unit) + Va(found - block.begin()));
            return true;
        }
        at += bytes;
        left -= count;
    }
    t.complete((at - start) / sizeof(Unit));
    return true;
}

template<class Unit, bool Counted, bool SignExtend>
[[gnu::noinline]] bool compare_slow(GuestThread& t, Va a, Va b, Va left) {
    std::array<std::byte,block_bytes> first, second;
    for (Va step = 32; left; step = block_bytes) {
        auto bytes = readable(b,readable(a,page_size));
        if (left < bytes / sizeof(Unit)) bytes = left * sizeof(Unit);
        bytes = std::min(bytes,step);
        t.memory.read(a,first.data(),bytes);
        t.memory.read(b,second.data(),bytes);
        const auto count = bytes / sizeof(Unit);
        for (std::size_t i = 0; i < count; ++i) {
            const auto x = unit<Unit>(first.data(),i), y = unit<Unit>(second.data(),i);
            if (x != y) {
                if constexpr (SignExtend) t.complete(x < y ? ~Va{} : Va{1});
                else if (Counted && sizeof(Unit) == 2) t.complete(unsigned(x) - unsigned(y));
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

template<class Unit, bool Counted, bool SignExtend = false> bool compare(Runtime&, GuestThread& t) {
    Va a = t.argument(0), b = t.argument(1);
    if ((a | b) % sizeof(Unit)) return false;
    Va left = Counted ? t.argument(2) : ~Va{};
    const auto view = direct(t);
    while (left) {
        auto bytes = readable(b,readable(a,page_size));
        if (left < bytes / sizeof(Unit)) bytes = left * sizeof(Unit);
        const auto* lhs = accessible_page(view,a,fast_read);
        const auto* rhs = lhs ? accessible_page(view,b,fast_read) : nullptr;
        if (!rhs) [[unlikely]] return compare_slow<Unit,Counted,SignExtend>(t,a,b,left);
        const auto count = bytes / sizeof(Unit);
        std::size_t i = 0;
        if constexpr (sizeof(Unit) == 1) {
            while (i + 8 <= count) {
                std::uint64_t w1, w2;
                std::memcpy(&w1,lhs + i,8);
                std::memcpy(&w2,rhs + i,8);
                const std::uint64_t diff = w1 ^ w2;
                const std::uint64_t zero = (w1 - 0x0101010101010101ULL) & ~w1 & 0x8080808080808080ULL;
                const std::uint64_t hit = diff | zero;
                if (hit) {
                    // Lowest set bit of (diff | zero) identifies the exact first
                    // differing or NUL byte in little-endian lane order.
                    const unsigned shift = static_cast<unsigned>(std::countr_zero(hit)) & ~7u;
                    const unsigned x = static_cast<unsigned>((w1 >> shift) & 0xffu);
                    const unsigned y = static_cast<unsigned>((w2 >> shift) & 0xffu);
                    if (x != y) {
                        if constexpr (SignExtend) t.complete(x < y ? ~Va{} : Va{1});
                        else t.complete(x < y ? 0xffffffffu : 1u);
                    } else {
                        t.complete(0);
                    }
                    return true;
                }
                i += 8;
            }
        }
        for (; i < count; ++i) {
            const auto x = unit<Unit>(lhs,i), y = unit<Unit>(rhs,i);
            if (x != y) {
                // As in Windows and in crt::strings: wcsncmp returns the
                // difference of the units, strcoll/wcscoll sign-extend -1,
                // and the others return 0xffffffffu or 1u.
                if constexpr (SignExtend) t.complete(x < y ? ~Va{} : Va{1});
                else if (Counted && sizeof(Unit) == 2) t.complete(unsigned(x) - unsigned(y));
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

template<bool Counted> bool compare_icase(Runtime&, GuestThread& t) {
    Va a = t.argument(0), b = t.argument(1);
    if (!a || !b) return false;
    Va left = Counted ? t.argument(2) : ~Va{};
    if (Counted && (left >> 31)) return false; // ordinary path reports EINVAL/_NLSCMPERROR
    const auto view = direct(t);
    std::array<std::byte,block_bytes> first, second;
    auto fold = [](unsigned x) -> unsigned { return (x - 'A' <= 'Z' - 'A') ? x + 32 : x; };
    for (Va step = 32; left; step = block_bytes) {
        auto bytes = readable(b,readable(a,page_size));
        if (left < bytes) bytes = left;
        const auto* lhs = accessible_page(view,a,fast_read);
        const auto* rhs = lhs ? accessible_page(view,b,fast_read) : nullptr;
        if (!rhs) {
            bytes = std::min(bytes,step);
            t.memory.read(a,first.data(),bytes);
            t.memory.read(b,second.data(),bytes);
            lhs = first.data();
            rhs = second.data();
        }
        std::size_t i = 0;
        while (i + 8 <= bytes) {
            std::uint64_t w1, w2;
            std::memcpy(&w1,lhs + i,8);
            std::memcpy(&w2,rhs + i,8);
            if (w1 != w2) break;
            if (((w1 - 0x0101010101010101ULL) & ~w1 & 0x8080808080808080ULL) != 0) {
                t.complete(0);
                return true;
            }
            i += 8;
        }
        for (; i < bytes; ++i) {
            const unsigned x = fold(std::to_integer<unsigned char>(lhs[i]));
            const unsigned y = fold(std::to_integer<unsigned char>(rhs[i]));
            if (x != y) { t.complete(x - y); return true; }
            if (!x) { t.complete(0); return true; }
        }
        a += bytes;
        b += bytes;
        left -= bytes;
    }
    t.complete(0);
    return true;
}

bool find_byte(Runtime&, GuestThread& t) {
    Va at = t.argument(0);
    const auto needle = static_cast<unsigned char>(t.argument(1));
    Va left = t.argument(2);
    const auto view = direct(t);
    std::array<std::byte,block_bytes> block;
    while (left) {
        auto bytes = readable(at,page_size);
        if (left < bytes) bytes = left;
        const auto* data = accessible(view,at,bytes,fast_read);
        if (!data) {
            bytes = std::min<Va>(bytes,block.size());
            t.memory.read(at,block.data(),bytes);
            data = block.data();
        }
        if (const auto* hit = static_cast<const std::byte*>(std::memchr(data,needle,bytes))) {
            t.complete(at + Va(hit - data));
            return true;
        }
        at += bytes;
        left -= bytes;
    }
    t.complete(0);
    return true;
}

template<class Unit, bool Last> bool find_char(Runtime&, GuestThread& t) {
    Va at = t.argument(0);
    if (at % sizeof(Unit)) return false;
    const auto sought = static_cast<Unit>(t.argument(1));
    const auto view = direct(t);
    Va found = 0;
    std::array<Unit,block_bytes / sizeof(Unit)> block;
    for (Va step = 64;; step = block_bytes) {
        auto bytes = readable(at,page_size);
        const auto* data = accessible(view,at,bytes,fast_read);
        if (!data) {
            bytes = std::min(bytes,step);
            t.memory.read(at,block.data(),bytes);
            data = reinterpret_cast<const std::byte*>(block.data());
        }
        if constexpr (sizeof(Unit) == 1) {
            const auto* nul = static_cast<const std::byte*>(std::memchr(data,0,bytes));
            const auto span = nul ? std::size_t(nul - data) : std::size_t(bytes);
            if (!sought) {
                if (nul) { t.complete(at + span); return true; }
            } else if constexpr (!Last) {
                if (const auto* hit = static_cast<const std::byte*>(std::memchr(data,sought,span))) {
                    t.complete(at + Va(hit - data));
                    return true;
                }
                if (nul) { t.complete(0); return true; }
            } else {
                for (std::size_t i = span; i-- > 0;) {
                    if (std::to_integer<std::uint8_t>(data[i]) == sought) { found = at + i; break; }
                }
                if (nul) { t.complete(found); return true; }
            }
        } else {
            const auto count = bytes / sizeof(Unit);
            for (std::size_t i = 0; i < count; ++i) {
                const auto v = unit<Unit>(data,i);
                if (v == sought) {
                    found = at + i * sizeof(Unit);
                    if constexpr (!Last) { t.complete(found); return true; }
                }
                if (!v) { t.complete(found); return true; }
            }
        }
        at += bytes;
    }
}

bool copy_string(Runtime&, GuestThread& t) {
    const auto dst = t.argument(0), src = t.argument(1);
    const auto view = direct(t);
    if (!view.base) return false;
    Va at = src;
    Va total = 0;
    for (;;) {
        const auto bytes = readable(at,page_size);
        const auto* data = accessible(view,at,bytes,fast_read);
        if (!data) return false;
        if (const auto* nul = static_cast<const std::byte*>(std::memchr(data,0,bytes))) {
            total += Va(nul - data) + 1;
            break;
        }
        total += bytes;
        at += bytes;
        if (total > (1u << 24)) return false;
    }
    const auto* s = accessible(view,src,total,fast_read);
    auto* d = accessible(view,dst,total,fast_write);
    if (!s || !d) return false;
    std::memmove(d,s,total);
    t.complete(dst);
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

// Repeated integer callbacks from the same suspended call. The caller is
// immutable, including SIMD/x87 state. Install the bridge only while guest
// code is running and leave the faulting CPU intact on an escaping unwind.
struct Comparator {
    GuestThread& thread;
    Va target, context;
    bool with_context;
    const Cpu caller = thread.cpu;
    const GuestThread::CallbackFrame frame{
        thread.entry_context(target,{}).gpr[Rsp],caller,thread.bridge,false};

    void start(Va lhs, Va rhs) const {
        // A previous callback may have overwritten the token, changed page
        // permissions or started another thread. Never cache a host pointer.
        fast_write_val(thread,frame.sp,return_pc);
        auto& cpu = thread.cpu;
        cpu.gpr[Rsp] = frame.sp;
        cpu.rip = target;
        if (with_context) {
            cpu.gpr[Rcx] = context;
            cpu.gpr[Rdx] = lhs;
            cpu.gpr[R8] = rhs;
        } else {
            cpu.gpr[Rcx] = lhs;
            cpu.gpr[Rdx] = rhs;
        }
        ++thread.callbacks;
    }

    std::int32_t operator()(Va lhs, Va rhs) const {
        // Keep USER lock handoff and exception-handler TF rules in Call.
        if (active_callout || thread.exception_depth) {
            const std::array args{context,lhs,rhs};
            return std::int32_t(Call(thread).callback(target,std::span(args).subspan(!with_context)));
        }
        start(lhs,rhs);
        struct Restore {
            GuestThread& thread;
            const GuestThread::CallbackFrame* previous;
            ~Restore() { thread.bridge = previous; }
        } restore{thread,thread.bridge};
        thread.bridge = &frame;
        const auto result = thread.enter(thread.cpu);
        if (!thread.exited) thread.cpu = caller;
        return std::int32_t(result);
    }
};

// While a run is live the JIT can consume a result and start another
// comparison without reentering Engine::step. The continuation may only
// update local indices and choose the next pair, never call guest code.
struct ComparisonRun {
    static thread_local ComparisonRun* active;
    ComparisonRun* previous = active;
    const Comparator& compare;
    Va lhs, rhs;
    bool done{};
    void* state;
    bool (*advance)(void*,std::int32_t,Va&,Va&);

    template<class Next>
    ComparisonRun(const Comparator& cmp, Va a, Va b, Next& next)
        : compare(cmp), lhs(a), rhs(b), state(&next),
          advance([](void* state, std::int32_t order, Va& lhs, Va& rhs) {
              return (*static_cast<Next*>(state))(order,lhs,rhs);
          }) { active = this; }
    ~ComparisonRun() { active = previous; }

    template<class Next>
    static void run(const Comparator& cmp, Va a, Va b, Next next) {
        ComparisonRun run(cmp,a,b,next);
        for (;;) {
            const auto result = cmp(run.lhs,run.rhs);
            // A chain can end before or after consuming this result. The
            // interpreter and unchained returns always advance here.
            if (cmp.thread.exited || run.done || !next(result,run.lhs,run.rhs)) return;
        }
    }
};
thread_local ComparisonRun* ComparisonRun::active{};

// Bounds-checked introsort with natural ascending/descending fast paths.
// Every index remains strictly inside [0, count), and every comparator call
// passes addresses inside [base, base + count * width), so even an
// inconsistent or reentrant guest comparator cannot corrupt out-of-bounds
// memory or loop forever.
template<bool WithContext> bool sort_array(Runtime&, GuestThread& t) {
    Call call(t);
    const auto base = call.arg(0), count = call.arg(1), width = call.arg(2), comparator = call.arg(3);
    if (count < 2) { t.complete(0); return true; }
    if (!width || !base || !comparator || count > (UINT64_MAX - base) / width) return false;
    const auto context = WithContext ? call.arg(4) : 0;

    const Comparator compare{t,comparator,context,WithContext};
    auto cmp = [&](Va a, Va b) { return compare(base + a * width,base + b * width); };
    auto less = [&](Va a, Va b) -> bool { return cmp(a,b) < 0; };

    auto swap_elem = [&](Va a, Va b) {
        if (a == b) return;
        const auto p1 = base + a * width, p2 = base + b * width;
        const auto view = direct(t);
        auto* d1 = accessible(view,p1,width,fast_read | fast_write);
        auto* d2 = accessible(view,p2,width,fast_read | fast_write);
        if (d1 && d2) {
            if (width == 8) {
                std::uint64_t u1, u2;
                std::memcpy(&u1,d1,8); std::memcpy(&u2,d2,8);
                std::memcpy(d1,&u2,8); std::memcpy(d2,&u1,8);
                return;
            }
            if (width == 4) {
                std::uint32_t u1, u2;
                std::memcpy(&u1,d1,4); std::memcpy(&u2,d2,4);
                std::memcpy(d1,&u2,4); std::memcpy(d2,&u1,4);
                return;
            }
            std::array<std::byte,256> tmp;
            for (Va done = 0; done < width;) {
                const auto part = std::min<Va>(tmp.size(),width - done);
                std::memcpy(tmp.data(),d1 + done,part);
                std::memcpy(d1 + done,d2 + done,part);
                std::memcpy(d2 + done,tmp.data(),part);
                done += part;
            }
            return;
        }
        std::array<std::byte,4096> left, right;
        for (Va done = 0; done < width;) {
            const auto part = std::min<Va>(left.size(),width - done);
            t.memory.read(p1 + done,left.data(),part);
            t.memory.read(p2 + done,right.data(),part);
            t.memory.write(p2 + done,left.data(),part);
            t.memory.write(p1 + done,right.data(),part);
            done += part;
        }
    };

    // Detect already-sorted or strictly reverse-sorted runs in O(N).
    // Random inputs exit after ~1.7 comparisons on average.
    bool descending = false, sorted = true;
    const auto last = base + (count-1)*width;
    ComparisonRun::run(compare,base,base+width,[&](std::int32_t order, Va& lhs, Va& rhs) {
        if (lhs == base) descending = order > 0;
        else if ((order > 0) != descending) {
            sorted = false;
            return false;
        }
        if (rhs == last) return false;
        lhs = rhs;
        rhs += width;
        return true;
    });
    if (t.exited) return true;
    if (sorted) {
        if (descending) {
            if (auto* arr = accessible(direct(t),base,count * width,fast_read | fast_write)) {
                if (width == 8) {
                    for (Va l = 0, r = count - 1; l < r; ++l, --r) {
                        std::uint64_t u1, u2;
                        std::memcpy(&u1,arr + l * 8,8);
                        std::memcpy(&u2,arr + r * 8,8);
                        std::memcpy(arr + l * 8,&u2,8);
                        std::memcpy(arr + r * 8,&u1,8);
                    }
                } else if (width == 4) {
                    for (Va l = 0, r = count - 1; l < r; ++l, --r) {
                        std::uint32_t u1, u2;
                        std::memcpy(&u1,arr + l * 4,4);
                        std::memcpy(&u2,arr + r * 4,4);
                        std::memcpy(arr + l * 4,&u2,4);
                        std::memcpy(arr + r * 4,&u1,4);
                    }
                } else {
                    std::array<std::byte,256> tmp;
                    for (Va l = 0, r = count - 1; l < r; ++l, --r) {
                        auto* d1 = arr + l * width;
                        auto* d2 = arr + r * width;
                        for (Va done = 0; done < width;) {
                            const auto part = std::min<Va>(tmp.size(),width - done);
                            std::memcpy(tmp.data(),d1 + done,part);
                            std::memcpy(d1 + done,d2 + done,part);
                            std::memcpy(d2 + done,tmp.data(),part);
                            done += part;
                        }
                    }
                }
            } else {
                for (Va l = 0, r = count - 1; l < r; ++l, --r) swap_elem(l,r);
            }
        }
        t.complete(0);
        return true;
    }

    // Guest comparisons are much more expensive than moving indices.
    // Merge original positions, keeping every comparator argument inside
    // the guest array. Bound host scratch to 2 MiB per sort and retain the
    // in-place algorithm for small/huge arrays and allocation failure.
    using Index = std::uint32_t;
    if (count >= 32 && count <= (1u << 18)) {
        const auto n = Index(count);
        if (std::unique_ptr<Index[]> work{new (std::nothrow) Index[2 * n]}) {
            auto* order = work.get();
            auto* next = order + n;
            // Write sorted pairs directly. This first merge pass needs no
            // identity array and can chain across every pair boundary.
            Index pair = 0;
            ComparisonRun::run(compare,base+width,base,[&](std::int32_t result, Va& lhs, Va& rhs) {
                order[pair] = pair + (result < 0);
                order[pair+1] = pair + (result >= 0);
                pair += 2;
                if (pair+1 >= n) return false;
                rhs = base + pair*width;
                lhs = rhs + width;
                return true;
            });
            if (t.exited) return true;
            if (pair < n) order[pair] = pair;
            for (Index step = 2; step < n; step *= 2) {
                // One callback run per pass, including the boundary and
                // galloping probes. The continuation touches only private
                // indices. No guest array access until all passes complete.
                enum class Test { Boundary, Head, Span };
                Test test = Test::Boundary;
                Index lo = 0, mid = step, hi = std::min(n,2*step);
                Index a = lo, b = mid, out = lo;
                Index streak = 0, previous = 0, repeats = 0, span = 0;
                bool side = false, alternating = false, right = false;
                const auto item = [&](Index i) { return base + order[i]*width; };
                const auto take_one = [&](bool from_right) {
                    next[out++] = from_right ? order[b++] : order[a++];
                    if (side != from_right) {
                        repeats = streak == previous ? repeats + 1 : 0;
                        previous = std::exchange(streak,0);
                        side = from_right;
                    }
                    ++streak;
                    alternating = repeats >= 2 && streak >= 2 && streak == previous;
                    if (alternating || streak == 8) {
                        span = streak;
                        right = side;
                    }
                };
                ComparisonRun::run(compare,item(mid),item(mid-1),[&](std::int32_t result, Va& lhs, Va& rhs) {
                    if (test == Test::Boundary) {
                        if (result >= 0) {
                            std::copy(order+lo,order+hi,next+lo);
                            a = mid;
                            b = hi;
                        }
                    } else if (test == Test::Head) {
                        take_one(result < 0);
                    } else if ((result < 0) == right) {
                        // Only the endpoint comparison proves that the
                        // entire span can be copied, including equal keys.
                        auto& at = right ? b : a;
                        std::copy_n(order+at,span,next+out);
                        at += span;
                        out += span;
                        if (!alternating) {
                            streak += span;
                            span *= 2;
                        }
                    } else span = 0;

                    while (a < mid && b < hi) {
                        if (span) {
                            if (alternating) right = !right;
                            if (span <= (right ? hi-b : mid-a)) {
                                test = Test::Span;
                                lhs = item(right ? b+span-1 : b);
                                rhs = item(right ? a : a+span-1);
                                return true;
                            }
                            span = 0;
                        }
                        if (alternating) {
                            repeats = previous = streak = 0;
                            alternating = false;
                        }
                        // A failed boundary test already ordered this pair.
                        if (a+1 == mid && b == mid) { take_one(true); continue; }
                        test = Test::Head;
                        lhs = item(b);
                        rhs = item(a);
                        return true;
                    }
                    if (a < mid) std::copy(order+a,order+mid,next+out);
                    if (b < hi) std::copy(order+b,order+hi,next+out);
                    lo = hi;
                    if (n-lo <= step) {
                        std::copy(order+lo,order+n,next+lo);
                        return false;
                    }
                    mid = lo + step;
                    hi = std::min(n,mid+step);
                    a = out = lo;
                    b = mid;
                    streak = previous = repeats = span = 0;
                    side = alternating = false;
                    test = Test::Boundary;
                    lhs = item(mid);
                    rhs = item(mid-1);
                    return true;
                });
                if (t.exited) return true;
                std::swap(order,next);
            }
            // Even inconsistent comparisons produce a permutation. Apply
            // each cycle in place, rechecking permissions after callbacks.
            if (auto* arr = accessible(direct(t),base,count * width,fast_read | fast_write)) {
                if (width == 8) {
                    for (Index i = 0; i < n; ++i) {
                        if (order[i] == i) continue;
                        std::uint64_t saved;
                        std::memcpy(&saved,arr + Va(i) * 8,8);
                        Index at = i;
                        while (order[at] != i) {
                            const auto from = std::exchange(order[at],at);
                            std::memcpy(arr + Va(at) * 8,arr + Va(from) * 8,8);
                            at = from;
                        }
                        std::memcpy(arr + Va(at) * 8,&saved,8);
                        order[at] = at;
                    }
                } else if (width == 4) {
                    for (Index i = 0; i < n; ++i) {
                        if (order[i] == i) continue;
                        std::uint32_t saved;
                        std::memcpy(&saved,arr + Va(i) * 4,4);
                        Index at = i;
                        while (order[at] != i) {
                            const auto from = std::exchange(order[at],at);
                            std::memcpy(arr + Va(at) * 4,arr + Va(from) * 4,4);
                            at = from;
                        }
                        std::memcpy(arr + Va(at) * 4,&saved,4);
                        order[at] = at;
                    }
                } else {
                    std::array<std::byte,256> tmp;
                    for (Index i = 0; i < n; ++i) {
                        auto at = i;
                        while (order[at] != i) {
                            const auto from = std::exchange(order[at],at);
                            auto* d1 = arr + Va(at) * width;
                            auto* d2 = arr + Va(from) * width;
                            for (Va done = 0; done < width;) {
                                const auto part = std::min<Va>(tmp.size(),width - done);
                                std::memcpy(tmp.data(),d1 + done,part);
                                std::memcpy(d1 + done,d2 + done,part);
                                std::memcpy(d2 + done,tmp.data(),part);
                                done += part;
                            }
                            at = from;
                        }
                        order[at] = at;
                    }
                }
            } else {
                for (Index i = 0; i < n; ++i) {
                    auto at = i;
                    while (order[at] != i) {
                        const auto from = std::exchange(order[at],at);
                        swap_elem(at,from);
                        at = from;
                    }
                    order[at] = at;
                }
            }
            t.complete(0);
            return true;
        }
    }

    auto insertion = [&](Va lo, Va hi) {
        for (Va i = lo + 1; i < hi && !t.exited; ++i) {
            for (Va j = i; j > lo; --j) {
                const bool unordered = less(j,j - 1);
                if (t.exited) return;
                if (!unordered) break;
                swap_elem(j,j - 1);
            }
        }
    };

    auto heapsort = [&](Va lo, Va hi) {
        const Va n = hi - lo;
        auto sift = [&](Va root, Va len) {
            while (root < len / 2) {
                Va child = root * 2 + 1;
                if (child + 1 < len) {
                    const bool right_larger = less(lo + child,lo + child + 1);
                    if (t.exited) return;
                    if (right_larger) ++child;
                }
                const bool down = less(lo + root,lo + child);
                if (t.exited) return;
                if (!down) break;
                swap_elem(lo + root,lo + child);
                root = child;
            }
        };
        for (Va i = n / 2; i > 0 && !t.exited; --i) sift(i - 1,n);
        for (Va len = n; len > 1 && !t.exited; --len) {
            swap_elem(lo,lo + len - 1);
            sift(0,len - 1);
        }
    };

    struct Frame { Va lo, hi; unsigned depth; };
    std::array<Frame,64> stack;
    std::size_t sp = 0;
    const unsigned max_depth = 2u * static_cast<unsigned>(std::bit_width(count));
    Va lo = 0, hi = count;
    unsigned depth = max_depth;

    for (;;) {
        if (t.exited) return true;
        if (hi - lo <= 16) {
            insertion(lo,hi);
            if (t.exited) return true;
            if (!sp) break;
            const auto next = stack[--sp];
            lo = next.lo; hi = next.hi; depth = next.depth;
            continue;
        }
        if (!depth) {
            heapsort(lo,hi);
            if (t.exited) return true;
            if (!sp) break;
            const auto next = stack[--sp];
            lo = next.lo; hi = next.hi; depth = next.depth;
            continue;
        }
        // Median-of-three pivot parked at hi - 1 for the whole partition.
        const Va mid = lo + (hi - lo) / 2;
        if (less(mid,lo) && !t.exited) swap_elem(lo,mid);
        if (t.exited) return true;
        if (less(hi - 1,lo) && !t.exited) swap_elem(lo,hi - 1);
        if (t.exited) return true;
        if (less(hi - 1,mid) && !t.exited) swap_elem(mid,hi - 1);
        if (t.exited) return true;
        swap_elem(mid,hi - 1);

        Va i = lo, j = hi - 1;
        for (;;) {
            while (i < j && less(i,hi - 1)) {
                if (t.exited) return true;
                ++i;
            }
            if (t.exited) return true;
            while (j > i && less(hi - 1,j - 1)) {
                if (t.exited) return true;
                --j;
            }
            if (t.exited) return true;
            if (i >= j) break;
            --j;
            if (i >= j) break;
            swap_elem(i,j);
            ++i;
        }
        swap_elem(i,hi - 1);

        const Va left_len = i - lo, right_len = hi - (i + 1);
        --depth;
        if (left_len > right_len) {
            if (left_len > 1) stack[sp++] = {lo,i,depth};
            lo = i + 1;
        } else {
            if (right_len > 1) stack[sp++] = {i + 1,hi,depth};
            hi = i;
        }
    }
    if (!t.exited) t.complete(0);
    return true;
}

template<bool WithContext> bool search_array(Runtime&, GuestThread& t) {
    Call call(t);
    const auto key = call.arg(0), base = call.arg(1), count = call.arg(2), width = call.arg(3), compare = call.arg(4);
    if (!count) { t.complete(0); return true; }
    if (!base || !compare || !width || count > (UINT64_MAX - base) / width) return false;
    const auto context = WithContext ? call.arg(5) : 0;
    const Comparator cmp{t,compare,context,WithContext};
    Va low = 0, high = count, middle = count/2, result = 0;
    ComparisonRun::run(cmp,key,base + middle*width,[&](std::int32_t order, Va&, Va& item) {
        if (!order) { result = item; return false; }
        if (order > 0) low = middle + 1;
        else high = middle;
        if (low == high) return false;
        middle = low + (high-low)/2;
        item = base + middle*width;
        return true;
    });
    if (!t.exited) t.complete(result);
    return true;
}

template<bool Zero> bool rtl_fill(Runtime&, GuestThread& t) {
    const auto to = t.argument(0), bytes = t.argument(1);
    const int value = Zero ? 0 : static_cast<unsigned char>(t.argument(2));
    if (!bytes) { t.complete(to); return true; }
    if (auto* dst = accessible(direct(t),to,bytes,fast_write)) {
        std::memset(dst,value,bytes);
        t.complete(to);
        return true;
    }
    return false;
}
bool return_zero(Runtime&, GuestThread& t) { t.complete(0); return true; }
bool return_eight(Runtime&, GuestThread& t) { t.complete(8); return true; }
bool yield_zero(Runtime&, GuestThread& t) { std::this_thread::yield(); t.complete(0); return true; }
bool chkstk(Runtime&, GuestThread& t) { t.complete(t.cpu.gpr[Rax]); return true; }
bool current_process(Runtime&, GuestThread& t) { t.complete(~Va{0}); return true; }
bool current_thread(Runtime&, GuestThread& t) { t.complete(~Va{1}); return true; }
bool current_process_id(Runtime&, GuestThread& t) { t.complete(ProcessApi::current_id()); return true; }

constexpr Va counter_frequency = 1'000'000'000;

Va counter_value() {
    using namespace std::chrono;
    return Va(duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count());
}

bool perf_freq_value(Runtime&, GuestThread& t) { t.complete(counter_frequency); return true; }
bool perf_counter_value(Runtime&, GuestThread& t) { t.complete(counter_value()); return true; }

bool perf_frequency(Runtime&, GuestThread& t) {
    const auto dst = t.argument(0);
    if (!dst) return false;
    fast_write_val(t,dst,counter_frequency);
    t.complete(1);
    return true;
}

template<bool Wide> bool tick_count(Runtime&, GuestThread& t) {
    using namespace std::chrono;
    const auto ms = duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
    t.complete(Wide ? Va(ms) : Va(static_cast<unsigned>(ms)));
    return true;
}

bool system_file_time(Runtime&, GuestThread& t) {
    using namespace std::chrono;
    const auto dst = t.argument(0);
    if (!dst) return false;
    const auto ticks = duration_cast<duration<Va,std::ratio<1,10000000>>>(
        system_clock::now().time_since_epoch()).count();
    fast_write_val<Va>(t,dst,116444736000000000ull + ticks);
    t.complete(0);
    return true;
}

} // namespace

bool Runtime::continue_callback(GuestThread& t) {
    auto* run = ComparisonRun::active;
    if (!run || run->done || t.bridge != &run->compare.frame ||
        t.cpu.gpr[Rsp] != t.bridge->sp + 8 || active_callout) return false;
    if (!run->advance(run->state,std::int32_t(t.cpu.gpr[Rax]),run->lhs,run->rhs)) {
        run->done = true;
        return false;
    }
    t.cpu = run->compare.caller;
    run->compare.start(run->lhs,run->rhs);
    return true;
}

template<Op O, bool Nt> bool HotServices::synchronize(Runtime& r, GuestThread& t) {
    if constexpr (Nt) {
        // Match nt_rtl's forwarder. A hook or pending callout requires
        // the full guest callback. Void NT wrappers preserve LastError.
        if (active_callout || r.stubs_open_.load(std::memory_order_acquire)) return false;
        if constexpr (O != Op::TryEnterSection && O != Op::TryAcquireShared &&
                      O != Op::TryAcquireExclusive && O != Op::SetSpin) {
            const std::array args{t.argument(0),O == Op::InitializeSectionSpin ? t.argument(1) : Va{}};
            Call request(t.memory,args);
            r.threads_.user_sync(O,request);
            if (!t.exited) t.complete(0);
            return true;
        }
    }
    Call call(t);
    const auto result = r.threads_.user_sync(O,call);
    if (!t.exited) t.complete(O == Op::InitializeLock ? 0 : result);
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
        fast_write_val(t,address,t.argument(1));
        t.complete(1);
        return true;
    }
    if (!Fiber) fast_write_val(t,t.cpu.gs_base + 0x68,0u); // a stored zero is no failure
    t.complete(fast_read_val<Va>(t,address));
    return true;
}

bool HotServices::process_heap(Runtime&, GuestThread& t) {
    t.complete(VirtualMemory::process_heap);
    return true;
}
bool HotServices::last_error(Runtime&, GuestThread& t) {
    t.complete(fast_read_val<unsigned>(t,t.cpu.gs_base + 0x68));
    return true;
}
bool HotServices::set_last_error(Runtime&, GuestThread& t) {
    fast_write_val(t,t.cpu.gs_base + 0x68,unsigned(t.argument(0)));
    t.complete(0);
    return true;
}
bool HotServices::thread_id(Runtime&, GuestThread& t) {
    t.complete(fast_read_val<unsigned>(t,t.cpu.gs_base + 0x48));
    return true;
}
bool HotServices::counter(Runtime&, GuestThread& t) {
    const auto dst = t.argument(0);
    if (!dst) return false;
    fast_write_val(t,dst,counter_value());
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
    call.msvcrt = service->library == "msvcrt.dll";
    call.legacy_crt = call.msvcrt || service->library == "msvcr120.dll";
    const auto result = crt::math(service->name,call,t,r.streams_);
    if (result) t.complete(*result);
    return result.has_value();
}

Runtime::HotService HotServices::find(std::string_view library, std::string_view name) {
    using Hot = Runtime::HotService;
    struct Entry { std::string_view name; Hot::Handler service; };

    static constexpr Hot::Handler heap_realloc = [](Runtime& r, GuestThread& t) -> bool {
        if (r.heap_locks_.load(std::memory_order_acquire)) return false;
        const auto handle = t.argument(0), flags = t.argument(1), ptr = t.argument(2), bytes = t.argument(3);
        if (handle != VirtualMemory::process_heap || !ptr || !bytes || (flags & 16u)) return false;
        const auto moved = r.vm_.resize(ptr,bytes,(flags & 8u) != 0);
        if (!moved) return false;
        t.complete(moved);
        return true;
    };
    static constexpr Hot::Handler heap_size = [](Runtime& r, GuestThread& t) -> bool {
        if (r.heap_locks_.load(std::memory_order_acquire)) return false;
        if (t.argument(0) != VirtualMemory::process_heap) return false;
        const auto sz = r.vm_.allocation_size(t.argument(2));
        if (sz == ~Va{}) return false;
        t.complete(sz);
        return true;
    };
    static constexpr Hot::Handler crt_msize = [](Runtime& r, GuestThread& t) -> bool {
        if (r.heap_locks_.load(std::memory_order_acquire)) return false;
        const auto sz = r.vm_.allocation_size(t.argument(0));
        if (sz == ~Va{}) return false;
        t.complete(sz);
        return true;
    };
    static constexpr Hot::Handler tls_get2 = [](Runtime& r, GuestThread& t) -> bool {
        const auto index = unsigned(t.argument(0));
        if (index >= r.tls_live_.size() || !r.tls_live_[index].load(std::memory_order_acquire)) return false;
        t.complete(fast_read_val<Va>(t,Runtime::tls_slot(t.cpu.gs_base,false,index)));
        return true;
    };
    static constexpr Hot::Handler filbuf = [](Runtime& r, GuestThread& t) -> bool {
        Call call(t);
        const auto result = r.streams_.dispatch("fgetc",call,t.cpu.gs_base);
        if (!result) return false;
        if (!t.exited) t.complete(*result);
        return true;
    };
    static constexpr Hot::Handler flsbuf = [](Runtime& r, GuestThread& t) -> bool {
        const std::array<Va,2> args{t.argument(0) & 0xff,t.argument(1)};
        Call proxy(t.memory,args);
        const auto result = r.streams_.dispatch("fputc",proxy,t.cpu.gs_base);
        if (!result) return false;
        if (!t.exited) t.complete(*result);
        return true;
    };
    static constexpr Hot::Handler put_char = [](Runtime& r, GuestThread& t) -> bool {
        const std::array<Va,2> args{t.argument(0) & 0xff,r.crt_iob() + 48};
        Call proxy(t.memory,args);
        const auto result = r.streams_.dispatch("fputc",proxy,t.cpu.gs_base);
        if (!result) return false;
        if (!t.exited) t.complete(*result);
        return true;
    };
    static constexpr Hot::Handler get_char = [](Runtime& r, GuestThread& t) -> bool {
        const std::array<Va,1> args{r.crt_iob()};
        Call proxy(t.memory,args);
        const auto result = r.streams_.dispatch("fgetc",proxy,t.cpu.gs_base);
        if (!result) return false;
        if (!t.exited) t.complete(*result);
        return true;
    };

    // UserSync parks host waiters without delivering guest APCs. As with
    // EnterCriticalSection, the engine releases the operand lock first.
    static constexpr Entry system[]{
        {"AcquireSRWLockExclusive",synchronize<Op::AcquireExclusive,false>},
        {"AcquireSRWLockShared",synchronize<Op::AcquireShared,false>},
        {"DeleteCriticalSection",synchronize<Op::DeleteSection,false>},
        {"EnterCriticalSection",synchronize<Op::EnterSection,false>},
        {"FlsGetValue",slot<true,false>},
        {"FlsSetValue",slot<true,true>},
        {"GetCurrentProcess",current_process},
        {"GetCurrentProcessId",current_process_id},
        {"GetCurrentThread",current_thread},
        {"GetCurrentThreadId",thread_id},
        {"GetLastError",last_error},
        {"GetProcessHeap",process_heap},
        {"GetSystemTimeAsFileTime",system_file_time},
        {"GetSystemTimePreciseAsFileTime",system_file_time},
        {"GetTickCount",tick_count<false>},
        {"GetTickCount64",tick_count<true>},
        {"HeapAlloc",heap<Quick::HeapAlloc>},
        {"HeapFree",heap<Quick::HeapFree>},
        {"HeapReAlloc",heap_realloc},
        {"HeapSize",heap_size},
        {"InitializeConditionVariable",synchronize<Op::InitializeCondition,false>},
        {"InitializeCriticalSection",synchronize<Op::InitializeSection,false>},
        {"InitializeCriticalSectionAndSpinCount",synchronize<Op::InitializeSectionSpin,false>},
        {"InitializeCriticalSectionEx",synchronize<Op::InitializeSectionEx,false>},
        {"InitializeSRWLock",synchronize<Op::InitializeLock,false>},
        {"IsDebuggerPresent",return_zero},
        {"LeaveCriticalSection",synchronize<Op::LeaveSection,false>},
        {"QueryPerformanceCounter",counter},
        {"QueryPerformanceFrequency",perf_frequency},
        {"ReleaseSRWLockExclusive",synchronize<Op::ReleaseExclusive,false>},
        {"ReleaseSRWLockShared",synchronize<Op::ReleaseShared,false>},
        {"RtlAcquireSRWLockExclusive",synchronize<Op::AcquireExclusive,true>},
        {"RtlAcquireSRWLockShared",synchronize<Op::AcquireShared,true>},
        {"RtlAllocateHeap",heap<Quick::HeapAlloc>},
        {"RtlDeleteCriticalSection",synchronize<Op::DeleteSection,true>},
        {"RtlEnterCriticalSection",synchronize<Op::EnterSection,true>},
        {"RtlFreeHeap",heap<Quick::HeapFree>},
        {"RtlGetLastWin32Error",last_error},
        {"RtlInitializeConditionVariable",synchronize<Op::InitializeCondition,true>},
        {"RtlInitializeCriticalSection",synchronize<Op::InitializeSection,true>},
        {"RtlInitializeCriticalSectionAndSpinCount",synchronize<Op::InitializeSectionSpin,true>},
        {"RtlInitializeSRWLock",synchronize<Op::InitializeLock,true>},
        {"RtlLeaveCriticalSection",synchronize<Op::LeaveSection,true>},
        {"RtlReAllocateHeap",heap_realloc},
        {"RtlReleaseSRWLockExclusive",synchronize<Op::ReleaseExclusive,true>},
        {"RtlReleaseSRWLockShared",synchronize<Op::ReleaseShared,true>},
        {"RtlRestoreLastWin32Error",set_last_error},
        {"RtlSetCriticalSectionSpinCount",synchronize<Op::SetSpin,true>},
        {"RtlSetLastWin32Error",set_last_error},
        {"RtlSizeHeap",heap_size},
        {"RtlTryAcquireSRWLockExclusive",synchronize<Op::TryAcquireExclusive,true>},
        {"RtlTryAcquireSRWLockShared",synchronize<Op::TryAcquireShared,true>},
        {"RtlTryEnterCriticalSection",synchronize<Op::TryEnterSection,true>},
        {"RtlWakeAddressAll",synchronize<Op::WakeAddressAll,true>},
        {"RtlWakeAddressSingle",synchronize<Op::WakeAddressOne,true>},
        {"RtlWakeAllConditionVariable",synchronize<Op::WakeAll,true>},
        {"RtlWakeConditionVariable",synchronize<Op::WakeOne,true>},
        {"SetCriticalSectionSpinCount",synchronize<Op::SetSpin,false>},
        {"SetLastError",set_last_error},
        {"SleepConditionVariableCS",synchronize<Op::SleepSection,false>},
        {"SleepConditionVariableSRW",synchronize<Op::SleepLock,false>},
        {"TlsGetValue",slot<false,false>},
        {"TlsGetValue2",tls_get2},
        {"TlsSetValue",slot<false,true>},
        {"TryAcquireSRWLockExclusive",synchronize<Op::TryAcquireExclusive,false>},
        {"TryAcquireSRWLockShared",synchronize<Op::TryAcquireShared,false>},
        {"TryEnterCriticalSection",synchronize<Op::TryEnterSection,false>},
        {"WaitOnAddress",synchronize<Op::WaitAddress,false>},
        {"WakeAllConditionVariable",synchronize<Op::WakeAll,false>},
        {"WakeByAddressAll",synchronize<Op::WakeAddressAll,false>},
        {"WakeByAddressSingle",synchronize<Op::WakeAddressOne,false>},
        {"WakeConditionVariable",synchronize<Op::WakeOne,false>},
        {"__chkstk",chkstk},
    };
    static constexpr Entry crt_names[]{
        {"malloc",heap<Quick::Malloc>},{"free",heap<Quick::Free>},{"calloc",heap<Quick::Calloc>},
        {"realloc",heap<Quick::Realloc>},
        {"_malloc_base",heap<Quick::Malloc>},{"_free_base",heap<Quick::Free>},
        {"_calloc_base",heap<Quick::Calloc>},{"_realloc_base",heap<Quick::Realloc>},
        {"_malloc_crt",heap<Quick::Malloc>},{"_calloc_crt",heap<Quick::Calloc>},
        {"_msize",crt_msize},
        {"memcpy",copy},{"memmove",copy},{"memset",fill},{"memcmp",compare_bytes},{"memchr",find_byte},
        {"strlen",length<std::uint8_t,false>},{"wcslen",length<std::uint16_t,false>},
        {"strnlen",length<std::uint8_t,true>},{"wcsnlen",length<std::uint16_t,true>},
        {"strcmp",compare<std::uint8_t,false>},{"wcscmp",compare<std::uint16_t,false>},
        {"strncmp",compare<std::uint8_t,true>},{"wcsncmp",compare<std::uint16_t,true>},
        {"strcoll",compare<std::uint8_t,false,true>},{"_strcoll_l",compare<std::uint8_t,false,true>},
        {"wcscoll",compare<std::uint16_t,false,true>},{"_wcscoll_l",compare<std::uint16_t,false,true>},
        {"_stricmp",compare_icase<false>},{"_strcmpi",compare_icase<false>},{"_strnicmp",compare_icase<true>},
        {"strchr",find_char<std::uint8_t,false>},{"strrchr",find_char<std::uint8_t,true>},
        {"wcschr",find_char<std::uint16_t,false>},{"wcsrchr",find_char<std::uint16_t,true>},
        {"strcpy",copy_string},
        {"_errno",error_cell},
        {"__iob_func",[](Runtime& r, GuestThread& t) { t.complete(r.crt_iob()); return true; }},
        {"__acrt_iob_func",[](Runtime& r, GuestThread& t) {
            const auto index = unsigned(t.argument(0));
            t.complete(index < 3 ? r.crt_iob() + 48 * index : 0);
            return true;
        }},
        {"_filbuf",filbuf},{"_flsbuf",flsbuf},{"putchar",put_char},{"getchar",get_char},
        {"_lock_file",return_zero},{"_unlock_file",return_zero},
        {"_lock_locales",return_zero},{"_unlock_locales",return_zero},
        {"__chkstk",chkstk},
    };
    static constexpr Entry callbacks[]{
        {"qsort",sort_array<false>},{"qsort_s",sort_array<true>},
        {"bsearch",search_array<false>},{"bsearch_s",search_array<true>},
    };
    const auto lookup = [&](std::span<const Entry> entries) -> Hot::Handler {
        const auto it = std::ranges::find(entries,name,&Entry::name);
        return it == entries.end() ? nullptr : it->service;
    };
    static_assert(std::ranges::is_sorted(system,{},&Entry::name));
    const auto system_handler = [&]() -> Hot::Handler {
        const auto it = std::lower_bound(std::begin(system),std::end(system),name,
            [](const Entry& e, std::string_view key) { return e.name < key; });
        return it != std::end(system) && it->name == name ? it->service : nullptr;
    };
    const auto has_name = [&](std::span<const std::string_view> sorted) -> bool {
        return std::binary_search(sorted.begin(),sorted.end(),name);
    };
    const auto primitive = [](Hot::Handler service) -> Hot {
        // Large ordered transfers and non-flat strcpy still have a bounded
        // implementation in crt_api/Streams. Never route a failed comparison
        // that could invoke a guest invalid-parameter handler.
        const bool fallback = service == copy || service == fill || service == compare_bytes || service == copy_string;
        return {.handler = service, .chain = fallback ? Hot::Chain::LeafOrRouted : Hot::Chain::Leaf};
    };
    const bool is_crt = library == "ucrtbase.dll" || library == "msvcrt.dll" || library == "msvcr120.dll";
    const bool crt_library = is_crt || library.starts_with("vcruntime140");
    if (crt_library) {
        // Only the legacy CRT exposes _ptr and _cnt at offsets 0 and 8.
        if (library == "msvcrt.dll" && name == "_filbuf")
            return {.ordinary = [](Runtime& r, Call& c, std::string_view op) {
                return r.streams_.dispatch(op,c,c.teb());
            }, .chain = Hot::Chain::Leaf};
        if (const auto service = lookup(crt_names)) return primitive(service);
        if (const auto service = lookup(callbacks)) return {.handler = service};
    }
    static constexpr Hot::Ordinary disk_call = [](Runtime& r, Call& c, std::string_view op) -> std::optional<Va> {
        if (!Hot::disk_handle(c.arg(0))) return std::nullopt;
        return r.file_api_.dispatch(op,c);
    };
    static constexpr Hot::Ordinary file_call = [](Runtime& r, Call& c, std::string_view op) {
        return r.file_api_.dispatch(op,c);
    };
    static constexpr Hot::Ordinary vm_call = [](Runtime& r, Call& c, std::string_view op) {
        return r.vm_.dispatch(op,c);
    };
    static constexpr Hot::Ordinary heap_vm_call = [](Runtime& r, Call& c, std::string_view op) -> std::optional<Va> {
        if (r.heap_locks_.load(std::memory_order_acquire)) return std::nullopt;
        return r.vm_.dispatch(op,c);
    };
    static constexpr Hot::Ordinary registry_call = [](Runtime& r, Call& c, std::string_view op) {
        return r.registry_.dispatch(op,c,c.teb());
    };
    static constexpr Hot::Ordinary platform_call = [](Runtime& r, Call& c, std::string_view op) {
        return r.platform_.dispatch(op,c,c.teb());
    };
    static constexpr Hot::Ordinary process_call = [](Runtime& r, Call& c, std::string_view op) {
        return r.process_.dispatch(op,c);
    };
    if (library == "user32.dll" &&
        (name == "PeekMessageW" || name == "PeekMessageA" || name == "GetMessageW" ||
         name == "GetMessageA" || name == "DispatchMessageW" || name == "DispatchMessageA")) {
        return {.ordinary = [](Runtime& r, Call& c, std::string_view op) {
            return r.gui_.dispatch(op,c,true);
        }};
    }
    if (library == "kernel32.dll" || library == "kernelbase.dll") {
        // Check the hottest pure leaf primitives first (O(log N), zero overlap
        // with the specialized handlers below).
        if (const auto service = system_handler()) return {.handler = service, .chain = Hot::Chain::Leaf};
        if (name == "EncodePointer" || name == "DecodePointer" || name == "IsProcessorFeaturePresent")
            return {.ordinary = platform_call, .chain = Hot::Chain::Leaf};
        if (name == "GetStdHandle" || name == "GetExitCodeProcess" || name == "GetProcessId" ||
            name == "GetStartupInfoW" || name == "GetStartupInfoA")
            return {.ordinary = process_call, .chain = Hot::Chain::Leaf};
        if (name == "PeekNamedPipe" || name == "GetNamedPipeInfo")
            return {.ordinary = process_call, .chain = Hot::Chain::LeafOrRouted};
        if (name == "SwitchToThread") {
            return {.handler = [](Runtime&, GuestThread& t) {
                std::this_thread::yield();
                t.complete(1);
                return true;
            }, .chain = Hot::Chain::Leaf};
        }
        if (name == "Sleep") {
            return {.handler = [](Runtime&, GuestThread& t) {
                if (static_cast<std::uint32_t>(t.argument(0)) != 0) return false;
                std::this_thread::yield();
                t.complete(0);
                return true;
            }, .chain = Hot::Chain::LeafOrRouted};
        }
        if (name == "SetEvent" || name == "ResetEvent" || name == "PulseEvent" ||
            name == "ReleaseSemaphore" || name == "ReleaseMutex") {
            return {.ordinary = [](Runtime& r, Call& c, std::string_view op) {
                return r.threads_.dispatch(op,c);
            }, .chain = Hot::Chain::Leaf};
        }
        if (name == "VirtualAlloc" || name == "VirtualFree" || name == "VirtualProtect" ||
            name == "VirtualQuery" || name == "VirtualAllocEx" || name == "VirtualFreeEx" ||
            name == "VirtualProtectEx" || name == "VirtualQueryEx" ||
            name == "DiscardVirtualMemory" || name == "VirtualLock" || name == "VirtualUnlock" ||
            name == "FlushInstructionCache") {
            return {.ordinary = vm_call, .chain = Hot::Chain::Leaf};
        }
        if (name == "LocalAlloc" || name == "LocalFree" || name == "LocalReAlloc" ||
            name == "LocalSize" || name == "LocalLock" || name == "LocalUnlock" ||
            name == "LocalFlags" || name == "LocalHandle" ||
            name == "GlobalAlloc" || name == "GlobalFree" || name == "GlobalReAlloc" ||
            name == "GlobalSize" || name == "GlobalLock" || name == "GlobalUnlock" ||
            name == "GlobalFlags" || name == "GlobalHandle" ||
            name == "HeapCreate" || name == "HeapDestroy" || name == "HeapCompact" ||
            name == "HeapSetInformation" || name == "HeapQueryInformation" || name == "HeapSummary") {
            return {.ordinary = heap_vm_call, .chain = Hot::Chain::LeafOrRouted};
        }
        if (Registry::supports(name)) return {.ordinary = registry_call, .chain = Hot::Chain::Leaf};
        if (name == "WaitForMultipleObjectsEx") {
            return {.handler = [](Runtime& r, GuestThread& t) {
                const auto stack = t.cpu.gpr[Rsp] + 40;
                if (r.vulkan_.frames_waiting() ||
                    stack % page_size > page_size - sizeof(Va) ||
                    (t.memory.rights(stack) & (Read | Guard)) != Read || t.argument(4)) return false;
                // Snapshot bAlertable. A second stack read could turn this
                // wait into an APC callback while the engine is active.
                const std::array<Va,5> args{t.argument(0),t.argument(1),t.argument(2),t.argument(3),0};
                Call wait(Call(t),args);
                const auto result = r.threads_.dispatch("WaitForMultipleObjectsEx",wait);
                if (!result) return false;
                t.cpu.tsc_aux = r.threads_.virtual_processor(t.cpu.tsc_aux);
                if (!t.exited) t.complete(*result);
                return true;
            }, .chain = Hot::Chain::Leaf};
        }
        if (name == "SleepEx" || name == "WaitForSingleObjectEx")
            return {.chain = Hot::Chain::Poll};
        // These waits cannot deliver APCs. The engine drops its operand
        // lock before a service and chain_service polls attention on return.
        if (name == "WaitForSingleObject" || name == "WaitForMultipleObjects")
            return {.chain = Hot::Chain::Routed};
        if (name == "GetQueuedCompletionStatus") return {.ordinary = file_call, .chain = Hot::Chain::Leaf};
        if (name == "GetQueuedCompletionStatusEx") {
            return {.handler = [](Runtime& r, GuestThread& t) {
                // Go polls IOCP frequently. Only inspect a readable stack
                // page: a speculative read must not consume a page guard.
                const auto stack = t.cpu.gpr[Rsp] + 40;
                if (r.vulkan_.frames_waiting() || stack % page_size > page_size - 16 ||
                    (t.memory.rights(stack) & (Read | Guard)) != Read) return false;
                const auto timeout = t.argument(4);
                if (unsigned(t.argument(5))) return false;
                // Do not reread the stack and possibly enter an alertable wait.
                const std::array<Va,6> args{t.argument(0),t.argument(1),t.argument(2),t.argument(3),timeout,0};
                Call wait(Call(t),args);
                const auto result = r.file_api_.dispatch("GetQueuedCompletionStatusEx",wait);
                if (!result) return false;
                t.complete(*result);
                return true;
            }, .chain = Hot::Chain::Leaf};
        }
        if (name == "GetCommandLineA" || name == "GetCommandLineW") {
            return {.ordinary = [](Runtime& r, Call&, std::string_view op) -> std::optional<Va> {
                return op.ends_with('W') ? r.command_w_ : r.command_a_;
            }, .chain = Hot::Chain::Leaf};
        }
        if (name == "GetEnvironmentVariableW" || name == "GetEnvironmentVariableA" ||
            name == "SetEnvironmentVariableW" || name == "SetEnvironmentVariableA" ||
            name == "ExpandEnvironmentStringsW" || name == "ExpandEnvironmentStringsA" ||
            name == "GetEnvironmentStringsW" || name == "GetEnvironmentStringsA" ||
            name == "FreeEnvironmentStringsW" || name == "FreeEnvironmentStringsA") {
            return {.ordinary = [](Runtime& r, Call& c, std::string_view op) {
                return r.env_.dispatch(op,c);
            }, .chain = Hot::Chain::Leaf};
        }
        if (name == "GetModuleHandleA" || name == "GetModuleHandleW") {
            return {.ordinary = [](Runtime& r, Call& c, std::string_view op) -> std::optional<Va> {
                if (!c.arg(0)) return r.image_base_;
                const auto base = r.lookup(op.ends_with('W') ? utf8(c.wide(c.arg(0))) : c.narrow(c.arg(0)));
                if (!base) return std::nullopt; // resident() can load a module
                return base;
            }, .chain = Hot::Chain::Leaf};
        }
        if (name == "GetProcAddress") {
            return {.handler = [](Runtime& r, GuestThread& t) {
                if (r.vulkan_.frames_waiting()) return false;
                // Only PE forwarders can cause resolve() to load a DLL and
                // run its entry point. Keep the module pinned by the loader
                // lock through the existing name/ordinal and error handling.
                std::lock_guard lock(r.modules_mutex_);
                const auto module = r.modules_.find(t.argument(0));
                if (module == r.modules_.end() || module->second.image) return false;
                Call call(t);
                const auto result = r.library_api("GetProcAddress",call,t);
                if (!result) return false;
                t.complete(*result);
                return true;
            }, .chain = Hot::Chain::Leaf};
        }
        if (name == "SetFilePointer" || name == "SetFilePointerEx") {
            return {.ordinary = [](Runtime& r, Call& c, std::string_view op) -> std::optional<Va> {
                if (Hot::disk_handle(c.arg(0))) return r.file_api_.dispatch(op,c);
                if (const auto index = r.process_.standard_stream(c.arg(0))) return r.file_api_.stream(op,c,*index);
                return r.file_api_.dispatch(op,c);
            }, .chain = Hot::Chain::Disk};
        }
        if (name == "ReadFile" || name == "WriteFile") {
            return {.ordinary = [](Runtime& r, Call& c, std::string_view op) -> std::optional<Va> {
                const auto handle = c.arg(0);
                if (Hot::disk_handle(handle)) {
                    if (const auto res = r.file_api_.dispatch(op,c)) return res;
                    c.error(6);
                    return 0;
                }
                if (r.system_services_.owns_socket(handle)) return r.system_services_.socket_handle(op,c);
                if (const auto res = r.process_.dispatch(op,c)) return res;
                if (const auto index = r.process_.standard_stream(handle)) return r.file_api_.stream(op,c,*index);
                c.error(6);
                return 0;
            }, .chain = Hot::Chain::File};
        }
        // Only disk handles may bypass the process, pipe and socket tables.
        // In particular GetFileInformationByHandleEx on a named pipe can
        // invoke another guest export. Keep the full route for those calls.
        static constexpr std::string_view disk[]{
            "CancelIo","CancelIoEx","FlushFileBuffers","GetFileInformationByHandle",
            "GetFileInformationByHandleEx","GetFileSize","GetFileSizeEx","GetFileTime",
            "GetFinalPathNameByHandleA","GetFinalPathNameByHandleW","LockFile","LockFileEx",
            "ReOpenFile","SetEndOfFile","SetFileInformationByHandle","SetFileTime",
            "UnlockFile","UnlockFileEx"
        };
        static_assert(std::ranges::is_sorted(disk));
        if (has_name(disk)) return {.ordinary = disk_call, .chain = Hot::Chain::Disk};
        static constexpr std::string_view direct_files[]{
            "AreFileApisANSI","CompareFileTime","CopyFileA","CopyFileW",
            "CreateDirectoryA","CreateDirectoryW","CreateFileMappingA","CreateFileMappingW",
            "DeleteFileA","DeleteFileW","DosDateTimeToFileTime","FileTimeToDosDateTime",
            "FileTimeToLocalFileTime","FileTimeToSystemTime","FindClose",
            "FindFirstFileA","FindFirstFileExA","FindFirstFileExW","FindFirstFileW",
            "FindNextFileA","FindNextFileW","FlushViewOfFile",
            "GetCompressedFileSizeA","GetCompressedFileSizeW",
            "GetCurrentDirectoryA","GetCurrentDirectoryW",
            "GetDiskFreeSpaceA","GetDiskFreeSpaceExA","GetDiskFreeSpaceExW","GetDiskFreeSpaceW",
            "GetDriveTypeA","GetDriveTypeW","GetDynamicTimeZoneInformation",
            "GetFileAttributesA","GetFileAttributesExA","GetFileAttributesExW","GetFileAttributesW",
            "GetFullPathNameA","GetFullPathNameW","GetLocalTime",
            "GetLogicalDriveStringsA","GetLogicalDriveStringsW","GetLogicalDrives",
            "GetSystemTime","GetTempFileNameA","GetTempFileNameW",
            "GetTempPath2A","GetTempPath2W","GetTempPathA","GetTempPathW",
            "GetTimeZoneInformation","GetTimeZoneInformationForYear",
            "GetVolumeInformationA","GetVolumeInformationByHandleW","GetVolumeInformationW",
            "GetVolumePathNameA","GetVolumePathNameW","LocalFileTimeToFileTime",
            "MapViewOfFile","MapViewOfFileEx","MoveFileA","MoveFileExA","MoveFileExW","MoveFileW",
            "OpenFileMappingA","OpenFileMappingW","PostQueuedCompletionStatus",
            "RemoveDirectoryA","RemoveDirectoryW","ReplaceFileA","ReplaceFileW",
            "SetCurrentDirectoryA","SetCurrentDirectoryW","SetFileApisToANSI","SetFileApisToOEM",
            "SetFileAttributesA","SetFileAttributesW","SystemTimeToFileTime",
            "SystemTimeToTzSpecificLocalTime","TzSpecificLocalTimeToSystemTime","UnmapViewOfFile"
        };
        static_assert(std::ranges::is_sorted(direct_files));
        if (has_name(direct_files)) return {.ordinary = file_call, .chain = Hot::Chain::Leaf};
        if (name == "CreateFileW" || name == "CreateFileA") {
            return {.ordinary = [](Runtime& r, Call& c, std::string_view op) {
                if (const auto result = r.process_.dispatch(op,c)) return result;
                return r.file_api_.dispatch(op,c);
            }, .chain = Hot::Chain::Leaf};
        }
        if (name == "GetFileType" || name == "CreateIoCompletionPort" || name == "SetFileCompletionNotificationModes" ||
            name == "CloseHandle" || name == "GetHandleInformation" || name == "SetHandleInformation")
            return {.ordinary = disk_call, .chain = Hot::Chain::LeafOrRouted};
        if (name == "GetProcessTimes") {
            return {.ordinary = [](Runtime& r, Call& c, std::string_view op) -> std::optional<Va> {
                if (c.arg(0) != ~Va{}) return std::nullopt;
                return r.platform_.dispatch(op,c,c.teb());
            }, .chain = Hot::Chain::LeafOrRouted};
        }
        // Preserve the usual routing for console redirection, path aliases,
        // VM accounting and errors. None of these services runs guest code.
        static constexpr std::string_view queries[]{
            "AssignProcessToJobObject","CancelWaitableTimer","CompareStringA","CompareStringEx",
            "CompareStringOrdinal","CompareStringW","CreateEventA","CreateEventExA","CreateEventExW",
            "CreateEventW","CreateJobObjectA","CreateJobObjectW","CreateMutexA","CreateMutexExA",
            "CreateMutexExW","CreateMutexW","CreatePipe","CreateSemaphoreA","CreateSemaphoreExA",
            "CreateSemaphoreExW","CreateSemaphoreW","CreateWaitableTimerA","CreateWaitableTimerExA",
            "CreateWaitableTimerExW","CreateWaitableTimerW","DuplicateHandle",
            "FindResourceA","FindResourceExA","FindResourceExW","FindResourceW","FlsAlloc",
            "FormatMessageA","FormatMessageW","GetACP","GetActiveProcessorCount",
            "GetActiveProcessorGroupCount","GetCPInfo","GetCPInfoExA","GetCPInfoExW",
            "GetComputerNameA","GetComputerNameExA","GetComputerNameExW","GetComputerNameW",
            "GetConsoleCP","GetConsoleMode","GetConsoleOutputCP","GetConsoleProcessList",
            "GetConsoleScreenBufferInfo","GetConsoleWindow","GetCurrentProcessToken",
            "GetCurrentProcessorNumber","GetCurrentProcessorNumberEx","GetCurrentThreadEffectiveToken",
            "GetCurrentThreadStackLimits","GetCurrentThreadToken","GetErrorMode","GetExitCodeThread",
            "GetLocaleInfoA","GetLocaleInfoEx","GetLocaleInfoW","GetLogicalProcessorInformation",
            "GetLogicalProcessorInformationEx","GetLongPathNameA","GetLongPathNameW",
            "GetMaximumProcessorCount","GetMaximumProcessorGroupCount","GetModuleFileNameA",
            "GetModuleFileNameW","GetModuleHandleExA","GetModuleHandleExW",
            "GetNamedPipeHandleStateA","GetNamedPipeHandleStateW","GetNativeSystemInfo",
            "GetNumberOfConsoleInputEvents","GetOEMCP","GetOverlappedResult","GetProcessAffinityMask",
            "GetProcessHandleCount","GetProcessIdOfThread","GetProcessIoCounters","GetProcessVersion",
            "GetProcessWorkingSetSize","GetProcessWorkingSetSizeEx","GetShortPathNameA",
            "GetShortPathNameW","GetStringTypeA","GetStringTypeExA","GetStringTypeExW",
            "GetStringTypeW","GetSystemDefaultLCID","GetSystemDefaultLangID",
            "GetSystemDefaultLocaleName","GetSystemDefaultUILanguage","GetSystemDirectoryA",
            "GetSystemDirectoryW","GetSystemInfo","GetSystemTimeAdjustment","GetSystemTimes",
            "GetSystemWindowsDirectoryA","GetSystemWindowsDirectoryW","GetSystemWow64DirectoryA",
            "GetSystemWow64DirectoryW","GetThreadContext","GetThreadDescription","GetThreadErrorMode",
            "GetThreadGroupAffinity","GetThreadId","GetThreadIdealProcessorEx","GetThreadLocale",
            "GetThreadPriority","GetThreadTimes","GetUserDefaultLCID","GetUserDefaultLangID",
            "GetUserDefaultLocaleName","GetUserDefaultUILanguage","GetVersion","GetVersionExA",
            "GetVersionExW","GetWindowsDirectoryA","GetWindowsDirectoryW","GlobalMemoryStatus",
            "GlobalMemoryStatusEx","InitOnceBeginInitialize","InitOnceComplete","IsProcessInJob",
            "IsThreadAFiber","IsValidCodePage","IsValidLocale","IsValidLocaleName","IsWow64Process",
            "IsWow64Process2","LCIDToLocaleName","LCMapStringA","LCMapStringEx","LCMapStringW",
            "LoadResource","LocaleNameToLCID","LockResource","OpenEventA","OpenEventW",
            "OpenJobObjectA","OpenJobObjectW","OpenMutexA","OpenMutexW","OpenProcess",
            "OpenSemaphoreA","OpenSemaphoreW","OpenThread","OpenWaitableTimerA","OpenWaitableTimerW",
            "OutputDebugStringA","OutputDebugStringW","ProcessIdToSessionId",
            "QueryInformationJobObject","QueryInterruptTime","QueryUnbiasedInterruptTime",
            "ResumeThread","RtlCaptureContext","RtlPcToFileHeader","SearchPathA","SearchPathW",
            "SetConsoleCP","SetConsoleMode","SetConsoleOutputCP","SetConsoleTextAttribute",
            "SetErrorMode","SetInformationJobObject","SetNamedPipeHandleState","SetStdHandle",
            "SetThreadAffinityMask","SetThreadContext","SetThreadDescription","SetThreadErrorMode",
            "SetThreadGroupAffinity","SetThreadIdealProcessor","SetThreadIdealProcessorEx",
            "SetThreadPriority","SetWaitableTimer","SetWaitableTimerEx","SizeofResource",
            "SuspendThread","TlsAlloc","TlsFree","VerSetConditionMask","VerifyVersionInfoA",
            "VerifyVersionInfoW","WriteConsoleA","WriteConsoleW","lstrlenA","lstrlenW"
        };
        static_assert(std::ranges::is_sorted(queries));
        if (has_name(queries) || Text::supports(name))
            return {.chain = Hot::Chain::Routed};
    }
    if (library == "advapi32.dll") {
        if (Registry::supports(name)) return {.ordinary = registry_call, .chain = Hot::Chain::Leaf};
        static constexpr std::string_view advapi[]{
            "AllocateAndInitializeSid","CheckTokenMembership","CopySid","CryptAcquireContextA",
            "CryptAcquireContextW","CryptGenRandom","CryptReleaseContext","EqualSid","FreeSid",
            "GetLengthSid","GetTokenInformation","GetUserNameA","GetUserNameW","IsValidSid",
            "OpenProcessToken","SystemFunction036"
        };
        static_assert(std::ranges::is_sorted(advapi));
        if (has_name(advapi)) return {.chain = Hot::Chain::Routed};
        return {};
    }
    if (library == "bcrypt.dll") {
        static constexpr std::string_view bcrypt[]{
            "BCryptCloseAlgorithmProvider","BCryptCreateHash","BCryptDestroyHash","BCryptFinishHash",
            "BCryptGenRandom","BCryptGetProperty","BCryptHashData","BCryptOpenAlgorithmProvider"
        };
        static_assert(std::ranges::is_sorted(bcrypt));
        if (has_name(bcrypt)) return {.chain = Hot::Chain::Routed};
        return {};
    }
    if (library == "version.dll") {
        static constexpr std::string_view ver[]{
            "GetFileVersionInfoA","GetFileVersionInfoSizeA","GetFileVersionInfoSizeW",
            "GetFileVersionInfoW","VerQueryValueA","VerQueryValueW"
        };
        static_assert(std::ranges::is_sorted(ver));
        if (has_name(ver)) return {.chain = Hot::Chain::Routed};
        return {};
    }
    if (library == "shlwapi.dll") {
        static constexpr std::string_view shlwapi[]{
            "PathAddBackslashA","PathAddBackslashW","PathAppendA","PathAppendW",
            "PathCanonicalizeA","PathCanonicalizeW","PathCombineA","PathCombineW",
            "PathFileExistsA","PathFileExistsW","PathFindExtensionA","PathFindExtensionW",
            "PathFindFileNameA","PathFindFileNameW","PathIsRelativeA","PathIsRelativeW",
            "PathRemoveFileSpecA","PathRemoveFileSpecW","PathStripPathA","PathStripPathW",
            "StrCmpIA","StrCmpIW","StrCmpNIA","StrCmpNIW"
        };
        static_assert(std::ranges::is_sorted(shlwapi));
        if (has_name(shlwapi)) return {.chain = Hot::Chain::Routed};
        return {};
    }
    if (library == "kernel32.dll" || library == "kernelbase.dll" || library == "ntdll.dll") {
        if (library == "ntdll.dll") {
            if (const auto service = system_handler()) return {.handler = service, .chain = Hot::Chain::Leaf};
        }
        if (name == "HeapValidate" || name == "GetProcessHeaps" || name == "RtlValidateHeap" ||
            name == "RtlGetUserInfoHeap" || name == "RtlSetUserValueHeap") {
            return {.ordinary = [](Runtime& r, Call& c, std::string_view op) -> std::optional<Va> {
                // HeapTurn can invoke a guest critical-section hook.
                if (r.heap_locks_.load(std::memory_order_acquire)) return std::nullopt;
                return r.vm_.dispatch(op,c);
            }, .chain = Hot::Chain::Leaf};
        }
        if (library == "ntdll.dll") {
            if (name == "RtlMoveMemory") return primitive(copy);
            if (name == "RtlZeroMemory") return {.handler = rtl_fill<true>, .chain = Hot::Chain::LeafOrRouted};
            if (name == "RtlFillMemory") return {.handler = rtl_fill<false>, .chain = Hot::Chain::LeafOrRouted};
            if (name == "NtWaitForSingleObject") return {.chain = Hot::Chain::Poll};
            if (name == "NtSetIoCompletion") return {.ordinary = file_call, .chain = Hot::Chain::Leaf};
            if (name == "NtClose" || name == "ZwClose") {
                return {.ordinary = [](Runtime& r, Call& c, std::string_view) -> std::optional<Va> {
                    if (!Hot::disk_handle(c.arg(0))) return std::nullopt;
                    const std::array args{c.arg(0)};
                    Call proxy(c.memory,args); // NT close preserves the caller's LastError.
                    if (r.file_api_.dispatch("CloseHandle",proxy).value_or(0)) return 0;
                    return proxy.native_status() ? proxy.native_status() : 0xc0000008u;
                }, .chain = Hot::Chain::LeafOrRouted};
            }
            if (name == "NtQueryPerformanceCounter" || name == "ZwQueryPerformanceCounter" ||
                name == "RtlQueryPerformanceCounter" || name == "RtlQueryPerformanceFrequency") {
                return {.ordinary = [](Runtime& r, Call& c, std::string_view op) -> std::optional<Va> {
                    // The slow wrappers call the Win32 exports, including any
                    // installed hooks. NT reports faults without touching LastError.
                    if (active_callout || r.stubs_open_.load(std::memory_order_acquire)) return std::nullopt;
                    const auto dst = c.arg(0);
                    if (op.starts_with("Rtl")) {
                        c.memory.write(dst,op.ends_with("Frequency") ? counter_frequency : counter_value());
                        return 1;
                    }
                    const auto frequency = c.arg(1);
                    if (!dst) return 0xc0000005u;
                    if ((dst | frequency) & 7) return 0x80000002u;
                    try {
                        c.memory.write(dst,counter_value());
                        if (frequency) c.memory.write(frequency,counter_frequency);
                    } catch (const MemoryFault&) { return 0xc0000005u; }
                    return 0;
                }, .chain = Hot::Chain::Leaf};
            }
            if (name == "NtReadFile" || name == "NtWriteFile") {
                return {.ordinary = [](Runtime& r, Call& c, std::string_view op) -> std::optional<Va> {
                    if (c.arg(2)) return std::nullopt; // APC
                    return native_io(op,c,r.process_,r.file_api_,r.threads_);
                }, .chain = Hot::Chain::File};
            }
            if (name == "NtQueryInformationFile" || name == "NtQueryVolumeInformationFile" ||
                name == "NtQueryDirectoryFile" || name == "NtSetInformationFile" || name == "NtDeviceIoControlFile")
                return {.ordinary = disk_call, .chain = Hot::Chain::Disk};
            static constexpr std::string_view nt_routed[]{
                "LdrFindEntryForAddress","LdrGetDllHandle","LdrGetDllHandleEx","LdrLockLoaderLock",
                "LdrUnlockLoaderLock","NtAllocateVirtualMemory","NtCancelIoFile","NtCancelIoFileEx",
                "NtCancelTimer","NtClearEvent","NtCompareObjects","NtCreateEvent","NtCreateFile",
                "NtCreateIoCompletion","NtCreateMutant","NtCreateSection","NtCreateSemaphore",
                "NtCreateTimer","NtDeleteFile","NtDuplicateObject","NtFlushBuffersFile",
                "NtFlushBuffersFileEx","NtFreeVirtualMemory","NtLockFile","NtMapViewOfSection",
                "NtOpenEvent","NtOpenFile","NtOpenIoCompletion","NtOpenMutant","NtOpenProcess",
                "NtOpenProcessToken","NtOpenProcessTokenEx","NtOpenSection","NtOpenSemaphore",
                "NtOpenThread","NtOpenTimer","NtProtectVirtualMemory","NtQueryAttributesFile",
                "NtQueryEvent","NtQueryFullAttributesFile","NtQueryInformationByName",
                "NtQueryInformationProcess","NtQueryInformationThread","NtQueryInformationToken",
                "NtQueryIoCompletion","NtQueryMutant","NtQueryObject","NtQuerySection",
                "NtQuerySemaphore","NtQuerySystemInformation","NtQuerySystemTime","NtQueryTimer",
                "NtQueryTimerResolution","NtQueryVirtualMemory","NtReleaseKeyedEvent",
                "NtReleaseMutant","NtReleaseSemaphore","NtRemoveIoCompletion","NtResetEvent",
                "NtSetEvent","NtSetInformationThread","NtSetTimer","NtSetTimerResolution",
                "NtUnlockFile","NtUnmapViewOfSection","NtWaitForKeyedEvent","NtYieldExecution",
                "RtlAcquirePebLock","RtlCaptureContext","RtlCompareUnicodeString","RtlCopyMemory",
                "RtlCreateHeap",
                "RtlDecodePointer","RtlDestroyHeap","RtlDetermineDosPathNameType_U",
                "RtlDllShutdownInProgress","RtlDosPathNameToNtPathName_U",
                "RtlDosPathNameToNtPathName_U_WithStatus","RtlEncodePointer","RtlEqualUnicodeString",
                "RtlGenRandom","RtlGetCurrentPeb","RtlGetCurrentProcessorNumber",
                "RtlGetFullPathName_U","RtlGetNtVersionNumbers","RtlGetVersion",
                "RtlInitAnsiString","RtlInitUnicodeString","RtlIsCriticalSectionLocked",
                "RtlMultiByteToUnicodeN","RtlMultiByteToUnicodeSize","RtlNtStatusToDosError",
                "RtlNtStatusToDosErrorNoTeb","RtlQueryUnbiasedInterruptTime","RtlReleasePebLock",
                "RtlUnicodeToMultiByteN","RtlUnicodeToMultiByteSize","ZwAllocateVirtualMemory",
                "ZwCancelIoFile","ZwCancelIoFileEx","ZwCancelTimer","ZwClearEvent","ZwCompareObjects",
                "ZwCreateEvent","ZwCreateFile","ZwCreateIoCompletion","ZwCreateMutant",
                "ZwCreateSection","ZwCreateSemaphore","ZwCreateTimer","ZwDeleteFile",
                "ZwDuplicateObject","ZwFlushBuffersFile","ZwFlushBuffersFileEx","ZwFreeVirtualMemory",
                "ZwLockFile","ZwMapViewOfSection","ZwOpenEvent","ZwOpenFile","ZwOpenIoCompletion",
                "ZwOpenMutant","ZwOpenProcess","ZwOpenProcessToken","ZwOpenProcessTokenEx",
                "ZwOpenSection","ZwOpenSemaphore","ZwOpenThread","ZwOpenTimer",
                "ZwProtectVirtualMemory","ZwQueryAttributesFile","ZwQueryEvent",
                "ZwQueryFullAttributesFile","ZwQueryInformationByName","ZwQueryInformationProcess",
                "ZwQueryInformationThread","ZwQueryInformationToken","ZwQueryIoCompletion",
                "ZwQueryMutant","ZwQueryObject","ZwQuerySection","ZwQuerySemaphore",
                "ZwQuerySystemInformation","ZwQuerySystemTime","ZwQueryTimer","ZwQueryTimerResolution",
                "ZwQueryVirtualMemory","ZwReleaseKeyedEvent","ZwReleaseMutant","ZwReleaseSemaphore",
                "ZwRemoveIoCompletion","ZwResetEvent","ZwSetEvent","ZwSetInformationThread",
                "ZwSetTimer","ZwSetTimerResolution","ZwUnlockFile","ZwUnmapViewOfSection",
                "ZwWaitForKeyedEvent","ZwYieldExecution"
            };
            static_assert(std::ranges::is_sorted(nt_routed));
            if (has_name(nt_routed)) return {.chain = Hot::Chain::Routed};
            // NTDLL also exports a subset of the CRT primitives.
            static constexpr std::string_view strings[]{
                "memcmp","memcpy","memmove","memset","strcmp","strlen","wcscmp","wcslen","wcsstr"
            };
            static_assert(std::ranges::is_sorted(strings));
            if (has_name(strings)) {
                if (const auto service = lookup(crt_names)) return primitive(service);
                return {.chain = Hot::Chain::Routed};
            }
        }
        return {};
    }
    if (library == "bcryptprimitives.dll" && name == "ProcessPrng") return {.chain = Hot::Chain::Routed};
    if (library == "msvcp140.dll") {
        if (name == "_Thrd_id") return {.handler = thread_id, .chain = Hot::Chain::Leaf};
        if (name == "_Thrd_hardware_concurrency") return {.handler = return_eight, .chain = Hot::Chain::Leaf};
        if (name == "_Thrd_yield") return {.handler = yield_zero, .chain = Hot::Chain::Leaf};
        if (name == "_Query_perf_frequency") return {.handler = perf_freq_value, .chain = Hot::Chain::Leaf};
        if (name == "_Query_perf_counter") return {.handler = perf_counter_value, .chain = Hot::Chain::Leaf};
        return {};
    }
    if (!crt_library) return {};
    // Capturing the caller's context is a leaf. Restoring it (longjmp) is not.
    if (name == "_setjmp" || name == "_setjmpex" || name == "__intrinsic_setjmp" || name == "__intrinsic_setjmpex")
        return {.chain = Hot::Chain::Routed};
    if (crt::string_export(name)) {
        return {.ordinary = [](Runtime& r, Call& c, std::string_view op) -> std::optional<Va> {
            // Invalid comparisons can invoke the guest invalid-parameter handler.
            if (op.ends_with("icmp") && (!c.arg(0) || !c.arg(1))) return std::nullopt;
            return crt::strings(op,c,r.vm_);
        }, .chain = Hot::Chain::Leaf};
    }
    if (is_crt) {
        if (crt::ctype_export(name)) {
            return {.ordinary = [](Runtime& r, Call& c, std::string_view op) {
                // Only wide case conversion consults the per-thread locale.
                const bool c_locale = !op.starts_with("tow") || !r.crt_locale_.unicode_ctype(c.teb());
                return crt::ctype(op,c,c_locale);
            }, .chain = Hot::Chain::Leaf};
        }
        if (crt::number_export(name)) {
            return {.ordinary = [](Runtime& r, Call& c, std::string_view op) {
                return crt::numbers(op,c,r.streams_,c.teb());
            }, .chain = Hot::Chain::Leaf};
        }
        if (library == "ucrtbase.dll" && crt::checked_string_export(name)) {
            return {.ordinary = [](Runtime& r, Call& c, std::string_view op) {
                return crt::checked_strings(op,c,r.streams_,c.teb());
            }, .chain = Hot::Chain::Leaf};
        }
        // Streams::attach already installs the default private buffer for
        // opened files. A second setvbuf would repeat handle lookup and, on
        // secure opens, reread the caller's output pointer after publication.
        if (Streams::supports_leaf(name)) {
            return {.ordinary = [](Runtime& r, Call& c, std::string_view op) -> std::optional<Va> {
                const auto result = r.streams_.dispatch(op,c,c.teb());
                if (result || op != "_fileno") return result;
                // Streams owns dynamically allocated FILEs, the CRT owns _iob.
                const auto offset = c.arg(0) - r.crt_iob();
                return offset <= 96 && offset % 48 == 0 ? offset / 48 : UINT32_MAX;
            }, .chain = Hot::Chain::Leaf};
        }
        static constexpr std::string_view extra[]{
            "_Getdays","_Getmonths","_Gettnames","_Strftime","_W_Getdays","_W_Getmonths","_W_Gettnames",
            "_Wcsftime","___lc_codepage_func","___lc_collate_cp_func","___lc_locale_name_func",
            "___mb_cur_max_func","__p___argc","__p___argv","__p___mb_cur_max","__p___wargv",
            "__p__commode","__p__environ","__p__fmode","__p__wenviron","__pctype_func","__pwctype_func",
            "__strncnt","_abs64","_aligned_free","_aligned_malloc","_aligned_msize","_aligned_realloc",
            "_atoi64","_atoi_l","_byteswap_uint64","_byteswap_ulong","_byteswap_ushort","_chdrive",
            "_chgsign","_chsize","_clearfp","_configthreadlocale","_configure_narrow_argv",
            "_configure_wide_argv","_control87","_controlfp","_copysign","_creat","_create_locale",
            "_dclass","_dpcomp","_dsign","_dupenv_s","_eof","_expand","_fdclass","_fdsign","_findclose",
            "_findfirst64","_findfirst64i32","_findnext64","_findnext64i32","_finite","_flushall",
            "_fpclass","_fpreset","_free_locale","_fullpath","_get_current_locale","_get_fmode",
            "_get_heap_handle","_get_initial_narrow_environment","_get_initial_wide_environment",
            "_get_narrow_winmain_command_line","_get_stream_buffer_pointers",
            "_get_wide_winmain_command_line","_getdcwd","_getdrive","_getmaxstdio","_getpid",
            "_heapmin","_i64toa","_i64tow","_initialize_narrow_environment",
            "_initialize_wide_environment",
            "_ismbblead","_ismbbtrail","_isnan","_iswctype_l","_itoa","_itow","_ldclass","_ldsign",
            "_lock","_locking","_ltoa","_ltow","_makepath","_mktemp","_nextafter","_pipe","_putenv",
            "_putenv_s","_putws","_query_new_mode","_recalloc","_scalb","_set_fmode","_set_new_mode",
            "_setmaxstdio","_sopen_dispatch","_splitpath","_statusfp","_strdup","_stricmp_l",
            "_stricoll","_strlwr","_strnicmp_l","_strrev","_strtod_l","_strtol_l","_strtoul_l",
            "_strupr","_swab","_tempnam","_ui64toa","_ui64tow","_ultoa","_ultow","_umask","_unlock",
            "_wcreat","_wcreate_locale","_wcsdup","_wcsicmp_l","_wcsicoll","_wcslwr","_wcsnicmp_l",
            "_wcsrev","_wcstod_l","_wcstol_l","_wcstoul_l","_wcsupr","_wdupenv_s","_wfindfirst64",
            "_wfindfirst64i32","_wfindnext64","_wfindnext64i32","_wfreopen","_wfullpath","_wgetdcwd",
            "_wgetenv","_wgetenv_s","_wmakepath","_wmktemp","_wputenv","_wputenv_s","_wsetlocale",
            "_wsopen_dispatch","_wsplitpath","_wtempnam","_wtmpnam","abs","atof","atoi","atol","atoll",
            "btowc","clock","div","fgetwc","fgetws","fputwc","fputws","freopen","fwprintf","getenv",
            "getenv_s","getwc","getwchar","is_wctype","iswctype","labs","ldiv","llabs","localeconv",
            "mbrlen","mbrtowc","mbsinit","mbsrtowcs","mbstowcs","mbtowc","putwc","rand","setbuf",
            "setlocale","srand","strcat","strcspn","strdup","strncpy","strpbrk","strspn","strstr",
            "strtof","strtoimax","strtok","strtold","strtoumax","strxfrm","tmpfile","tmpnam",
            "ungetwc","wcrtomb","wcscat","wcscpy","wcscspn","wcsncat","wcsncpy","wcspbrk","wcsrtombs",
            "wcsspn","wcsstr","wcstof","wcstoimax","wcstok","wcstold","wcstombs","wcstoumax",
            "wcsxfrm","wctob","wctomb"
        };
        static_assert(std::ranges::is_sorted(extra));
        if (has_name(extra) || crt::Locale::supports(name) || crt::Time::supports(name))
            return {.chain = Hot::Chain::Routed};
    }
    if (const auto scalar = crt::bind_scalar(name)) return {.scalar = scalar, .chain = Hot::Chain::Leaf};
    if (crt::math_export(name)) return {.handler = math, .chain = Hot::Chain::Leaf};
    return {};
}

} // namespace transmute::win64
