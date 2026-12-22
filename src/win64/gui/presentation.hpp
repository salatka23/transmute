#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string_view>
#include <vector>

namespace transmute::win64::presentation {

// A complete top-down RGBA frame, borrowed only until publish returns.
// Window zero removes the previous mirror. This never exposes a guest VA.
struct Frame {
    std::uint64_t window{};
    unsigned width{}, height{};
    std::u16string_view title;
    std::span<const std::byte> rgba;
    bool pointer{true};         // whether the program shows the pointer
};

enum class Kind { Close, KeyDown, KeyUp, Character, Move, Down, Up, Wheel, HorizontalWheel };
struct Input {
    std::uint64_t window{};
    Kind kind{};
    int x{}, y{};               // Guest pixels from client top left.
    unsigned code{};            // VK, UTF-16 unit or button (0 left, 1 right, 2 middle).
    unsigned modifiers{};       // MK_SHIFT and MK_CONTROL.
    int delta{};
    bool repeat{};
    int dx{}, dy{};             // how far the device moved, in guest pixels
};

// Only the native implementation creates a mirror. A headless consumer can
// inspect exactly the same bytes and inject app-local input without AppKit
// ordering a window, observing other apps or synthesizing OS input.
class Endpoint {
public:
    virtual ~Endpoint() = default;
    virtual void publish(Frame frame) = 0;
    virtual unsigned receive(bool wait, unsigned timeout_ms, std::vector<Input>& inputs) = 0;
};

std::shared_ptr<Endpoint> native_panel();
std::uint64_t panel_orders();

} // namespace transmute::win64::presentation
