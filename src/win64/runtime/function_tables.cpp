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
            if (std::ranges::any_of(callbacks_,[&](const auto& pair) { return pair.second.identifier == identifier; }))
                return 0;
            callbacks_.emplace_hint(next,base,Callback{identifier,base,length,callback,c.arg(4)});
            return 1;
        }
        if (name == "RtlDeleteFunctionTable") {
            // A callback identifier has both low bits set, but so may an
            // unaligned table: both registrations are searched.
            if ((c.arg(0) & 3) == 3 && std::erase_if(callbacks_,[&](const auto& pair) {
                    return pair.second.identifier == c.arg(0);
                })) return 1;
            // One registration per call: a table added twice needs two deletes.
            const auto it = std::ranges::find_if(tables_,[&](const Table& table) {
                return !table.token && table.entries == c.arg(0);
            });
            if (it == tables_.end()) return 0;
            tables_.erase(it);
            return 1;
        }
        if (name == "RtlGrowFunctionTable" || name == "RtlDeleteGrowableFunctionTable") {
            if (!c.arg(0)) return 0;
            const auto it = std::ranges::find_if(tables_,[&](const Table& table) {
                return table.token == c.arg(0);
            });
            if (it == tables_.end()) return 0;
            if (name == "RtlDeleteGrowableFunctionTable") {
                tables_.erase(it);
            } else {
                auto& table = *it;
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
        if (!growable) {
            // RtlAddFunctionTable only records the table. Windows accepts
            // unaligned, empty, unsorted and repeated registrations; the range
            // spans the lowest BeginAddress to the highest EndAddress.
            if (count > UINT32_MAX / sizeof(Function) || address >= address_limit ||
                count * sizeof(Function) > address_limit - address) return 0;
            const auto base = c.arg(2);
            Dword low = UINT32_MAX, high = 0;
            for (Dword i = 0; i < count; ++i) {
                const auto fn = c.memory.read<Function>(address + i * sizeof(Function));
                low = std::min(low,fn.begin);
                high = std::max(high,fn.end);
            }
            const Va first = count ? base + low : base, end = count ? base + high : base;
            tables_.push_back(Table{0,first,base,end,address,count,count,high});
            return 1;
        }
        const auto capacity = Dword(c.arg(3));
        const auto base = c.arg(4);
        const auto end = c.arg(5);
        // A growable table is searched as it grows, so its entries stay sorted
        // and inside [base, end).
        if (!capacity || count > capacity || capacity > UINT32_MAX / sizeof(Function) ||
            !address || (address & 3) || address >= address_limit ||
            capacity * sizeof(Function) > address_limit - address ||
            base >= end || end > address_limit || !c.arg(0)) return bad_argument;
        Dword last{};
        if (!validate(c.memory,address,end-base,0,count,last)) return bad_argument;
        const auto token = next_++;
        tables_.push_back(Table{token,base,base,end,address,count,capacity,last});
        try { c.memory.write(c.arg(0),token); }
        catch (...) { tables_.pop_back(); throw; }
        return 0;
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
    const auto it = std::ranges::find_if(tables_,[&](const Table& table) {
        return table.count && pc >= table.first && pc < table.end;
    });
    if (it == tables_.end()) return std::nullopt;
    const auto& table = *it;
    // The registered range constrains ControlPc. A handler or UNWIND_INFO
    // can reside outside that range at another valid 32-bit RVA.
    const auto size = Dword(std::min<Va>(address_limit-table.base,UINT32_MAX));
    return SehModule{table.base,size,{0,Dword(table.count * sizeof(Function))},table.entries};
}

} // namespace transmute::win64
