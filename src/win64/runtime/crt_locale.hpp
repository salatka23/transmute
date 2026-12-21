#pragma once

#include "win64/memory.hpp"

#include <memory>
#include <optional>
#include <string_view>

namespace transmute::win64 {
class Call;
class Streams;
class VirtualMemory;

namespace crt {

// One state per guest Runtime. This never changes the native C library's
// locale or interprets a guest address as a native locale_t.
class Locale {
public:
    explicit Locale(VirtualMemory& vm);
    ~Locale();

    static bool supports(std::string_view name);
    std::optional<Va> dispatch(std::string_view name, Call& call, Streams& streams, Va teb);
    bool english_time(Va teb) const;
    // True when the calling thread's LC_CTYPE converts UTF-8 (code page 65001).
    bool unicode_ctype(Va teb) const;
    void thread_exit(Va teb);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace crt
} // namespace transmute::win64
