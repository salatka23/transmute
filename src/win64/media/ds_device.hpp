#pragma once

#include "win64/media/ds.hpp"

// What DirectShow knows of filters it has not loaded: the built-in ones, those
// programs registered, and the devices of the categories.
namespace transmute::win64::media::ds {

// REG_PINFLAG_B_*
enum : Dword { pin_zero = 1, pin_renderer = 2, pin_many = 4, pin_output = 8 };

struct RegisteredPin {
    Dword flags{}, instances{1};
    std::vector<std::array<Guid, 2>> types; // major and sub
    std::vector<std::array<Byte, 24>> mediums;
    Guid category{};
    bool allows(const Guid& major, const Guid& sub, bool exact) const;
};
struct Registered { // REGFILTER2
    Dword merit{};
    std::vector<RegisteredPin> pins;
};
constexpr Dword merit_preferred = 0x800000, merit_normal = 0x600000, merit_unlikely = 0x400000, merit_do_not_use = 0x200000;

// What a filter for a pin has to offer. Without types any will do.
struct Wanted {
    Dword merit{};
    bool exact{}, input{}, renders{}, output{};
    std::vector<std::array<Guid, 2>> input_types, output_types;
    std::optional<std::array<Byte, 24>> input_medium, output_medium;
    std::optional<Guid> input_category, output_category;
};
// Monikers of the filters that fit, best first.
struct Found { Ptr moniker; std::u16string name; Guid id; Dword merit; };
std::vector<Found> find_filters(Context& x, const Wanted& wanted);

// The installed video compressors, by FOURCC.
struct CompressorName { std::u16string handler, name; };
std::vector<CompressorName> video_compressors(Context& x);

std::shared_ptr<Object> make_filter_mapper(Context& x);

} // namespace transmute::win64::media::ds
