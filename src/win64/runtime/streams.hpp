#pragma once

#include "win64/memory.hpp"

#include <optional>
#include <string_view>

namespace transmute::win64 {

class Files;
class VirtualMemory;
class Call;

class Streams {
public:
    Streams(Files& files, VirtualMemory& vm);
    ~Streams();
    Streams(const Streams&) = delete;
    Streams& operator=(const Streams&) = delete;
    static bool supports(std::string_view name);
    std::optional<Va> dispatch(std::string_view name, Call& call, Va teb);
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace transmute::win64
