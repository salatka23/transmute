#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace transmute::win64 {

// A Windows code page other than UTF-7 and UTF-8. Pages of one or two bytes a
// character are tables; the few with shift states or longer characters go
// through CoreFoundation as a whole.
class TextPage {
public:
    // Null for a page that is not known. The aliases 0 to 3 are not pages.
    static const TextPage* find(unsigned id);
    static std::span<const unsigned> all(); // with UTF-7 and UTF-8

    unsigned id{};
    unsigned longest{1};          // bytes of a character
    char16_t unknown{u'?'};       // stands for bytes without a character
    std::string_view name;
    bool lead(std::uint8_t byte) const { return leads_[byte]; }

    // `exact` tells whether every unit had a counterpart.
    std::u16string decode(std::string_view text, bool& exact) const;
    // `best_fit` allows a similar character, which counts as exact.
    std::string encode(std::u16string_view text, std::string_view unknown, bool best_fit, bool& exact) const;

private:
    unsigned encoding_{};         // of CoreFoundation
    bool stream_{};
    std::array<bool,256> leads_{};
    std::array<char16_t,256> single_{};
    std::vector<char16_t> pairs_;
    std::vector<std::uint16_t> back_, fit_;
    bool load();
};

} // namespace transmute::win64
