#pragma once

#include "win64/memory.hpp"

#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace transmute::win64 {

class Call;
class VirtualMemory;

// Public C ABI subset of WineHQ libvkd3d-shader (>= 2.2) used by
// d3dcompiler_47.dll. Structure layouts and enum values match <vkd3d_shader.h>.
namespace vkd3d_abi {

inline constexpr std::int32_t ok = 0;
inline constexpr std::int32_t error = -1;
inline constexpr std::int32_t error_out_of_memory = -2;
inline constexpr std::int32_t error_invalid_argument = -3;
inline constexpr std::int32_t error_invalid_shader = -4;
inline constexpr std::int32_t error_not_implemented = -5;

inline constexpr std::uint32_t api_version_2_2 = 22;

inline constexpr std::uint32_t struct_compile_info = 0;
inline constexpr std::uint32_t struct_hlsl_source_info = 6;
inline constexpr std::uint32_t struct_preprocess_info = 7;

inline constexpr std::uint32_t source_hlsl = 2;

inline constexpr std::uint32_t target_d3d_bytecode = 4;
inline constexpr std::uint32_t target_dxbc_tpf = 5;

inline constexpr std::uint32_t log_none = 0;
inline constexpr std::uint32_t log_error = 1;
inline constexpr std::uint32_t log_warning = 2;
inline constexpr std::uint32_t log_info = 3;

inline constexpr std::uint32_t option_strip_debug = 0x00000001u;
inline constexpr std::uint32_t option_api_version = 0x00000004u;
inline constexpr std::uint32_t option_pack_matrix_order = 0x00000007u;
inline constexpr std::uint32_t option_backward_compatibility = 0x00000008u;
inline constexpr std::uint32_t option_child_effect = 0x0000000bu;
inline constexpr std::uint32_t option_warn_implicit_truncation = 0x0000000cu;
inline constexpr std::uint32_t option_ieee_754_fp = 0x00000013u;

inline constexpr std::uint32_t pack_matrix_row_major = 0x00000001u;
inline constexpr std::uint32_t pack_matrix_column_major = 0x00000002u;

inline constexpr std::uint32_t backcompat_map_semantic_names = 0x00000001u;
inline constexpr std::uint32_t backcompat_double_as_float_alias = 0x00000002u;
inline constexpr std::uint32_t backcompat_const_global_uniforms = 0x00000004u;
inline constexpr std::uint32_t backcompat_allow_half_globals = 0x00000008u;
inline constexpr std::uint32_t backcompat_allow_packoffset_overlap = 0x00000010u;

struct CompileOption {
    std::uint32_t name;
    unsigned int value;
};

struct ShaderCode {
    const void* code;
    std::size_t size;
};

struct CompileInfo {
    std::uint32_t type;
    const void* next;
    ShaderCode source;
    std::uint32_t source_type;
    std::uint32_t target_type;
    const CompileOption* options;
    unsigned int option_count;
    std::uint32_t log_level;
    const char* source_name;
};

struct Macro {
    const char* name;
    const char* value;
};

struct DxbcSectionDesc;

struct DxbcDesc {
    std::uint32_t tag;
    std::uint32_t checksum[4];
    unsigned int version;
    std::size_t size;
    std::size_t section_count;
    DxbcSectionDesc* sections;
};

extern "C" {
using OpenIncludeFn = int (*)(const char* filename, bool local, const char* parent_data,
                              void* context, ShaderCode* out);
using CloseIncludeFn = void (*)(const ShaderCode* code, void* context);
using LogFn = void (*)(const char* format, std::va_list args);
using GetVersionFn = const char* (*)(unsigned int* major, unsigned int* minor);
using CompileFn = int (*)(const CompileInfo* compile_info, ShaderCode* out, char** messages);
using FreeMessagesFn = void (*)(char* messages);
using FreeShaderCodeFn = void (*)(ShaderCode* code);
using SetLogCallbackFn = void (*)(LogFn callback);
using ParseDxbcFn = int (*)(const ShaderCode* dxbc, std::uint32_t flags, DxbcDesc* desc, char** messages);
using FreeDxbcFn = void (*)(DxbcDesc* dxbc);
}

struct PreprocessInfo {
    std::uint32_t type;
    const void* next;
    const Macro* macros;
    unsigned int macro_count;
    OpenIncludeFn pfn_open_include;
    CloseIncludeFn pfn_close_include;
    void* include_context;
};

struct HlslSourceInfo {
    std::uint32_t type;
    const void* next;
    const char* entry_point;
    ShaderCode secondary_code;
    const char* profile;
};

struct Api {
    GetVersionFn get_version{};
    CompileFn compile{};
    FreeMessagesFn free_messages{};
    FreeShaderCodeFn free_shader_code{};
    SetLogCallbackFn set_log_callback{};
    ParseDxbcFn parse_dxbc{};
    FreeDxbcFn free_dxbc{};
};

} // namespace vkd3d_abi

// Built-in d3dcompiler_47.dll. Compiles Win64 HLSL to DXBC (SM4/5) or legacy
// D3DBC (SM1-3) through an optional, lazily dlopened WineHQ libvkd3d-shader
// (>= 2.2) library that is never vendored or linked at build time.
class D3DCompiler {
public:
    D3DCompiler(Memory& memory, VirtualMemory& vm);
    ~D3DCompiler();
    D3DCompiler(const D3DCompiler&) = delete;
    D3DCompiler& operator=(const D3DCompiler&) = delete;

    // Public DLL exports of d3dcompiler_47.dll. Private COM methods return false.
    static bool exports(std::string_view name);
    // Optional host compiler library: TRANSMUTE_VKD3D_SHADER, else
    // libvkd3d-shader.dylib next to the runner, else TRANSMUTE_VKD3D_SHADER_DEFAULT
    // if configured and present, else dyld search.
    static std::string library_path();
    // Verify a signed DXBC container through the lazily loaded vkd3d-shader
    // library (`vkd3d_shader_parse_dxbc` with flags == 0).
    static bool verify_dxbc(std::span<const std::byte> container) noexcept;

    void bind(std::function<Va(std::string_view)> register_service);
    std::optional<Va> dispatch(std::string_view name, Call& call);
    Va live_blobs() const;

    // Test seams: inject a C ABI table or override the dlopen path per instance.
    void use_backend(vkd3d_abi::Api api);
    void set_library_path(std::string path);

private:
    struct Impl;
    Memory& memory_;
    VirtualMemory& vm_;
    std::function<Va(std::string_view)> register_service_;
    std::unique_ptr<Impl> impl_;
};

} // namespace transmute::win64
