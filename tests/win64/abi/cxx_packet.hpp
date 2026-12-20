#pragma once
extern "C" {
#include "api.h"
// Each module has an independent descriptor identity.
void* type_identity __asm__("??_7type_info@@6B@") = nullptr;
}

using Event=void(*)(unsigned);

struct Guard {
    Event report;
    unsigned digit;
    NOINLINE ~Guard() noexcept { report(digit); }
};

struct Header {
    u64 tag=0xfeedfacebadc0ffeULL;
};

struct Packet {
    Event report;
    unsigned code;
    Packet(Event fn,unsigned value) noexcept : report(fn),code(value) { report(1); }
    NOINLINE Packet(const Packet& other) noexcept : report(other.report),code(other.code) { report(5); }
    NOINLINE ~Packet() noexcept { report(7); }
};
