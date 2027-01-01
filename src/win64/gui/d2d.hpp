#pragma once

#include "win64/memory.hpp"

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string_view>

namespace transmute::win64 {

class Call;
class DirectWrite;
class Gui;
class VirtualMemory;

// Process-local Direct2D objects. A DC binding stores only a guest handle
// and rectangle. Surface ownership remains with Gui across every visit.
class Direct2D {
public:
    using RegisterService = std::function<Va(std::string_view)>;
    Direct2D(Memory& memory, VirtualMemory& vm, Gui& gui, DirectWrite& text);
    ~Direct2D();
    Direct2D(const Direct2D&) = delete;
    Direct2D& operator=(const Direct2D&) = delete;

    void bind(RegisterService service);
    static bool supports(std::string_view name);
    std::optional<Va> dispatch(std::string_view name, Call& call);
    Va live_objects() const;

private:
    struct Impl;
    Impl& ensure_impl();
    Memory& memory_;
    VirtualMemory& vm_;
    Gui& gui_;
    DirectWrite& text_;
    RegisterService service_;
    mutable std::mutex init_mutex_;
    std::atomic<Impl*> impl_ptr_{};
    std::unique_ptr<Impl> impl_;
};

} // namespace transmute::win64
