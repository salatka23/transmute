#pragma once

#include "win64/media/core.hpp"

namespace transmute::win64::media {

// A dialog template in memory.
class Template {
    std::vector<Byte> bytes_;
    template<class T> void add(T v) { const auto* p = reinterpret_cast<const Byte*>(&v); bytes_.insert(bytes_.end(), p, p + sizeof(v)); }
    void text(std::u16string_view s) { for (auto c : s) add(c); add<Word>(0); }
public:
    Template(std::u16string_view title, Word width, Word height) {
        add<Dword>(0x80c808c0); // POPUP|CAPTION|SYSMENU|MODALFRAME|SETFONT|CENTER
        add<Dword>(0);
        for (Word v : {Word(0), Word(0), Word(0), width, height, Word(0), Word(0)}) add(v);
        text(title);
        add<Word>(8);
        text(u"MS Shell Dlg");
    }
    void item(Word kind, Dword style, std::array<Word, 4> place, Word id, std::u16string_view label) {
        bytes_.resize((bytes_.size() + 3) & ~std::size_t{3});
        add<Dword>(style | 0x50000000); // CHILD|VISIBLE
        add<Dword>(0);
        for (auto v : place) add(v);
        add(id);
        add<Word>(0xffff);
        add(kind);
        text(label);
        add<Word>(0);
        ++reinterpret_cast<Word&>(bytes_[8]);
    }
    std::span<const Byte> bytes() const { return bytes_; }
};

} // namespace transmute::win64::media
