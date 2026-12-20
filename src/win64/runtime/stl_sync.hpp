#pragma once

#include "win64/memory.hpp"

#include <map>
#include <optional>
#include <string_view>
#include <vector>

namespace transmute::win64 {

class Call;
class ThreadApi;
class VirtualMemory;

// The C entry points used by Windows x64 C++ mutexes, condition variables
// and threads share the process's existing SRW and wait namespace.
class StlSync {
public:
    StlSync(Memory& memory, VirtualMemory& vm) : memory_(memory), vm_(vm) {}
    static bool supports(std::string_view name);
    Va dispatch(std::string_view name, Call& call, ThreadApi& threads, unsigned tid);
    void thread_exit(ThreadApi& threads, unsigned tid);
    void discard(unsigned tid);

private:
    struct Notification { Va condition, mutex, ready; };
    std::mutex lock_;
    std::map<unsigned,std::vector<Notification>> pending_;
    Memory& memory_;
    VirtualMemory& vm_;
};

} // namespace transmute::win64
