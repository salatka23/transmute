#include "win64/runtime/crt_strings.hpp"
#include "win64/runtime/streams.hpp"
#include "win64/runtime/vm.hpp"

#include <algorithm>
#include <array>
#include <bitset>
#include <cstring>

namespace transmute::win64::crt {
namespace {
using Name = std::string_view;

void transfer(Memory& m,Va dst,Va src,Va bytes);

template<class Unit>
Va string_call(Name name,Call& c,VirtualMemory& heap) {
    constexpr auto width=sizeof(Unit);
    auto& m=c.memory;
    GuestReader reader(m);
    auto read=[&](Va base,Va n) { return reader.read<Unit>(base+n*width); };
    auto first=c.arg(0);
    if (name=="memchr") {
        const auto needle=static_cast<Unit>(c.arg(1));
        const auto count=c.arg(2);
        // Keep each read within the current guest page, including a match
        // immediately before a guard page or an uncommitted reservation.
        std::array<std::uint8_t,page_size> buffer;
        for (Va offset=0;offset<count;) {
            auto n=std::min<Va>(count-offset,page_size-((first+offset)%page_size));
            const auto* p=direct_span(m,first+offset,n,fast_read);
            if (!p) {
                m.read(first+offset,buffer.data(),n);
                p=reinterpret_cast<const std::byte*>(buffer.data());
            }
            if (auto match=std::memchr(p,needle,n))
                return first+offset+(static_cast<const std::byte*>(match)-p);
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
        return reader.length<Unit>(first,c.arg(1));
    }
    if (name.ends_with("cmp")) {
        const auto second=c.arg(1);
        GuestReader other(m);
        const bool insensitive=name.ends_with("icmp");
        const auto limit=name.ends_with("ncmp") || name.ends_with("nicmp") ? c.arg(2) : ~Va{};
        // The default CRT locale is C. Narrow comparisons use unsigned bytes.
        auto fold=[&](unsigned x) { return insensitive && x>='A' && x<='Z' ? x+32 : x; };
        for (Va n=0;n<limit;++n) {
            unsigned a=fold(read(first,n)), b=fold(other.read<Unit>(second+n*width));
            if (a==b) { if (!a) return 0; continue; }
            // Programs store these results: the order alone, as in Windows.
            // wcsncmp returns the difference there. HotServices agrees.
            if (name=="strcmp" || name=="wcscmp" || name=="strncmp") return a<b ? static_cast<unsigned>(-1) : 1u;
            return a-b;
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
        GuestReader pattern(m);
        auto start=pattern.read<Unit>(needle);
        if (!start) return first;
        for (Va n=0;;++n) {
            auto value=read(first,n);
            if (!value) return 0;
            if (value!=start) continue;
            for (Va j=1;;++j) {
                auto next=pattern.read<Unit>(needle+j*width);
                if (!next) return first+n*width;
                if (read(first,n+j)!=next) break;
            }
        }
    }
    if (name.ends_with("dup")) {
        if (!first) return 0;
        const auto n=reader.length<Unit>(first,~Va{});
        auto out=heap.allocate((n+1)*width);
        if (out) transfer(m,out,first,(n+1)*width);
        return out;
    }
    const auto src=c.arg(1);
    const bool padded=name.ends_with("ncpy");
    const auto limit=padded ? c.arg(2) : ~Va{};
    Va off=0;
    if (name.ends_with("cat")) off=reader.length<Unit>(first,~Va{});
    for (Va i=0;i<limit;) {
        const auto in=src+width*i, out=first+width*(off+i);
        const auto count=std::min({limit-i,(page_size-in%page_size)/width,(page_size-out%page_size)/width});
        // Keep the original forward-copy behavior for overlapping strings
        // and the precise order of faults on split or inaccessible pages.
        const auto* p=count && (out<=in || out-in>=count*width) ? direct_span(m,in,count*width,fast_read) : nullptr;
        if (auto* q=p ? direct_span(m,out,count*width,fast_write) : nullptr) {
            const auto n=reader.length<Unit>(in,count);
            const bool terminated=n<count;
            std::memmove(q,p,(n+terminated)*width);
            i+=n+terminated;
            if (!terminated) continue;
        } else {
            const auto stop=i+std::max<Va>(1,count);
            Unit ch;
            do {
                ch=read(src,i);
                m.write(first+width*(off+i),ch);
                ++i;
            } while (ch && i<stop);
            if (ch) continue;
        }
        if (padded) {
            static constexpr std::array<Unit,256> zeros{};
            while (i<limit) {
                auto n=std::min<Va>(limit-i,zeros.size());
                m.write(first+width*i,zeros.data(),n*width);
                i+=n;
            }
        }
        break;
    }
    return first;
}

// Keep the checked UCRT entry points separate from the legacy export set.
enum class Op { copy, copy_n, append, append_n, copy_memory, move_memory, token, set, set_n };
struct CheckedName { Name narrow, wide; Op op; };
constexpr CheckedName checked_names[]{
    {"strcpy_s", "wcscpy_s", Op::copy},
    {"strncpy_s", "wcsncpy_s", Op::copy_n},
    {"strcat_s", "wcscat_s", Op::append},
    {"strncat_s", "wcsncat_s", Op::append_n},
    {"memcpy_s", "wmemcpy_s", Op::copy_memory},
    {"memmove_s", "wmemmove_s", Op::move_memory},
    {"strtok_s", "wcstok_s", Op::token},
    {"_strset_s", "_wcsset_s", Op::set},
    {"_strnset_s", "_wcsnset_s", Op::set_n}
};

const CheckedName* checked_name(Name name) {
    for (const auto& entry:checked_names)
        if (name==entry.narrow || name==entry.wide) return &entry;
    return nullptr;
}

constexpr unsigned invalid=22, range=34, bad_address=14, truncated=80;
constexpr Va truncate_count=~Va{}, rsize_max=truncate_count>>1;

// Multi-store operations can end on a page with different permissions.
// Validate the bytes that will change, without probing unused capacity.
void check_split_write(Memory& m,Va dst,Va bytes) {
    if (bytes>page_size-dst%page_size) m.check_write(dst,bytes);
}

// src == 0 requests the full destination reset required by memcpy_s.
// Keep scratch independent of guest sizes and preserve overlap across blocks.
void transfer(Memory& m,Va dst,Va src,Va bytes) {
    if (!bytes) return;
    if (auto* out=direct_span(m,dst,bytes,fast_write)) {
        if (!src) { std::memset(out,0,bytes); return; }
        if (const auto* in=direct_span(m,src,bytes,fast_read)) {
            std::memmove(out,in,bytes);
            return;
        }
    }
    std::array<std::uint8_t,page_size> block;
    if (!src) block.fill(0);
    const bool backwards=src && dst>src && dst-src<bytes;
    for (Va done=0;done<bytes;) {
        const auto n=std::min<Va>(bytes-done,block.size());
        const auto offset=backwards ? bytes-done-n : done;
        if (src) m.read(src+offset,block.data(),n);
        m.write(dst+offset,block.data(),n);
        done+=n;
    }
}

unsigned checked_memory(Call& c,Op op,Va width) {
    const Va dst=c.arg(0), capacity=c.arg(1), src=c.arg(2), count=c.arg(3);
    if (!count) return 0;
    if (!dst || capacity>rsize_max) return invalid;
    // Validate in elements before scaling a possibly enormous wide count.
    const unsigned error=!src ? invalid : count>capacity ? range : 0;
    if (error && op==Op::move_memory) return error;
    const Va bytes=(error ? capacity : count)*width;
    check_split_write(c.memory,dst,bytes);
    transfer(c.memory,dst,error ? 0 : src,bytes);
    return error;
}

template<class Unit>
Va bounded_length(Memory& m,Va address,Va limit) {
    return GuestReader(m).length<Unit>(address,limit);
}

template<class Unit>
unsigned checked_text(Call& c,Op op) {
    constexpr auto width=sizeof(Unit);
    auto& m=c.memory;
    const Va dst=c.arg(0), capacity=c.arg(1), arg=c.arg(2);
    const bool counted=op==Op::copy_n || op==Op::append_n || op==Op::set_n;
    const Va count=counted ? c.arg(3) : truncate_count;
    if (!count && !dst && !capacity) return 0;
    if (!dst || !capacity || capacity>rsize_max) return invalid;
    auto reset=[&](unsigned error) {
        m.write(dst,Unit{});
        return error;
    };

    const bool setting=op==Op::set || op==Op::set_n;
    if (!setting && count && !arg) return reset(invalid);
    const bool append=op==Op::append || op==Op::append_n;
    const Va length=append || setting ? bounded_length<Unit>(m,dst,capacity) : 0;
    if (length==capacity) return reset(invalid);
    if (setting) {
        if (counted && count>capacity) return reset(invalid);
        const auto n=std::min(length,count);
        check_split_write(m,dst,n*width);
        for (Va i=0;i<n;++i) m.write(dst+i*width,static_cast<Unit>(arg));
        return 0;
    }
    if (append && !count) return 0;

    const auto room=capacity-length;
    const auto target=dst+length*width;
    if (arg<=target && target-arg<=std::min(room,count)*width && target-arg<=bounded_length<Unit>(m,arg,std::min(room,count))*width) {
        // The copy runs forward, so a source that overlaps it repeats.
        for (Va i=0;i<room;++i) {
            const auto unit=i<count ? m.read<Unit>(arg+i*width) : Unit{};
            m.write(target+i*width,unit);
            if (!unit) return 0;
        }
        if (count!=truncate_count || !counted) return reset(range);
        m.write(dst+(capacity-1)*width,Unit{});
        return truncated;
    }

    // Inspect at most the available space, including the slot for the NUL.
    // A finite count may end at an unreadable page without a terminator.
    auto n=bounded_length<Unit>(m,arg,std::min(room,count));
    const bool shortened=n==room;
    const auto out=target;
    if (shortened) {
        if (!counted || count!=truncate_count) {
            // Only the first element is cleared after the copy has failed.
            check_split_write(m,dst,capacity*width);
            transfer(m,out,arg,room*width);
            return reset(range);
        }
        --n;
    }
    check_split_write(m,out,(n+1)*width);
    transfer(m,out,arg,n*width);
    m.write(out+n*width,Unit{});
    return shortened ? truncated : 0;
}

// nullopt denotes an invalid call. A zero guest pointer with a valid
// context instead means the input is exhausted and leaves errno alone.
template<class Unit>
std::optional<Va> next_token(Call& c) {
    constexpr auto width=sizeof(Unit);
    auto& m=c.memory;
    const Va input=c.arg(0), delimiters=c.arg(1), context=c.arg(2);
    if (!delimiters || !context) return std::nullopt;
    Va p=input ? input : m.read<Va>(context);
    if (!p) return std::nullopt;
    std::bitset<1u << (width*8)> members;
    GuestReader reader(m);
    for (Va d=delimiters;;d+=width) {
        const auto unit=reader.read<Unit>(d);
        if (!unit) break;
        members.set(unit);
    }
    auto unit=reader.read<Unit>(p);
    while (members.test(unit)) {
        p+=width;
        unit=reader.read<Unit>(p);
    }
    const Va start=p;
    while (unit && !members.test(unit)) {
        p+=width;
        unit=reader.read<Unit>(p);
    }
    m.check_write(context,sizeof(Va));
    if (unit) {
        m.write(p,Unit{});
        p+=width;
    }
    m.write(context,p);
    return p==start ? 0 : start;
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

bool checked_string_export(Name name) {
    return checked_name(name)!=nullptr;
}

std::optional<Va> checked_strings(Name name,Call& c,Streams& streams,Va teb) {
    const auto* entry=checked_name(name);
    if (!entry) return std::nullopt;
    const auto op=entry->op;
    const bool wide=name==entry->wide;
    unsigned error;
    try {
        if (op==Op::token) {
            const auto token=wide ? next_token<std::uint16_t>(c) : next_token<std::uint8_t>(c);
            if (token) return token;
            error=invalid;
        } else if (op==Op::copy_memory || op==Op::move_memory) {
            error=checked_memory(c,op,wide ? 2 : 1);
        } else {
            error=wide ? checked_text<std::uint16_t>(c,op) : checked_text<std::uint8_t>(c,op);
        }
    } catch (const MemoryFault&) { error=bad_address; }
    if (error && error!=truncated) c.memory.write(*streams.dispatch("_errno",c,teb),error);
    return op==Op::token ? 0 : error;
}
} // namespace transmute::win64::crt
