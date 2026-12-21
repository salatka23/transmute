#pragma once

// Small helpers shared by the CoreOps service files.
#include "win64/runtime/service_table.hpp"
#include "win64/runtime/text.hpp"

#include <cstring>
#include <utility>
#include <vector>

namespace transmute::win64::service {

using Bytes = std::vector<std::uint8_t>;

// ANSI arguments use the runtime's ANSI code page, UTF-8.
inline std::u16string widen(std::string_view text) { return Text::decode_bytes(65001,text); }
inline std::string narrow(std::u16string_view text) { return Text::encode_bytes(65001,text); }
// A string argument of an A or W function; empty for a null pointer.
inline std::u16string text(CoreOps::Context& x, Va address, bool wide) {
    if (!address) return {};
    return wide ? x.c.wide(address,1u << 20) : widen(x.c.narrow(address,1u << 20));
}
inline Bytes encoded(std::u16string_view text, bool wide) {
    Bytes out;
    if (wide) {
        out.resize(text.size()*2+2);
        std::memcpy(out.data(),text.data(),text.size()*2);
    } else {
        const auto bytes = narrow(text);
        out.assign(bytes.begin(),bytes.end());
        out.push_back(0);
    }
    return out;
}
inline bool same(std::u16string_view a, std::u16string_view b) {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i)
        if (Text::change_case(a[i],true) != Text::change_case(b[i],true)) return false;
    return true;
}

// One allocation that holds a structure and everything it points to.
class Block {
public:
    explicit Block(std::size_t header) : bytes_(header) {}
    std::size_t size() const { return bytes_.size(); }
    template <class T> void put(std::size_t at, const T& value) {
        if (bytes_.size() < at+sizeof(T)) bytes_.resize(at+sizeof(T));
        std::memcpy(bytes_.data()+at,&value,sizeof(T));
    }
    std::size_t reserve(std::size_t size, std::size_t align = 8) {
        const auto at = (bytes_.size()+align-1) & ~(align-1);
        bytes_.resize(at+size);
        return at;
    }
    std::size_t append(const void* data, std::size_t size, std::size_t align = 8) {
        const auto at = reserve(size,align);
        if (size) std::memcpy(bytes_.data()+at,data,size);
        return at;
    }
    // Make the pointer field at `field` refer to `target` in this block.
    void link(std::size_t field, std::size_t target) { links_.emplace_back(field,target); }
    void data(std::size_t field, const Bytes& value, std::size_t align = 8) {
        link(field,append(value.data(),value.size(),align));
    }
    void string(std::size_t field, std::u16string_view value, bool wide = true) {
        data(field,encoded(value,wide),wide ? 2 : 1);
    }
    // Copy text into a fixed array of `capacity` characters.
    void fixed(std::size_t at, std::u16string_view value, std::size_t capacity, bool wide) {
        auto text = encoded(value,wide);
        const auto limit = capacity*(wide ? 2 : 1);
        if (text.size() > limit) {
            text.resize(limit);
            std::fill(text.end()-(wide ? 2 : 1),text.end(),std::uint8_t(0));
        }
        std::memcpy(bytes_.data()+at,text.data(),text.size());
    }
    void write(Memory& memory, Va base) {
        for (const auto [field,target] : links_) put(field,Va(base+target));
        memory.write(base,bytes_.data(),bytes_.size());
    }
    // A LocalAlloc block; 0 when memory runs out.
    Va local(CoreOps::Context& x) {
        const auto base = CoreOps::invoke(x,"kernel32.dll","LocalAlloc",{0x40,std::max<Va>(bytes_.size(),1)});
        if (base) write(x.m,base);
        return base;
    }

private:
    Bytes bytes_;
    std::vector<std::pair<std::size_t,std::size_t>> links_;
};

inline void local_free(CoreOps::Context& x, Va block) {
    if (block) CoreOps::invoke(x,"kernel32.dll","LocalFree",{block});
}

} // namespace transmute::win64::service
