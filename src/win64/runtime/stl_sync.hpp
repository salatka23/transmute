#pragma once

#include "win64/memory.hpp"

#include <memory>
#include <string_view>

namespace transmute::win64 {

class Call;
class ThreadApi;
class VirtualMemory;

// The C entry points used by Windows x64 C++ mutexes, condition variables
// and threads share the process's existing SRW and wait namespace.
class StlSync {
public:
    StlSync(Memory& memory, VirtualMemory& vm);
    ~StlSync();
    StlSync(const StlSync&) = delete;
    StlSync& operator=(const StlSync&) = delete;
    static bool supports(std::string_view name);
    Va dispatch(std::string_view name, Call& call, ThreadApi& threads, unsigned tid);
    void thread_exit(ThreadApi& threads, unsigned tid);
    void discard(unsigned tid);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace transmute::win64
