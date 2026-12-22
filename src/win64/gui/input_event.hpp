#pragma once

#include "win64/memory.hpp"

namespace transmute::win64 {

// A key or mouse action before it becomes a window message: from an event
// script, SendInput and its older relatives, or the optional native panel.
struct InputEvent {
    enum class Kind { Key, Mouse } kind;
    unsigned key{};       // virtual key
    unsigned scan{};      // as given, zero when only the virtual key is known
    bool extended{}, up{};
    int dx{}, dy{};       // movement, before the pointer is confined
    int wheel{}, tilt{};  // the two wheels
    bool injected{};      // by a program
    bool system{};        // Alt is down
    unsigned pressed{}, released{}; // left, right, middle, X1, X2 from bit 0
    Va foreground{};      // the active window
};

} // namespace transmute::win64
