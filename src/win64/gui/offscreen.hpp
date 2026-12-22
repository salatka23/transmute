#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <span>
#include <string_view>

namespace transmute::win64::offscreen {

using Color = std::uint32_t; // COLORREF in 0x00bbggrr order.
struct Rect {
    int left{}, top{}, right{}, bottom{};
    bool operator==(const Rect&) const = default;
    bool empty() const { return left >= right || top >= bottom; }
    bool contains(int x, int y) const { return x >= left && x < right && y >= top && y < bottom; }
};
struct Size { int width, height; };
struct Style {
    int height{-13}, weight{400};
    bool mono{}, italic{}, underline{}, strike{};
    unsigned family{};   // fonts::intern, 0 for the host's interface font
    int width{};         // average character width in pixels, 0 for the font's own
    float stretch{1};    // horizontal scale when no width is given
    bool aliased{};
};
// The linear part of a map from text space, y down, to the device.
struct Turn {
    double a{1}, b{}, c{}, d{1};
    bool operator==(const Turn&) const = default;
};
namespace fonts { struct Layout; }
struct Metrics {
    int ascent, descent, leading, em, average, maximum;
};
Metrics metrics(Style style);
bool main_thread();
void signal(); // Thread-safe AppKit wakeup for a posted guest message.
unsigned receive(bool wait, unsigned timeout_ms = ~0u);

class Surface {
public:
    Surface(int width, int height, Surface* parent = nullptr, int x = 0, int y = 0,
            bool bitmap_only = false);
    ~Surface();
    Surface(const Surface&) = delete;
    Surface& operator=(const Surface&) = delete;

    void reframe(int x, int y, int width, int height);
    // True when an (always hidden) AppKit view mirrors the bitmap. Surfaces
    // created off the host main thread are CoreGraphics only.
    bool appkit() const;
    void reparent(Surface* parent, int x, int y);
    Rect area() const;
    Color pixel(int x, int y) const;
    void read(Rect area, std::span<Color> pixels) const;
    std::uint64_t revision() const;
    void read_rgba(Rect area, std::span<std::byte> destination, std::size_t stride) const;
    void write(Rect area, std::span<const Color> pixels);
    // The optional output preserves alpha before any background compositing.
    bool load_bitmap(std::span<const std::uint8_t> bytes,
                     std::span<std::uint8_t> premultiplied_rgba = {});
    void fill(Rect area, Color color);
    Size measure(std::u16string_view text, Style style = {}, std::span<int> widths = {}) const;
    void text(std::span<const Rect> clip, int x, int y, std::u16string_view text,
              Color ink, Color background, bool opaque, Style style = {});
    // Draw laid-out text with its baseline starting at (x, y), over its
    // cell filled with `background` when one is given.
    void draw(std::span<const Rect> clip, double x, double y, const fonts::Layout& layout, Color ink,
              const Color* background, const Style& style, const Turn& turn = {});
    void present();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace transmute::win64::offscreen
