#pragma once

#include "win64/memory.hpp"

#include <memory>

namespace transmute::win64 {

// The read-only KUSER_SHARED_DATA page that Windows maps at 0x7FFE0000 in
// every process. Programs and language runtimes read clocks and version
// fields from it directly. A host thread advances the time fields.
class SharedUserData {
public:
    static constexpr Va address = 0x7ffe0000;
    explicit SharedUserData(Memory& memory);
    ~SharedUserData();
    SharedUserData(const SharedUserData&) = delete;
    SharedUserData& operator=(const SharedUserData&) = delete;

private:
    struct Impl;
    std::shared_ptr<Impl> impl_;
};

} // namespace transmute::win64
