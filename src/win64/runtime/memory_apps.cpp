// Address space services with extended parameters, from the Microsoft Learn
// memoryapi.h reference: VirtualAlloc2, MapViewOfFile3, UnmapViewOfFile2 and
// their native forms. Placeholders themselves live in VirtualMemory (vm.cpp).
#include "win64/runtime/nt_util.hpp"

#include <array>
#include <bit>
#include <optional>

namespace transmute::win64 {
namespace {

using namespace nt_service;
using Entry = CoreOps::Entry;
using Handler = CoreOps::Handler;
using Placement = VirtualMemory::Placement;

constexpr Dword reserve = 0x2000, replace_placeholder = 0x4000, large_pages = 0x20000000;
constexpr Dword transient_boost = 1, preserve_placeholder = 2; // MEM_UNMAP_* and UnmapViewOfFile2
constexpr Dword parameter = 87, handle = 6, access = 5, address = 487;

// MEM_EXTENDED_PARAMETER[count]: a type in the low byte, then its value.
Placement requirements(Context& x, Va at, Dword count) {
    enum { Requirements = 1, Node = 2, Partition = 3, User = 4, Attributes = 5, Machine = 6 };
    Placement where;
    unsigned seen = 0;
    if (count && !at) throw Status{nt::invalid_parameter};
    for (Dword i = 0; i < count; ++i) {
        const auto [kind,value] = x.m.read<std::array<Va,2>>(at+16*i);
        const auto type = kind & 0xff;
        if (type < Requirements || type > Machine || seen >> type & 1) throw Status{nt::invalid_parameter};
        seen |= 1u << type;
        if (type == Requirements) {
            if (!value) throw Status{nt::invalid_parameter};
            const auto fields = x.m.read<std::array<Va,3>>(value);
            where = {fields[0],fields[1],fields[2]};
        } else if (type != Node && value) { // the preferred NUMA node is a hint
            throw Status{nt::invalid_parameter};
        }
    }
    return where;
}
Dword status_from(unsigned error) { return error == 8 ? 0xc0000017 : status_of(error); } // STATUS_NO_MEMORY
Dword win32_from(Dword status) {
    switch (status) {
    case nt::access_violation: return 998;
    case nt::invalid_handle: return handle;
    case nt::denied: return access;
    default: return parameter;
    }
}
// Run a Win32 service; failures set the last error and return zero.
template <class Body> Va win32_service(Context& x, Body body) {
    try { return body(); }
    catch (const Status& e) { return x.fail(win32_from(e.value)); }
    catch (const FileError& e) { return x.fail(e.code); }
    catch (const MemoryFault&) { return x.fail(998); }
}
// The FILE_MAP_* access of a view with this page protection.
unsigned view_access(Dword protect) {
    switch (protect & 0xff) {
    case 0x02: return 4;
    case 0x04: return 6;
    case 0x08: return 1;
    case 0x10: case 0x20: return 0x24;
    case 0x40: return 0x26;
    case 0x80: return 0x21;
    default: throw Status{bad_protection};
    }
}
bool executable(Dword protect) { return protect & 0xf0; }

} // namespace

std::span<const CoreOps::Entry> CoreOps::address_space() {
    static constexpr auto own_process = [](Context& x, Va process) {
        if (process == process_self) return;
        const auto id = process ? Dword(invoke(x,K,"GetProcessId",{process})) : 0;
        if (!id) throw Status{nt::invalid_handle};
        if (id != Dword(invoke(x,K,"GetCurrentProcessId",{}))) throw Status{nt::denied};
    };
    // (process, address, size, type, protection[, parameters, count])
    static constexpr auto allocate = [](Context& x, bool extended) -> Va {
        return win32_service(x,[&]() -> Va {
            const auto where = extended ? requirements(x,x.arg(5),x.arg32(6)) : Placement{};
            if (extended && x.arg(0)) own_process(x,x.arg(0));
            const unsigned at = extended ? 1 : 0;
            if (x.name.ends_with("FromApp") && executable(x.arg32(at+3))) return x.fail(parameter);
            const auto got = x.r.vm_.allocate_pages(x.arg(at),x.arg(at+1),x.arg32(at+2),x.arg32(at+3),where);
            return got.address ? got.address : x.fail(got.error);
        });
    };
    static constexpr auto map = [](Context& x, Va section, Va base, Va offset, Va bytes, Dword type, Dword protect,
                                   const Placement& where) -> Va {
        if (type & large_pages) throw FileError(1314,"large pages unavailable");
        if (type & ~(reserve | replace_placeholder)) throw Status{nt::invalid_parameter};
        FileApi::ViewRequest view;
        view.section = section;
        view.offset = offset;
        view.bytes = bytes;
        view.address = base;
        view.access = view_access(protect);
        const bool limited = where.lowest || where.highest || where.alignment;
        if (limited && base) throw Status{nt::invalid_parameter};
        if (type & replace_placeholder) {
            if (!base) throw Status{nt::invalid_parameter};
            view.replaces = &x.r.vm_;
        } else if (limited) view.within = {&x.r.vm_,where};
        return x.r.file_api_.map_view(x.m,view);
    };
    // (section, process, address, offset, size, type, protection, parameters, count)
    static constexpr Handler map_file = [](Context& x) {
        return win32_service(x,[&]() -> Va {
            const auto where = requirements(x,x.arg(7),x.arg32(8));
            if (x.arg(1)) own_process(x,x.arg(1));
            if (x.name.ends_with("FromApp") && executable(x.arg32(6))) return x.fail(parameter);
            return map(x,x.arg(0),x.arg(2),x.arg(3),x.arg(4),x.arg32(5),x.arg32(6),where);
        });
    };
    static constexpr auto unmap = [](Context& x, Va base, Dword flags) -> Va {
        if (flags & ~(transient_boost | preserve_placeholder)) return x.fail(parameter);
        return win32_service(x,[&]() -> Va {
            x.r.file_api_.unmap_view(x.m,base,flags & preserve_placeholder ? &x.r.vm_ : nullptr);
            return 1;
        });
    };

    static constexpr Entry entries[]{
        {K,"VirtualAlloc2",[](Context& x) { return allocate(x,true); }},
        {K,"VirtualAlloc2FromApp",[](Context& x) { return allocate(x,true); }},
        {K,"VirtualAllocFromApp",[](Context& x) { return allocate(x,false); }},
        {K,"MapViewOfFile3",map_file},
        {K,"MapViewOfFile3FromApp",map_file},
        {K,"UnmapViewOfFileEx",[](Context& x) { return unmap(x,x.arg(0),x.arg32(1)); }},
        {K,"UnmapViewOfFile2",[](Context& x) { // (process, address, flags)
            return win32_service(x,[&]() -> Va {
                own_process(x,x.arg(0));
                return unmap(x,x.arg(1),x.arg32(2));
            });
        }},
        {T,"NtAllocateVirtualMemory",[](Context& x) { return native(x,[&]() -> Va {
            // (process, base*, zero bits, size*, type, protection)
            Placement where;
            const auto bits = x.arg(2);
            if (bits > 21 && bits < 32) throw Status{0xc00000f1}; // STATUS_INVALID_PARAMETER_3
            const auto base = x.m.read<Va>(x.arg(1)), size = x.m.read<Va>(x.arg(3));
            // Up to 31 a number of upper bits below 4 GiB, then a mask in
            // which only the leading zeros count.
            if (bits) where.highest = bits < 32 ? 0xffffffffu >> bits : ~Va{} >> std::countl_zero(bits);
            where.highest = std::min<Va>(where.highest,0x7ffffffeffff);
            if (base) where = {};
            if (const auto child = x.r.process_.remote(x.arg(0)); child && child->child) {
                const auto got = win32(x,"VirtualAllocEx",{x.arg(0),base,size,x.arg32(4),x.arg32(5)});
                x.m.write<Va>(x.arg(1),got);
                x.m.write<Va>(x.arg(3),(((base ? base : got)+size+4095) & ~Va{4095})-got);
                return 0;
            }
            own_process(x,x.arg(0));
            constexpr Dword known = 0x21383000; // commit, reserve, reset, top down, write watch, undo, large pages
            if (!size) throw Status{0xc00000f2}; // STATUS_INVALID_PARAMETER_4
            if (x.arg32(4) & ~known) throw Status{nt::invalid_parameter};
            const auto got = x.r.vm_.allocate_pages(base,size,x.arg32(4),x.arg32(5),where);
            if (!got.address) throw Status{status_from(got.error)};
            const auto end = ((base ? base : got.address)+size+4095) & ~Va{4095};
            x.m.write<Va>(x.arg(1),got.address);
            x.m.write<Va>(x.arg(3),end-got.address);
            return 0;
        }); }},
        {T,"NtAllocateVirtualMemoryEx",[](Context& x) { return native(x,[&]() -> Va {
            // (process, base*, size*, type, protection, parameters, count)
            const auto where = requirements(x,x.arg(5),x.arg32(6));
            const auto base = x.m.read<Va>(x.arg(1)), size = x.m.read<Va>(x.arg(2));
            own_process(x,x.arg(0));
            if (!size) throw Status{nt::invalid_parameter};
            const auto got = x.r.vm_.allocate_pages(base,size,x.arg32(3),x.arg32(4),where);
            if (!got.address) throw Status{status_from(got.error)};
            const auto end = ((base ? base : got.address)+size+4095) & ~Va{4095};
            x.m.write<Va>(x.arg(1),got.address);
            x.m.write<Va>(x.arg(2),end-got.address);
            return 0;
        }); }},
        {T,"NtSetInformationVirtualMemory",[](Context& x) { return native(x,[&]() -> Va {
            // (process, class, count, MEMORY_RANGE_ENTRY[], information, length).
            // VmPrefetchInformation is a hint about the ranges.
            constexpr Dword second = 0xc00000f0; // STATUS_INVALID_PARAMETER_2
            if (x.arg32(1)) throw Status{second};
            if (!x.arg(4)) throw Status{second+3};
            if (x.arg32(5) != 4) throw Status{second+4};
            if (!x.arg(2)) throw Status{second+1};
            for (Va i = 0; i < x.arg(2); ++i)
                if (!x.m.read<std::array<Va,2>>(x.arg(3)+16*i)[1]) throw Status{second+2};
            own_process(x,x.arg(0));
            return 0;
        }); }},
        {T,"NtMapViewOfSectionEx",[](Context& x) { return native(x,[&]() -> Va {
            // (section, process, base*, offset*, size*, type, protection, parameters, count)
            const auto where = requirements(x,x.arg(7),x.arg32(8));
            const auto base = x.m.read<Va>(x.arg(2)), size = x.m.read<Va>(x.arg(4));
            const auto offset = x.arg(3) ? x.m.read<Va>(x.arg(3)) : 0;
            const auto info = x.r.file_api_.section_info(x.arg(0));
            if (!info) throw Status{nt::invalid_handle};
            own_process(x,x.arg(1));
            const auto page = x.arg32(5) & replace_placeholder ? 0xfff : 0xffff;
            if ((base | offset) & page) throw Status{0xc0000220}; // STATUS_MAPPED_ALIGNMENT
            if (offset >= info->size || size > info->size-offset) throw Status{invalid_view};
            const auto view = map(x,x.arg(0),base,offset,size,x.arg32(5),x.arg32(6),where);
            x.m.write<Va>(x.arg(2),view);
            x.m.write<Va>(x.arg(4),((size ? size : info->size-offset)+4095) & ~Va{4095});
            return 0;
        }); }},
        {T,"NtUnmapViewOfSectionEx",[](Context& x) { return native(x,[&]() -> Va {
            // (process, base, flags)
            constexpr Dword not_mapped = 0xc0000019; // STATUS_NOT_MAPPED_VIEW
            own_process(x,x.arg(0));
            if (x.arg32(2) & ~(transient_boost | preserve_placeholder)) throw Status{nt::invalid_parameter};
            try {
                x.r.file_api_.unmap_view(x.m,x.arg(1),x.arg32(2) & preserve_placeholder ? &x.r.vm_ : nullptr);
            } catch (const FileError&) { throw Status{not_mapped}; }
            return 0;
        }); }},
    };
    return entries;
}

} // namespace transmute::win64
