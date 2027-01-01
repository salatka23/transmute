#pragma once

#include <array>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace transmute::win64 { struct GraphicsStats; }

namespace transmute::win64::metal {

enum class Format {
    R8, Rg8, Rgba8, Bgra8, Rgba8Srgb, Bgra8Srgb, Rgb10A2,
    R16, Rg16, Rgba16, R16F, Rg16F, Rgba16F, R32F, Rg32F, Rgba32F, Depth32,
    R32U, R32I, Rgba8U, Rgba8I,
    // Direct3D 9 additions. Depth32Stencil8 is a GPU-only depth/stencil plane.
    Bgr10A2, Rg8Snorm, Rgba8Snorm, Rg16Snorm, Depth32Stencil8,
    Bc1, Bc1Srgb, Bc2, Bc2Srgb, Bc3, Bc3Srgb, Bc4, Bc4Signed,
    Bc5, Bc5Signed, Bc7, Bc7Srgb
};

// A compressed storage element covers 4x4 texels. The final row and
// column each consume whole blocks even in 2x2 and 1x1 mip levels.
constexpr bool compressed(Format format) { return format >= Format::Bc1; }

constexpr unsigned elements(Format format, unsigned extent) {
    return compressed(format) ? (extent + 3) / 4 : extent;
}

constexpr bool aligned(Format format, unsigned start, unsigned end, unsigned extent) {
    return !compressed(format) || (!(start & 3) && (!(end & 3) || end == extent));
}

constexpr unsigned element_bytes(Format format) {
    switch (format) {
    case Format::R8: return 1;
    case Format::Rg8: case Format::R16: case Format::R16F: case Format::Rg8Snorm: return 2;
    case Format::Bc1: case Format::Bc1Srgb: case Format::Bc4: case Format::Bc4Signed:
    case Format::Rgba16: case Format::Rgba16F: case Format::Rg32F: return 8;
    case Format::Bc2: case Format::Bc2Srgb: case Format::Bc3: case Format::Bc3Srgb:
    case Format::Bc5: case Format::Bc5Signed: case Format::Bc7: case Format::Bc7Srgb:
    case Format::Rgba32F: return 16;
    case Format::Depth32Stencil8: return 8;
    default: return 4;
    }
}

enum class Compare { Never, Less, Equal, LessEqual, Greater, NotEqual, GreaterEqual, Always };
enum class Cull { None, Front, Back };
struct Raster {
    Cull cull{Cull::Back};
    bool counter_clockwise{}, depth_clip{true}, scissor{};
    unsigned x{}, y{}, width{}, height{};
    bool wireframe{};
    float depth_bias{}, slope_bias{};
};
enum class Primitive { Points, Lines, LineStrip, Triangles, TriangleStrip };
enum class StencilOp { Keep, Zero, Replace, IncrementClamp, DecrementClamp, Invert, IncrementWrap, DecrementWrap };
struct StencilFace {
    Compare compare{Compare::Always};
    StencilOp fail{}, depth_fail{}, pass{};
    auto operator<=>(const StencilFace&) const = default;
};
struct Stencil {
    bool enabled{};
    StencilFace front, back;
    std::uint8_t read_mask{0xff}, write_mask{0xff}, reference{};
};
class Texture;
using Image = std::shared_ptr<Texture>;
enum class Stage { Vertex, Fragment, Compute };
class Function;
class Buffer;
class Sampler;
using Shader = std::shared_ptr<Function>;
using Vertices = std::shared_ptr<Buffer>;
using Sampling = std::shared_ptr<Sampler>;
enum class Address { Repeat, Mirror, Clamp };
enum class Factor {
    Zero, One, SourceColor, InverseSourceColor, SourceAlpha, InverseSourceAlpha,
    DestinationAlpha, InverseDestinationAlpha, DestinationColor, InverseDestinationColor,
    SaturatedSourceAlpha, Constant, InverseConstant
};
enum class Combine { Add, Subtract, ReverseSubtract, Minimum, Maximum };
struct Blend {
    bool enabled{};
    unsigned write_mask{15};
    Factor source{}, destination{}, source_alpha{}, destination_alpha{};
    Combine color_op{}, alpha_op{};
    auto operator<=>(const Blend&) const = default;
};
enum class VertexFormat {
    Float, Float2, Float3, Float4, Half2, Half4,
    UNorm8x4, SNorm8x4, UNorm16x2, SNorm16x2, UNorm16x4, SNorm16x4,
    // Direct3D 9: D3DCOLOR is BGRA in memory; integer forms reach the
    // shader as integers and are converted there.
    Color, UInt8x4, Int16x2, Int16x4, SNorm10x3
};
constexpr unsigned vertex_width(VertexFormat format) {
    switch (format) {
    case VertexFormat::Float4: return 16;
    case VertexFormat::Float3: return 12;
    case VertexFormat::Float2: case VertexFormat::Half4: case VertexFormat::Int16x4:
    case VertexFormat::UNorm16x4: case VertexFormat::SNorm16x4: return 8;
    default: return 4;
    }
}
struct Attribute {
    unsigned index, offset, slot;
    VertexFormat format;
    bool per_instance;
    unsigned step;
};
struct VertexStream {
    Vertices buffer;
    unsigned stride{}, offset{};
};
struct TextureBindings {
    unsigned loads{};
    std::array<Image,8> textures{};
    std::array<Sampling,8> samplers{};
};
// Borrowed bytes need only survive the call to draw. D3D11 resources
// instead supply a persistent buffer, which can also be a GPU copy target.
struct Uniform {
    Vertices buffer;
    std::span<const std::byte> bytes;
};
struct DrawResources {
    std::array<VertexStream, 32> streams{};
    unsigned first_instance{}, instance_count{1};
    std::array<Image, 8> colors{};
    std::array<Blend, 8> blends{};
    Raster raster;
    Image depth;
    Compare comparison{Compare::Less};
    bool depth_write{true};
    std::array<float, 4> blend_color{1,1,1,1};
    bool generated_ids{};
    TextureBindings vertex, pixel;
    std::array<Uniform, 8> vertex_constants{}, pixel_constants{};
    Vertices indices, indirect;
    unsigned index_offset{}, index_size{}, indirect_offset{};
    std::int32_t base_vertex{};
    Primitive primitive{Primitive::Triangles};
    Stencil stencil;
    // Direct3D 9 pixel samplers 8..15, bound at the same Metal indices.
    std::array<Image,8> high_textures{};
    std::array<Sampling,8> high_samplers{};
    // False keeps an attached depth plane (for stencil) but skips the test.
    bool depth_test{true};
};
struct StorageBinding {
    Vertices buffer;
    // DWORD units. A raw binding is one record spanning the entire view.
    unsigned first{}, records{}, words{};
};
struct ComputeResources {
    std::array<StorageBinding,16> storage{}; // t0..7, u0..7
    std::array<unsigned,3> groups{}, threads{};
    TextureBindings input;
    std::array<Image,8> outputs{};
    std::uint8_t texture_atomics{};
    std::array<Uniform,8> constants{};
    Vertices indirect;
    unsigned indirect_offset{};
};
struct ImageOrigin { unsigned level, layer, x, y; };
struct Viewport { float left, top, width, height, near_z, far_z; };

// Headless GPU operations only. No NSApplication, display, window or
// drawable is created. All host Metal pointers stay inside metal.mm.
class Queue {
public:
    // Standalone callers get synchronous per-operation timings. Graphics
    // serializes the shared queue and receives completed work at flush.
    explicit Queue(GraphicsStats* stats = nullptr);
    void flush();
    void invalidate(const Image& image);
    ~Queue();
    Queue(const Queue&) = delete;
    Queue& operator=(const Queue&) = delete;

