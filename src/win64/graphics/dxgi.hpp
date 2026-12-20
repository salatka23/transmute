#pragma once

#include "win64/gui/desktop.hpp"

#include <cstddef>
#include <cstdint>

namespace transmute::win64::dxgi {

using UInt = std::uint32_t;
constexpr UInt not_found = 0x887a0002, more_data = 0x887a0003;

// One process-local, windowed adapter. Its public identity describes the
// runtime's Metal backend and allocation budget. No physical display IDs,
// PCI device IDs, host addresses or display modes are exposed.
struct AdapterDesc {
    char16_t name[128]{u"Transmute Metal"};
    UInt vendor{}, device{}, subsystem{}, revision{};
    Va dedicated{}, system{}, shared{};
    Va luid{0x544d4458};
};
struct AdapterDesc1 {
    AdapterDesc base;
    UInt flags{}, pad{};
};
struct OutputDesc {
    char16_t name[32]{u"\\\\.\\DISPLAY1"};
    offscreen::Rect bounds{desktop::screen};
    UInt attached{1}, rotation{1};
    Va monitor{desktop::monitor};
};
struct Mode {
    UInt width{desktop::screen.right}, height{desktop::screen.bottom};
    UInt numerator{60}, denominator{1};
    UInt format{}, scanline{1}, scaling{};
};

struct ChainDesc1 {
    UInt width{}, height{}, format{}, stereo{}, samples{}, quality{}, usage{}, buffers{};
    UInt scaling{}, effect{}, alpha{}, flags{};
};
struct FullscreenDesc {
    UInt numerator{}, denominator{}, scanline{}, scaling{}, windowed{1};
};
struct PresentParameters {
    UInt count{}, pad{};
    Va dirty{}, scroll{}, offset{};
};
struct Offset { int x{}, y{}; };
static_assert(sizeof(ChainDesc1) == 48 && sizeof(FullscreenDesc) == 20 && sizeof(PresentParameters) == 32);
static_assert(sizeof(AdapterDesc) == 304 && offsetof(AdapterDesc,luid) == 296 && sizeof(AdapterDesc1) == 312);
static_assert(sizeof(OutputDesc) == 96 && offsetof(OutputDesc,monitor) == 88 && sizeof(Mode) == 28);

} // namespace transmute::win64::dxgi
