#pragma once

#include "win64/memory.hpp"
#include "win64/runtime/files.hpp"
#include "win64/runtime/shell/folders.hpp"

#include <algorithm>
#include <cstring>
#include <optional>
#include <vector>

namespace transmute::win64::shell_pidl {

// https://learn.microsoft.com/windows/win32/api/shtypes/ns-shtypes-itemidlist
// cb includes its two length bytes, followed by shell-owned opaque data. Each
// component has its own item so ILFindLastID can return a relative child PIDL.
// Existing version 1 items carry a CSIDL. Version 2 items carry UTF-16 names.
using Bytes=std::vector<std::uint8_t>;
using String=std::u16string;
using View=std::u16string_view;
struct Header {
    std::uint16_t size{},tag{0x5354},version{2},kind{};
};
static_assert(sizeof(Header)==8);
constexpr std::size_t max_bytes=256*1024;
constexpr std::size_t max_segments=16384;
struct List {
    Bytes bytes;
    std::size_t count{},last{};
};

inline List read(const Memory& memory,Va address) {
    if (!address || address>UINT64_MAX-max_bytes) throw FileError(87,"invalid PIDL");
    List result;
    for (;;) {
        const auto offset=result.bytes.size();
        const auto size=memory.read<std::uint16_t>(address+offset);
        if (!size) {
            result.bytes.resize(offset+2);
            return result;
        }
        if (size<2 || size>max_bytes-2-offset || result.count>=max_segments)
            throw FileError(87,"invalid PIDL length");
        result.bytes.resize(offset+size);
        std::memcpy(result.bytes.data()+offset,&size,2);
        // Keep the accepted length stable even if guest memory changes.
        if (size>2) memory.read(address+offset+2,result.bytes.data()+offset+2,size-2);
        ++result.count;
        result.last=offset;
    }
}

inline Bytes encode(View path) {
    if (!path.starts_with(u"C:\\") || path.size()>32767) throw FileError(87,"invalid shell path");
    Bytes result;
    auto append=[&](View name,std::uint16_t kind) {
        if (name.empty() || name.size()>255) throw FileError(87,"invalid shell component");
        const auto length=name.size()*sizeof(char16_t);
        Header item;
        item.kind=kind;
        item.size=std::uint16_t(sizeof(item)+length);
        const auto position=result.size();
        result.resize(position+item.size);
        std::memcpy(result.data()+position,&item,sizeof(item));
        std::memcpy(result.data()+position+sizeof(item),name.data(),length);
    };
    append(path.substr(0,2),1);
    path.remove_prefix(3);
    while (!path.empty()) {
        const auto end=path.find(u'\\');
        append(path.substr(0,end),2);
        if (end==path.npos) break;
        path.remove_prefix(end+1);
    }
    result.resize(result.size()+2);
    return result;
}

inline std::optional<String> path(const List& list) {
    if (list.bytes.size()<sizeof(Header)+2) return {};
    String result;
    const auto end=list.bytes.size()-2;
    for (std::size_t offset=0;offset<end;) {
        if (end-offset<sizeof(Header)) return {};
        Header item;
        std::memcpy(&item,list.bytes.data()+offset,sizeof(item));
        if (item.size<sizeof(item) || item.size>end-offset || item.tag!=0x5354 || item.size%2) return {};
        if (item.version==1) {
            if (offset || item.size!=sizeof(item) || item.kind>255) return {};
            result=shell_folders::legacy(item.kind);
            if (result.empty()) return {};
        } else {
            if (item.version!=2 || item.size==sizeof(item) || item.size>sizeof(item)+510) return {};
            String name((item.size-sizeof(item))/2,u'\0');
            std::memcpy(name.data(),list.bytes.data()+offset+sizeof(item),item.size-sizeof(item));
            if (item.kind==1 && !offset && name==u"C:") result=u"C:\\";
            else {
                if (!offset || item.kind!=2 || name==u".." || name==u"." || name.find(u'\0')!=name.npos ||
                    name.find_first_of(u"\\/:")!=name.npos) return {};
                if (!result.ends_with(u'\\')) result.push_back(u'\\');
                result+=name;
            }
        }
        if (result.size()>32767) return {};
        offset+=item.size;
    }
    return result;
}

inline String path(const Memory& memory,Va address) {
    auto result=path(read(memory,address));
    if (!result) throw FileError(87,"not a filesystem PIDL");
    return std::move(*result);
}

} // namespace transmute::win64::shell_pidl
