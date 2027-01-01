#pragma once

#include "win64/memory.hpp"

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string_view>

namespace transmute::win64 {

class Call;
class VirtualMemory;

// Uniscribe (usp10.dll): itemizing, shaping, placing and drawing text for
// programs that lay out their own lines. Glyphs come from the same shaper
// as DirectWrite's, widths and drawing from GDI.
class Uniscribe {
public:
    // Another service of the process, run as the calling guest thread.
    using SystemCall = std::function<Va(Call&, std::string_view, std::span<const Va>)>;
    Uniscribe(Memory& memory, VirtualMemory& vm);
    ~Uniscribe();
    Uniscribe(const Uniscribe&) = delete;
    Uniscribe& operator=(const Uniscribe&) = delete;

    void bind(SystemCall system);
    static bool supports(std::string_view name);
    std::optional<Va> dispatch(std::string_view name, Call& call);

private:
    struct Impl;
    Impl& ensure_impl();
    Memory& memory_;
    VirtualMemory& vm_;
    SystemCall system_;
    mutable std::mutex init_mutex_;
    std::atomic<Impl*> impl_ptr_{};
    std::unique_ptr<Impl> impl_;
};

} // namespace transmute::win64
