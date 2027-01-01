#pragma once

#include "win64/memory.hpp"

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace transmute::win64 {

class Call;
class VirtualMemory;

// Process-local DirectWrite COM objects. The guest sees only its own heap
// pointers and service tokens. CoreText objects never enter guest memory.
class DirectWrite {
public:
    using RegisterService = std::function<Va(std::string_view)>;
    // Another service of the process, run as the calling guest thread.
    using SystemCall = std::function<Va(Call&, std::string_view, std::span<const Va>)>;
    DirectWrite(Memory& memory, VirtualMemory& vm);
    ~DirectWrite();
    DirectWrite(const DirectWrite&) = delete;
    DirectWrite& operator=(const DirectWrite&) = delete;

    void bind(RegisterService service, SystemCall system);
    static bool supports(std::string_view name);
    std::optional<Va> dispatch(std::string_view name, Call& call);
    Va live_objects() const; // that the guest still holds references to

    // Text for a compositor: 8-bit coverage in device pixels, one layer for
    // each run of consecutive drawing with the same effect. `world` maps
    // DIPs to pixels and `snap` puts baselines on whole pixels.
    struct Layer {
        Va effect{};
        int x{}, y{}, width{}, height{};
        std::vector<std::uint8_t> coverage;
    };
    struct View {
        std::array<float, 6> world{1, 0, 0, 1, 0, 0};
        float x{}, y{};
        bool snap{}, aliased{};
    };
    struct Drawing { std::uint32_t error{}; float width{}, height{}; std::vector<Layer> layers; };
    Drawing draw_layout(Call& call, Va layout, const View& view);
    Drawing draw_text(Call& call, Va text, std::uint32_t length, Va format, float width, float height,
                      std::uint32_t measuring, const View& view);
    Drawing draw_run(Call& call, Va run, const View& view);

private:
    struct Impl;
    Impl& ensure_impl();
    Memory& memory_;
    VirtualMemory& vm_;
    RegisterService service_;
    SystemCall system_;
    mutable std::mutex init_mutex_;
    std::atomic<Impl*> impl_ptr_{};
    std::unique_ptr<Impl> impl_;
};

} // namespace transmute::win64
