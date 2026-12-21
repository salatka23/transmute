#include "win64/runtime/function_tables.hpp"
#include "win64/abi/call.hpp"

#include <algorithm>
#include <limits>

namespace transmute::win64 {
namespace {

using Dword = std::uint32_t;
constexpr Va address_limit = Va{1} << 47;
constexpr Dword bad_argument = 0xc000000du, access_fault = 0xc0000005u, no_memory = 0xc0000017u;

// The three RVAs in each entry are relative to the code base. The table
// itself need not be in the allocation containing the generated instructions.
struct Function {
    Dword begin, end, unwind;
};
static_assert(sizeof(Function) == 12);

bool validate(Memory& memory, Va address, Va length, Dword first, Dword count, Dword& last) {
    for (Dword i = first; i < count; ++i) {
        const auto fn = memory.read<Function>(address + i * sizeof(Function));
        if (fn.begin < last || fn.begin >= fn.end || fn.end > length || (fn.unwind & 2)) return false;
        last = fn.end;
    }
    return true;
}

} // namespace

bool FunctionTables::supports(std::string_view name) {
    return name == "RtlAddFunctionTable" || name == "RtlDeleteFunctionTable" ||
           name == "RtlAddGrowableFunctionTable" || name == "RtlDeleteGrowableFunctionTable" ||
           name == "RtlGrowFunctionTable" || name == "RtlInstallFunctionTableCallback";
}

Va FunctionTables::dispatch(std::string_view name, Call& c) {
    const bool growable = name == "RtlAddGrowableFunctionTable";
    try {
        std::lock_guard lock(mutex_);
        if (name == "RtlInstallFunctionTableCallback") {
            // The identifier's two low bits must be set; the range must not
            // overlap another dynamic registration.
            const Va identifier = c.arg(0), base = c.arg(1), length = Dword(c.arg(2));
            const auto callback = c.arg(3);
            if ((identifier & 3) != 3 || !callback || !length || base >= address_limit ||
                length > address_limit - base) return 0;
            const auto end = base + length;
            auto next = callbacks_.lower_bound(base);
            if ((next != callbacks_.end() && next->first < end) ||
                (next != callbacks_.begin() && std::prev(next)->second.base + std::prev(next)->second.length > base))
                return 0;
            auto table = ranges_.lower_bound(base);
            if ((table != ranges_.end() && table->first < end) ||
                (table != ranges_.begin() && std::prev(table)->second.end > base)) return 0;
            if (std::ranges::any_of(callbacks_,[&](const auto& pair) { return pair.second.identifier == identifier; }))
                return 0;
            callbacks_.emplace_hint(next,base,Callback{identifier,base,length,callback,c.arg(4)});
            return 1;
        }
        if (name == "RtlDeleteFunctionTable") {
            if ((c.arg(0) & 3) == 3) {
                return std::erase_if(callbacks_,[&](const auto& pair) {
                    return pair.second.identifier == c.arg(0);
                }) != 0;
            }
            return std::erase_if(ranges_,[&](const auto& pair) {
                return !pair.second.token && pair.second.entries == c.arg(0);
            }) != 0;
        }
        if (name == "RtlGrowFunctionTable" || name == "RtlDeleteGrowableFunctionTable") {
            if (!c.arg(0)) return 0;
            const auto it = std::find_if(ranges_.begin(),ranges_.end(),[&](const auto& pair) {
                return pair.second.token == c.arg(0);
            });
            if (it == ranges_.end()) return 0;
            if (name == "RtlDeleteGrowableFunctionTable") {
                ranges_.erase(it);
            } else {
                auto& table = it->second;
                const auto n = Dword(c.arg(1));
                auto last = table.last;
                if (table.count < n && n <= table.capacity &&
                    validate(c.memory,table.entries,table.end-table.base,table.count,n,last)) {
                    table.last = last;
                    table.count = n;
                }
            }
            return 0;
        }

        const auto address = c.arg(growable ? 1 : 0);
        const auto count = Dword(c.arg(growable ? 2 : 1));
        const auto capacity = growable ? Dword(c.arg(3)) : count;
        const auto base = c.arg(growable ? 4 : 2);
        auto end = growable ? c.arg(5) : address_limit;
        const auto bad = growable ? bad_argument : 0;
        if (!capacity || count > capacity || capacity > UINT32_MAX / sizeof(Function) ||
            !address || (address & 3) || address >= address_limit ||
            capacity * sizeof(Function) > address_limit - address ||
            base >= end || end > address_limit || (growable && !c.arg(0))) return bad;

        Dword last{};
        if (!validate(c.memory,address,end-base,0,count,last)) return bad;
        Va first = base;
        if (!growable) {
            first += c.memory.read<Dword>(address);
            end = base + last;
        }
        // Reject ambiguous ranges and duplicate registrations. Fixed tables
        // sharing an image base can still cover disjoint groups of functions.
        auto next = ranges_.lower_bound(first);
        if ((next != ranges_.end() && next->first < end) ||
            (next != ranges_.begin() && std::prev(next)->second.end > first) ||
            std::ranges::any_of(ranges_,[&](const auto& pair) { return pair.second.entries == address; }))
            return bad;
        const auto token = growable ? next_++ : 0;
        auto it = ranges_.emplace_hint(next,first,Table{token,base,end,address,count,capacity,last});
        if (growable) {
            try { c.memory.write(c.arg(0),token); }
            catch (...) { ranges_.erase(it); throw; }
        }
        return !growable;
    } catch (const MemoryFault&) {
        return growable ? access_fault : 0;
    } catch (const std::bad_alloc&) {
        return growable ? no_memory : 0;
    }
}

std::optional<FunctionTables::Callback> FunctionTables::callback_for(Va pc) const {
    std::lock_guard lock(mutex_);
    auto next = callbacks_.upper_bound(pc);
    if (next == callbacks_.begin()) return std::nullopt;
    const auto& entry = std::prev(next)->second;
    if (pc - entry.base >= entry.length) return std::nullopt;
    return entry;
}

std::optional<SehModule> FunctionTables::lookup(Va pc) const {
    std::lock_guard lock(mutex_);
    auto next = ranges_.upper_bound(pc);
    if (next == ranges_.begin()) return std::nullopt;
    const auto& table = std::prev(next)->second;
    if (pc >= table.end || !table.count) return std::nullopt;
    // The registered range constrains ControlPc. A handler or UNWIND_INFO
    // can reside outside that range at another valid 32-bit RVA.
    const auto size = Dword(std::min<Va>(address_limit-table.base,UINT32_MAX));
    return SehModule{table.base,size,{0,Dword(table.count * sizeof(Function))},table.entries};
}

} // namespace transmute::win64