    std::string device_name() const;
    bool supports_visibility() const;
    bool supports_bc() const;
    Image texture(unsigned width, unsigned height, Format format, bool render_target,
                  unsigned levels = 1, unsigned layers = 1, bool writable = false);
    Image view(const Image& image, unsigned first_level, unsigned levels,
               unsigned first_layer, unsigned layers, bool array, bool cube = false,
               std::optional<Format> format = {});
    std::uint64_t generate_mips(const Image& image);
    std::uint64_t clear(const Image& image, const std::array<float, 4>& rgba);
    std::uint64_t clear_depth(const Image& image, float value);
    // Clears any of color, depth and stencil inside a rectangle, leaving
    // the rest of each attachment intact. Either image may be empty.
    std::uint64_t clear_rect(const Image& color, const Image& depth, unsigned x, unsigned y,
                             unsigned width, unsigned height, const std::array<float,4>& rgba,
                             bool clear_color, std::optional<float> depth_value,
                             std::optional<std::uint8_t> stencil_value);
    // A view whose components read the given sources: 0..3 = r,g,b,a,
    // 4 = zero, 5 = one.
    Image swizzle(const Image& image, std::array<std::uint8_t,4> sources);
    // Shared-storage 3D texture and its whole-level transfers.
    Image volume(unsigned width, unsigned height, unsigned depth, Format format, unsigned levels = 1);
    void upload_volume(const Image& image, unsigned level, std::span<const std::byte> source,
                       std::size_t row_pitch, std::size_t slice_pitch);
    void read_volume(const Image& image, unsigned level, std::span<std::byte> destination,
                     std::size_t row_pitch, std::size_t slice_pitch);
    std::uint64_t copy(const Image& dst, const Image& src);
    std::uint64_t copy_region(const Image& dst, ImageOrigin to, const Image& src, ImageOrigin from,
                              unsigned width, unsigned height);
    // Unaligned macOS transfers use shared storage without submitting a blit.
    std::optional<std::uint64_t> copy_buffer(const Vertices& dst, unsigned to, const Vertices& src,
                                             unsigned from, unsigned size);
    // A packed, read-only view, valid until image release or the next queue operation.
    // Empty for uncached resources. A hit transfers zero bytes from Metal.
    struct Readback {
        std::span<const std::byte> bytes;
        std::size_t transferred{};
    };
    Readback snapshot(const Image& image, unsigned level, unsigned layer);
    // Returns the number of bytes fetched from Metal, excluding padding.
    std::size_t read(const Image& image, std::span<std::byte> destination, std::size_t row_pitch,
              unsigned level = 0, unsigned layer = 0);
    void read_region(const Image& image, unsigned x, unsigned y, unsigned width, unsigned height,
                     std::span<std::byte> destination, std::size_t row_pitch);
    void rotate(std::span<const Image> buffers);
    Shader compile(std::string_view msl, Stage stage);
    std::uint64_t dispatch(const Shader& shader, const ComputeResources& resources);
    Vertices vertices(std::span<const std::byte> bytes);
    Vertices zero_vertices(std::size_t size);
    void read_buffer(const Vertices& buffer, std::span<std::byte> bytes, unsigned offset = 0);
    void update_buffer(const Vertices& buffer, unsigned offset, std::span<const std::byte> bytes);
    Sampling sampler(bool min_linear, bool mag_linear, Address u, Address v, Address w,
                     bool mip_linear = false, float minimum = 0, float maximum = 16,
                     Compare compare = Compare::Never);
    std::uint64_t draw(const Image& image, const Shader& vertex, const Shader& pixel,
                       std::span<const Attribute> attributes, const Viewport& viewport,
                       unsigned first, unsigned count, const DrawResources& resources,
                       std::uint64_t* passed_samples = nullptr);
    void upload(const Image& image, std::span<const std::byte> source, std::size_t row_pitch,
                unsigned level = 0, unsigned layer = 0);
    void upload_region(const Image& image, unsigned x, unsigned y, unsigned width, unsigned height,
                       std::span<const std::byte> source, unsigned level = 0, unsigned layer = 0);

private:
    Uniform prepare(const Uniform& uniform);
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace transmute::win64::metal
