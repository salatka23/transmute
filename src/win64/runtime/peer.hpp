#pragma once

#include "win64/host/darwin/process.hpp"
#include "win64/runtime/handle_transfer.hpp"
#include "win64/runtime/threads.hpp"

// Requests to another process (child_control.cpp has both sides). They fail
// with a FileError when the process refuses or has ended.
namespace transmute::win64::peer {

// A copy of a handle there, and optionally its end; ~0 is that process.
Transfer take(darwin::Child& process, Va token, bool close);
// A new handle there; returns its value.
Va give(darwin::Child& process, const Transfer& handle, std::uint32_t access, std::uint32_t flags);
std::uint32_t thread(darwin::Child& process, std::uint32_t id, ThreadApi::Remote operation, std::uint32_t value = 0,
                     Cpu* cpu = nullptr);
std::vector<ThreadApi::ThreadInfo> threads(darwin::Child& process);

} // namespace transmute::win64::peer
