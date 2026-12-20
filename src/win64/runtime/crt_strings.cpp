#include "win64/runtime/crt_strings.hpp"
#include "win64/runtime/vm.hpp"

#include <algorithm>
#include <array>
#include <bitset>
#include <cstring>

namespace transmute::win64::crt {
namespace {
using Name = std::string_view;

template<class Unit>
Va string_call(Name name,Call& c,VirtualMemory& heap) {
    constexpr auto width=sizeof(Unit);
    auto& m=c.memory;
    auto read=[&](Va base,Va n) { return m.read<Unit>(base+n*width); };
    auto first=c.arg(0);
    if (name=="memchr") {
        const auto needle=static_cast<Unit>(c.arg(1));
        const auto count=c.arg(2);
        // Keep each read within the current guest page, including a match
        // immediately before a guard page or an uncommitted reservation.
        std::array<std::uint8_t,page_size> buffer;
        for (Va offset=0;offset<count;) {
            auto n=std::min<Va>(count-offset,page_size-((first+offset)%page_size));
            m.read(first+offset,buffer.data(),n);
            if (auto match=std::memchr(buffer.data(),needle,n))
                return first+offset+(static_cast<const std::uint8_t*>(match)-buffer.data());
            offset+=n;
        }
        return 0;
    }
    if (name.ends_with("spn") || name.ends_with("pbrk")) {
        const auto set=c.arg(1);
        std::bitset<1u << (width*8)> members;
        for (Va i=0;;++i) {
            const auto unit=read(set,i);
            if (!unit) break;
            members.set(unit);
        }
        const bool pointer=name.ends_with("pbrk");
        const bool reject=pointer || name.ends_with("cspn");
        for (Va n=0;;++n) {
            const auto unit=read(first,n);
            if (!unit) return pointer ? 0 : n;
            if (members.test(unit)==reject) return pointer ? first+width*n : n;
        }
    }
    if (name.ends_with("nlen")) {
        const auto limit=c.arg(1);
        Va n=0;
        while (n<limit && read(first,n)) ++n;
        return n;
    }
    if (name.ends_with("cmp")) {
        const auto second=c.arg(1);
        const bool insensitive=name.ends_with("icmp");
        const auto limit=name.ends_with("ncmp") || name.ends_with("nicmp") ? c.arg(2) : ~Va{};
        // The default CRT locale is C. Narrow comparisons use unsigned bytes.
        auto fold=[&](unsigned x) { return insensitive && x>='A' && x<='Z' ? x+32 : x; };
        for (Va n=0;n<limit;++n) {
            unsigned a=fold(read(first,n)), b=fold(read(second,n));
            if (a!=b || !a) return a-b;
        }
        return 0;
    }
    if (name.ends_with("chr")) {
        auto sought=static_cast<Unit>(c.arg(1));
        const bool last=name=="strrchr";
        Va result=0;
        for (Va n=0;;++n) {
            auto value=read(first,n);
            if (value==sought) {
                result=first+n*width;
                if (!last) return result;
            }
            if (!value) return result;
        }
    }
    if (name.ends_with("str")) {
        const auto needle=c.arg(1);
        auto start=read(needle,0);
        if (!start) return first;
        for (Va n=0;;++n) {
            auto value=read(first,n);
            if (!value) return 0;
            if (value!=start) continue;
            for (Va j=1;;++j) {
                auto next=read(needle,j);
                if (!next) return first+n*width;
                if (read(first,n+j)!=next) break;
            }
        }
    }
    if (name.ends_with("dup")) {
        if (!first) return 0;
        Va n=0;
        while (read(first,n)) ++n;
        auto out=heap.allocate((n+1)*width);
        if (out) for (Va i=0;i<=n;++i) m.write(out+width*i,read(first,i));
        return out;
    }
    const auto src=c.arg(1);
    const bool padded=name.ends_with("ncpy");
    const auto limit=padded ? c.arg(2) : ~Va{};
    Va off=0;
    if (name.ends_with("cat")) while (read(first,off)) ++off;
    for (Va i=0;i<limit;++i) {
        auto ch=read(src,i);
        m.write(first+width*(off+i),ch);
        if (!ch) {
            if (padded) {
                std::array<Unit,256> zeros{};
                for (++i;i<limit;) {
                    auto n=std::min<Va>(limit-i,zeros.size());
                    m.write(first+width*i,zeros.data(),n*width);
                    i+=n;
                }
            }
            break;
        }
    }
    return first;
}
} // namespace

bool string_export(Name name) {
    constexpr Name names[]{
        "strcmp","wcscmp","strncmp","wcsncmp","_stricmp","_wcsicmp","_strnicmp","_wcsnicmp",
        "strspn","wcsspn","strcspn","wcscspn","strpbrk","wcspbrk",
        "memchr","strchr","strrchr","wcschr","strstr","wcsstr","strnlen","wcsnlen",
        "wcscpy","strncpy","wcsncpy","strcat","wcscat","_strdup","_wcsdup"
    };
    return std::ranges::find(names,name)!=std::end(names);
}

std::optional<Va> strings(Name name,Call& c,VirtualMemory& heap) {
    if (!string_export(name)) return std::nullopt;
    return name.starts_with("wcs") || name.starts_with("_wcs") ?
        string_call<std::uint16_t>(name,c,heap) : string_call<std::uint8_t>(name,c,heap);
}
} // namespace transmute::win64::crt
