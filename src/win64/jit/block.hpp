#pragma once

#include "win64/x64/x64.hpp"

#include <exception>
#include <span>
#include <vector>

namespace transmute::win64::jit {

struct Frame;
using Entry = std::uint64_t (*)(Cpu*, Frame*);
using FlagFn = Va (*)(Va, unsigned, Va, Va, Va);
using ConditionFn = bool (*)(Va, std::uint8_t);

// Generated blocks are position independent. Helper addresses are provided
// by the runner, never embedded in or loaded from the guest address space.
struct Frame {
    Memory* memory;
    std::exception_ptr* error;
    Va (*load)(Frame*, Va, unsigned);
    void (*store)(Frame*, Va, Va, unsigned);
    FlagFn flags;
    ConditionFn test;
    Va failed{};
    Va budget{};
};

Frame frame(Memory& memory, std::exception_ptr& error, Va budget);
bool supported(const Decoded& d);
bool ends_block(const Decoded& d);
std::vector<std::uint32_t> lower(std::span<const Decoded> block);

} // namespace transmute::win64::jit
