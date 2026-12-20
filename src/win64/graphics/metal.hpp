#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>

namespace transmute::win64::metal {

enum class Format { Rgba8, Bgra8 };
class Texture;
using Image = std::shared_ptr<Texture>;

// Headless GPU operations only. No NSApplication, display, window or
// drawable is created. All host Metal pointers stay inside metal.mm.
class Queue {
public:
    Queue();
    ~Queue();
    Queue(const Queue&) = delete;
    Queue& operator=(const Queue&) = delete;

    std::string device_name() const;
    Image texture(unsigned width, unsigned height, Format format, bool render_target);
    std::uint64_t clear(const Image& image, const std::array<float, 4>& rgba);
    std::uint64_t copy(const Image& dst, const Image& src);
    void read(const Image& image, std::span<std::byte> destination, std::size_t row_pitch);
    void upload(const Image& image, std::span<const std::byte> source, std::size_t row_pitch);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace transmute::win64::metal
