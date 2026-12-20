#include "win64/graphics/metal.hpp"

#include <array>
#include <cstdio>
#include <cstring>
#include <stdexcept>

using namespace transmute::win64::metal;

int main() try {
    Queue queue;
    std::uint64_t elapsed = 0;
    for (auto format : {Format::Rgba8, Format::Bgra8}) {
        auto color = queue.texture(13, 7, format, true);
        auto staging = queue.texture(13, 7, format, false);
        elapsed += queue.clear(color, {1, 0.5f, 0.25f, 1});
        elapsed += queue.copy(staging, color);
        std::array<std::byte, 7 * 64> data{};
        queue.read(staging, data, 64);
        const auto expected = format == Format::Rgba8 ? 0xff4080ffu : 0xffff8040u;
        for (auto y = 0u; y < 7; ++y) {
            for (auto x = 0u; x < 13; ++x) {
                unsigned pixel;
                std::memcpy(&pixel, data.data() + 64 * y + x * 4, 4);
                if (pixel != expected) {
                    std::fprintf(stderr, "Metal pixel %u,%u got %08x expected %08x\n", x, y, pixel, expected);
                    return 1;
                }
            }
        }
        try {
            queue.read(staging, data, 40);
            throw std::runtime_error("undersized row accepted");
        } catch (const std::invalid_argument&) {}
    }
    std::printf("device=%s pixels=182 metal_commands=4 commit_to_completion_ns=%llu\n",
                queue.device_name().c_str(), static_cast<unsigned long long>(elapsed));
    return elapsed ? 0 : 1;
} catch (const std::exception& e) {
    std::fprintf(stderr, "Metal probe failed: %s\n", e.what());
    return 1;
}
