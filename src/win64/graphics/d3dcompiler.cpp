#include "win64/graphics/d3dcompiler.hpp"

#include "win64/abi/call.hpp"
#include "win64/graphics/dxbc.hpp"
#include "win64/runtime/vm.hpp"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif
#endif

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <span>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#ifndef TRANSMUTE_VKD3D_SHADER_DEFAULT
#define TRANSMUTE_VKD3D_SHADER_DEFAULT ""
#endif

namespace transmute::win64 {
namespace {

using Dword = std::uint32_t;
using Name = std::string_view;

// Verify our C ABI mirror matches WineHQ libvkd3d-shader 2.2 on 64-bit targets.
static_assert(sizeof(void*) == 8);
static_assert(sizeof(vkd3d_abi::CompileOption) == 8);
static_assert(sizeof(vkd3d_abi::ShaderCode) == 16);
static_assert(sizeof(vkd3d_abi::CompileInfo) == 64);
static_assert(offsetof(vkd3d_abi::CompileInfo, next) == 8);
static_assert(offsetof(vkd3d_abi::CompileInfo, source) == 16);
static_assert(offsetof(vkd3d_abi::CompileInfo, source_type) == 32);
static_assert(offsetof(vkd3d_abi::CompileInfo, target_type) == 36);
static_assert(offsetof(vkd3d_abi::CompileInfo, options) == 40);
static_assert(offsetof(vkd3d_abi::CompileInfo, option_count) == 48);
static_assert(offsetof(vkd3d_abi::CompileInfo, log_level) == 52);
static_assert(offsetof(vkd3d_abi::CompileInfo, source_name) == 56);
static_assert(sizeof(vkd3d_abi::Macro) == 16);
static_assert(sizeof(vkd3d_abi::PreprocessInfo) == 56);
static_assert(offsetof(vkd3d_abi::PreprocessInfo, macros) == 16);
static_assert(offsetof(vkd3d_abi::PreprocessInfo, macro_count) == 24);
static_assert(offsetof(vkd3d_abi::PreprocessInfo, pfn_open_include) == 32);
static_assert(offsetof(vkd3d_abi::PreprocessInfo, pfn_close_include) == 40);
static_assert(offsetof(vkd3d_abi::PreprocessInfo, include_context) == 48);
static_assert(sizeof(vkd3d_abi::HlslSourceInfo) == 48);
static_assert(offsetof(vkd3d_abi::HlslSourceInfo, entry_point) == 16);
static_assert(offsetof(vkd3d_abi::HlslSourceInfo, secondary_code) == 24);
static_assert(offsetof(vkd3d_abi::HlslSourceInfo, profile) == 40);

// Standard Win64 COM HRESULTs.
constexpr Dword hr_ok = 0x00000000u;
constexpr Dword hr_not_impl = 0x80004001u;
constexpr Dword hr_no_interface = 0x80004002u;
constexpr Dword hr_pointer = 0x80004003u;
constexpr Dword hr_fail = 0x80004005u;
constexpr Dword hr_out_of_memory = 0x8007000eu;
constexpr Dword hr_invalid_arg = 0x80070057u;

// D3DCOMPILE_* Flags1 bits (d3dcompiler.h).
constexpr Dword flag_debug = 0x00000001u;
constexpr Dword flag_pack_matrix_row_major = 0x00000008u;
constexpr Dword flag_pack_matrix_column_major = 0x00000010u;
constexpr Dword flag_enable_strictness = 0x00000800u;
constexpr Dword flag_enable_backwards_compatibility = 0x00001000u;
constexpr Dword flag_ieee_strictness = 0x00002000u;
constexpr Dword flag_warnings_are_errors = 0x00040000u;
// Valid documented Flags1 bits: 0..15 and 18..23 (16 and 17 are reserved).
constexpr Dword valid_flags1_mask = 0x00fcffffu;

// D3DCOMPILE_EFFECT_* / D3DCOMPILE_FLAGS2_* Flags2 bits (d3dcompiler.h).
constexpr Dword flag2_effect_child_effect = 0x00000001u;
constexpr Dword flag2_effect_allow_slow_ops = 0x00000002u;
constexpr Dword flag2_force_root_sig_1_0 = 0x00000010u;
constexpr Dword flag2_force_root_sig_1_1 = 0x00000020u;
constexpr Dword flag2_root_sig_mask = flag2_force_root_sig_1_0 | flag2_force_root_sig_1_1;
constexpr Dword valid_flags2_mask = flag2_effect_child_effect | flag2_effect_allow_slow_ops | flag2_root_sig_mask;

// D3DCOMPILE_SECDATA_* bits for D3DCompile2.
constexpr Dword valid_secdata_flags_mask = 0x00000007u;

// D3D_COMPILE_STANDARD_FILE_INCLUDE ((ID3DInclude*)(UINT_PTR)1).
constexpr Va standard_file_include = 1;

// Conservative bounds for guest inputs and allocated guest blobs.
constexpr std::size_t max_source_bytes = 16u << 20;
constexpr std::size_t max_blob_bytes = 64u << 20;
constexpr std::size_t blob_budget = 256u << 20;
constexpr std::size_t max_source_name = 4096;
constexpr std::size_t max_entry_point = 1024;
constexpr std::size_t max_target = 64;
constexpr std::size_t max_macros = 4096;
constexpr std::size_t max_macro_name = 1024;
constexpr std::size_t max_macro_value = 65536;
constexpr std::size_t max_macro_total_bytes = 4u << 20;

// Guest blob layout: [0..7] vtable VA, [8..15] padding, [16..] payload bytes.
constexpr std::size_t blob_header_bytes = 16;

struct Guid {
    Dword first;
    std::uint16_t second, third;
    std::array<std::uint8_t, 8> last;
    bool operator==(const Guid&) const = default;
};
static_assert(sizeof(Guid) == 16);

// IID_IUnknown: {00000000-0000-0000-C000-000000000046}
constexpr Guid iid_iunknown{0x00000000u, 0x0000u, 0x0000u, {0xc0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};
// IID_ID3D10Blob / IID_ID3DBlob: {8BA5FB08-5195-40E2-AC58-0D989C3A0102}
constexpr Guid iid_id3d10blob{0x8ba5fb08u, 0x5195u, 0x40e2u, {0xac, 0x58, 0x0d, 0x98, 0x9c, 0x3a, 0x01, 0x02}};

struct GuestMacro {
    Va name;
    Va definition;
};
static_assert(sizeof(GuestMacro) == 16);

constexpr std::array<Name, 5> blob_vtable_methods{
    "D3DBlob.QueryInterface",
    "D3DBlob.AddRef",
    "D3DBlob.Release",
    "D3DBlob.GetBufferPointer",
    "D3DBlob.GetBufferSize",
};

enum class ProfileDisposition { SupportedDxbc, SupportedD3dbc, UnsupportedEffect, UnsupportedOther, UnsupportedSm6, Unknown };

struct TargetClassification {
    ProfileDisposition disposition{ProfileDisposition::Unknown};
    std::uint32_t target_type{};
};

template <std::size_t N>
bool contains(const std::array<Name, N>& sorted, Name value) {
    return std::binary_search(sorted.begin(), sorted.end(), value);
}

TargetClassification classify_target(Name target) {
    static constexpr std::array<Name, 26> dxbc_profiles{
        "cs_4_0", "cs_4_1", "cs_5_0", "cs_5_1",
        "ds_5_0", "ds_5_1",
        "gs_4_0", "gs_4_1", "gs_5_0", "gs_5_1",
        "hs_5_0", "hs_5_1",
        "ps_4_0", "ps_4_0_level_9_0", "ps_4_0_level_9_1", "ps_4_0_level_9_3", "ps_4_1", "ps_5_0", "ps_5_1",
        "vs_4_0", "vs_4_0_level_9_0", "vs_4_0_level_9_1", "vs_4_0_level_9_3", "vs_4_1", "vs_5_0", "vs_5_1",
    };
    static constexpr std::array<Name, 35> d3dbc_profiles{
        "ps.1.0", "ps.1.1", "ps.1.2", "ps.1.3", "ps.1.4",
        "ps.2.0", "ps.2.a", "ps.2.b", "ps.2.sw", "ps.3.0",
        "ps_1_0", "ps_1_1", "ps_1_2", "ps_1_3", "ps_1_4",
        "ps_2_0", "ps_2_a", "ps_2_b", "ps_2_sw", "ps_3_0", "ps_3_sw",
        "vs.1.0", "vs.1.1", "vs.2.0", "vs.2.a", "vs.2.sw", "vs.3.0", "vs.3.sw",
        "vs_1_0", "vs_1_1", "vs_2_0", "vs_2_a", "vs_2_sw", "vs_3_0", "vs_3_sw",
    };
    static constexpr std::array<Name, 4> effect_profiles{
        "fx_2_0", "fx_4_0", "fx_4_1", "fx_5_0",
    };
    static constexpr std::array<Name, 8> other_unsupported_profiles{
        "lib_4_0", "lib_4_0_level_9_1", "lib_4_0_level_9_3", "lib_4_1", "lib_5_0",
        "rootsig_1_0", "rootsig_1_1",
        "tx_1_0",
    };
    static_assert(std::ranges::is_sorted(dxbc_profiles));
    static_assert(std::ranges::is_sorted(d3dbc_profiles));
    static_assert(std::ranges::is_sorted(effect_profiles));
    static_assert(std::ranges::is_sorted(other_unsupported_profiles));

    if (contains(dxbc_profiles, target)) {
        return {ProfileDisposition::SupportedDxbc, vkd3d_abi::target_dxbc_tpf};
    }
    if (contains(d3dbc_profiles, target)) {
        return {ProfileDisposition::SupportedD3dbc, vkd3d_abi::target_d3d_bytecode};
    }
    if (contains(effect_profiles, target)) {
        return {ProfileDisposition::UnsupportedEffect, 0};
    }
    if (contains(other_unsupported_profiles, target)) {
        return {ProfileDisposition::UnsupportedOther, 0};
    }
    // Shader Model 6+ profiles (vs_6_0, ps_6_6, cs_6_0, lib_6_3, ms_6_5, as_6_5, ...).
    if (target.size() >= 6) {
        const auto pos = target.find("_6_");
        if (pos == 2 || pos == 3) {
            const auto stage = target.substr(0, pos);
            if (stage == "vs" || stage == "ps" || stage == "cs" || stage == "gs" ||
                stage == "hs" || stage == "ds" || stage == "ms" || stage == "as" || stage == "lib") {
                return {ProfileDisposition::UnsupportedSm6, 0};
            }
        }
    }
    return {ProfileDisposition::Unknown, 0};
}

enum class StringStatus { Ok, TooLong };

StringStatus read_bounded_narrow(const Memory& memory, Va address, std::size_t limit, std::string& out) {
    out.clear();
    for (std::size_t i = 0; i <= limit; ++i) {
        const char ch = memory.read<char>(address + i);
        if (!ch) return StringStatus::Ok;
        if (i == limit) return StringStatus::TooLong;
        out.push_back(ch);
    }
    return StringStatus::TooLong;
}

// Keep vkd3d-shader's internal FIXME/ERR debug channel off host stderr unless
// VKD3D_SHADER_DEBUG is explicitly requested, so --stats JSON stays intact.
extern "C" void silent_vkd3d_log(const char*, std::va_list) {}

struct IncludeGuardContext {
    Va guest_include{};
    bool unsupported_hit{};
    std::string failed_filename;
};

// Always installed on PreprocessInfo so vkd3d-shader never falls back to its
// default POSIX fopen() include handler and never reads host files.
extern "C" int reject_open_include(const char* filename, bool, const char*, void* context,
                                   vkd3d_abi::ShaderCode* out) {
    if (out) *out = {};
    if (auto* ctx = static_cast<IncludeGuardContext*>(context)) {
        if (ctx->guest_include != 0) ctx->unsupported_hit = true;
        if (ctx->failed_filename.empty() && filename) ctx->failed_filename = filename;
    }
    return vkd3d_abi::error;
}

extern "C" void reject_close_include(const vkd3d_abi::ShaderCode*, void*) {}

void* open_dynamic_library(const std::string& path, std::string& error_out) {
#if defined(_WIN32)
    HMODULE mod = LoadLibraryA(path.c_str());
    if (!mod) {
        error_out = "LoadLibraryA failed (Win32 error " + std::to_string(GetLastError()) + ")";
        return nullptr;
    }
    return reinterpret_cast<void*>(mod);
#else
    void* handle = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!handle) {
        const char* err = dlerror();
        error_out = err ? err : "dlopen failed";
        return nullptr;
    }
    return handle;
#endif
}

void close_dynamic_library(void* handle) {
    if (!handle) return;
#if defined(_WIN32)
    FreeLibrary(reinterpret_cast<HMODULE>(handle));
#else
    dlclose(handle);
#endif
}

template <class Fn>
bool resolve_symbol(void* handle, const char* name, Fn& out) {
    static_assert(sizeof(Fn) == sizeof(void*));
#if defined(_WIN32)
    FARPROC sym = GetProcAddress(reinterpret_cast<HMODULE>(handle), name);
    if (!sym) return false;
    void* raw = reinterpret_cast<void*>(sym);
    std::memcpy(&out, &raw, sizeof(out));
    return true;
#else
    void* sym = dlsym(handle, name);
    if (!sym) return false;
    std::memcpy(&out, &sym, sizeof(out));
    return true;
#endif
}

std::string default_dylib_name() {
#if defined(_WIN32)
    return "libvkd3d-shader-1.dll";
#elif defined(__APPLE__)
    return "libvkd3d-shader.dylib";
#else
    return "libvkd3d-shader.so.1";
#endif
}

} // namespace

struct D3DCompiler::Impl {
    Memory& memory;
    VirtualMemory& vm;
    std::function<Va(std::string_view)>& register_service;

    mutable std::mutex state_mutex;
    Va vtable_va{};
    struct BlobRecord {
        std::size_t size{};
        std::size_t allocated{};
        Dword refs{1};
    };
    std::unordered_map<Va, BlobRecord> blobs;
    std::size_t allocated_bytes{};

    std::mutex load_mutex;
    std::string library_path_override;
    bool load_attempted{};
    bool backend_ready{};
    void* library_handle{};
    vkd3d_abi::Api api{};
    std::string load_error;

    std::mutex compile_mutex;

    explicit Impl(D3DCompiler& owner)
        : memory(owner.memory_), vm(owner.vm_), register_service(owner.register_service_) {}

    ~Impl() {
        if (library_handle) close_dynamic_library(library_handle);
    }

    static bool validate_api(const vkd3d_abi::Api& candidate, std::string_view source, std::string& error_out) {
        if (!candidate.get_version) {
            error_out = std::string(source) + ": missing symbol vkd3d_shader_get_version";
            return false;
        }
        if (!candidate.compile) {
            error_out = std::string(source) + ": missing symbol vkd3d_shader_compile";
            return false;
        }
        if (!candidate.free_shader_code) {
            error_out = std::string(source) + ": missing symbol vkd3d_shader_free_shader_code";
            return false;
        }
        if (!candidate.free_messages) {
            error_out = std::string(source) + ": missing symbol vkd3d_shader_free_messages";
            return false;
        }
        unsigned int major = 0, minor = 0;
        const char* ver_str = candidate.get_version(&major, &minor);
        if (major < 2 || (major == 2 && minor < 2)) {
            error_out = std::string(source) + ": requires WineHQ vkd3d-shader >= 2.2, found " +
                        std::to_string(major) + "." + std::to_string(minor) +
                        (ver_str && *ver_str ? std::string(" (") + ver_str + ")" : "");
            return false;
        }
        const char* debug_env = std::getenv("VKD3D_SHADER_DEBUG");
        if (candidate.set_log_callback && (!debug_env || !*debug_env)) {
            candidate.set_log_callback(silent_vkd3d_log);
        }
        return true;
    }

    void use_backend(vkd3d_abi::Api candidate) {
        std::lock_guard lock(load_mutex);
        if (library_handle) {
            close_dynamic_library(library_handle);
            library_handle = nullptr;
        }
        load_attempted = true;
        api = {};
        load_error.clear();
        backend_ready = validate_api(candidate, "<injected-backend>", load_error);
        if (backend_ready) api = candidate;
    }

    void set_library_path(std::string path) {
        std::lock_guard load_lock(load_mutex);
        if (library_handle) {
            close_dynamic_library(library_handle);
            library_handle = nullptr;
        }
        library_path_override = std::move(path);
        load_attempted = false;
        backend_ready = false;
        api = {};
        load_error.clear();
    }

    bool ensure_backend(vkd3d_abi::Api& out_api, std::string& out_error) {
        std::lock_guard lock(load_mutex);
        if (!load_attempted) {
            load_attempted = true;
            const std::string path =
                library_path_override.empty() ? D3DCompiler::library_path() : library_path_override;
            std::string dl_err;
            void* handle = open_dynamic_library(path, dl_err);
            if (!handle) {
                load_error = path + ": " + dl_err;
                std::fprintf(stderr,
                             "transmute-win64: d3dcompiler_47.dll: optional vkd3d-shader 2.2 library unavailable (%s); "
                             "set TRANSMUTE_VKD3D_SHADER=/absolute/path/libvkd3d-shader.dylib\n",
                             load_error.c_str());
            } else {
                vkd3d_abi::Api candidate{};
                (void)resolve_symbol(handle, "vkd3d_shader_get_version", candidate.get_version);
                (void)resolve_symbol(handle, "vkd3d_shader_compile", candidate.compile);
                (void)resolve_symbol(handle, "vkd3d_shader_free_shader_code", candidate.free_shader_code);
                (void)resolve_symbol(handle, "vkd3d_shader_free_messages", candidate.free_messages);
                (void)resolve_symbol(handle, "vkd3d_shader_set_log_callback", candidate.set_log_callback);
                (void)resolve_symbol(handle, "vkd3d_shader_parse_dxbc", candidate.parse_dxbc);
                (void)resolve_symbol(handle, "vkd3d_shader_free_dxbc", candidate.free_dxbc);
                if (validate_api(candidate, path, load_error)) {
                    library_handle = handle;
                    api = candidate;
                    backend_ready = true;
                } else {
                    close_dynamic_library(handle);
                    std::fprintf(stderr,
                                 "transmute-win64: d3dcompiler_47.dll: incompatible vkd3d-shader library (%s)\n",
                                 load_error.c_str());
                }
            }
        }
        if (!backend_ready) {
            out_error = load_error;
            return false;
        }
        out_api = api;
        return true;
    }

    // Must hold state_mutex.
    Va ensure_vtable_locked() {
        if (vtable_va) return vtable_va;
        if (!register_service) throw std::runtime_error("d3dcompiler_47.dll service registry unavailable");
        std::array<Va, blob_vtable_methods.size()> slots{};
        for (std::size_t i = 0; i < blob_vtable_methods.size(); ++i) {
            slots[i] = register_service(blob_vtable_methods[i]);
        }
        const Va table = vm.allocate(slots.size() * sizeof(Va), true);
        if (!table) return 0;
        try {
            memory.write(table, slots.data(), slots.size() * sizeof(Va));
        } catch (...) {
            vm.release(table);
            throw;
        }
        vtable_va = table;
        return vtable_va;
    }

    // Allocates a guest ID3DBlob/ID3D10Blob initialized with `data` (if provided)
    // or zeroed (if `data` is nullptr). `size` is returned by GetBufferSize().
    Dword create_blob(const void* data, std::size_t size, Va& out_blob) {
        out_blob = 0;
        if (size > max_blob_bytes) return hr_out_of_memory;
        const std::size_t payload_alloc = std::max<std::size_t>(size, 1);
        const std::size_t total_alloc = blob_header_bytes + payload_alloc;

        std::lock_guard lock(state_mutex);
        if (total_alloc > blob_budget || allocated_bytes > blob_budget - total_alloc) return hr_out_of_memory;
        const Va table = ensure_vtable_locked();
        if (!table) return hr_out_of_memory;

        const Va object = vm.allocate(total_alloc, data == nullptr);
        if (!object) return hr_out_of_memory;
        try {
            const std::array<Va, 2> header{table, 0};
            memory.write(object, header.data(), sizeof(header));
            if (data && size > 0) {
                memory.write(object + blob_header_bytes, data, size);
            } else if (data && size == 0) {
                const std::uint8_t zero = 0;
                memory.write(object + blob_header_bytes, &zero, 1);
            }
            auto [it, inserted] = blobs.try_emplace(object, BlobRecord{size, total_alloc, 1});
            if (!inserted) {
                vm.release(object);
                return hr_fail;
            }
            allocated_bytes += total_alloc;
            out_blob = object;
            return hr_ok;
        } catch (...) {
            vm.release(object);
            throw;
        }
    }

    // Error/warning blobs on Windows include a trailing NUL byte in GetBufferSize().
    Dword create_message_blob(std::string_view message, Va& out_blob) {
        out_blob = 0;
        if (message.empty()) return hr_ok;
        if (message.size() >= max_blob_bytes) message = message.substr(0, max_blob_bytes - 1);
        std::string terminated(message);
        // Include the terminating NUL in both payload and GetBufferSize().
        return create_blob(terminated.c_str(), terminated.size() + 1, out_blob);
    }

    Dword write_error_message(Va pp_error_msgs, std::string_view message, Dword fallback_hr) {
        if (!pp_error_msgs || message.empty()) return fallback_hr;
        Va err_blob = 0;
        const Dword blob_hr = create_message_blob(message, err_blob);
        if (blob_hr != hr_ok) return blob_hr;
        try {
            memory.write(pp_error_msgs, err_blob);
        } catch (...) {
            release_blob(err_blob);
            throw;
        }
        return fallback_hr;
    }

    Dword release_blob(Va self) {
        std::lock_guard lock(state_mutex);
        auto it = blobs.find(self);
        if (it == blobs.end()) return 0;
        if (--it->second.refs > 0) return it->second.refs;
        allocated_bytes -= it->second.allocated;
        blobs.erase(it);
        vm.release(self);
        return 0;
    }

    Va blob_method(Name method, Call& c) {
        const Va self = c.arg(0);
        if (method == "QueryInterface") {
            const Va riid = c.arg(1);
            const Va ppv = c.arg(2);
            if (!ppv) return hr_pointer;
            memory.write(ppv, Va{0});
            if (!riid) return hr_pointer;
            const Guid id = memory.read<Guid>(riid);
            std::lock_guard lock(state_mutex);
            auto it = blobs.find(self);
            if (it == blobs.end()) return hr_invalid_arg;
            if (id != iid_iunknown && id != iid_id3d10blob) return hr_no_interface;
            memory.write(ppv, self);
            if (it->second.refs < UINT32_MAX) ++it->second.refs;
            return hr_ok;
        }
        if (method == "AddRef") {
            std::lock_guard lock(state_mutex);
            auto it = blobs.find(self);
            if (it == blobs.end()) return 0;
            if (it->second.refs < UINT32_MAX) ++it->second.refs;
            return it->second.refs;
        }
        if (method == "Release") {
            return release_blob(self);
        }
        if (method == "GetBufferPointer") {
            std::lock_guard lock(state_mutex);
            return blobs.contains(self) ? self + blob_header_bytes : 0;
        }
        if (method == "GetBufferSize") {
            std::lock_guard lock(state_mutex);
            auto it = blobs.find(self);
            return it != blobs.end() ? Va(it->second.size) : 0;
        }
        return hr_not_impl;
    }

    Va create_blob_api(Call& c) {
        const Va size = c.arg(0);
        const Va pp_blob = c.arg(1);
        if (!pp_blob) return hr_invalid_arg;
        memory.write(pp_blob, Va{0});
        if (size > max_blob_bytes) return hr_out_of_memory;
        Va blob = 0;
        const Dword hr = create_blob(nullptr, std::size_t(size), blob);
        if (hr != hr_ok) return hr;
        try {
            memory.write(pp_blob, blob);
        } catch (...) {
            release_blob(blob);
            throw;
        }
        return hr_ok;
    }

    Va compile_common(Va p_src_data, Va src_data_size, Va p_source_name, Va p_defines, Va p_include,
                      Va p_entrypoint, Va p_target, Dword flags1, Dword flags2,
                      Va pp_code, Va pp_error_msgs) {
        if (pp_code && pp_error_msgs && pp_code == pp_error_msgs) return hr_invalid_arg;
        if (pp_error_msgs) memory.write(pp_error_msgs, Va{0});
        if (pp_code) memory.write(pp_code, Va{0});

        if (!p_src_data) return hr_invalid_arg;
        if (src_data_size > max_source_bytes) {
            return write_error_message(pp_error_msgs,
                                       "D3DCompile: shader source size exceeds 16 MiB limit\n", hr_invalid_arg);
        }

        if ((flags1 & ~valid_flags1_mask) != 0) {
            return write_error_message(pp_error_msgs,
                                       "D3DCompile: invalid or reserved Flags1 bit specified\n", hr_invalid_arg);
        }
        if ((flags1 & flag_enable_strictness) && (flags1 & flag_enable_backwards_compatibility)) {
            return write_error_message(
                pp_error_msgs,
                "error X3116: D3DCOMPILE_ENABLE_STRICTNESS and D3DCOMPILE_ENABLE_BACKWARDS_COMPATIBILITY are mutually exclusive\n",
                hr_invalid_arg);
        }
        if ((flags2 & ~valid_flags2_mask) != 0) {
            return write_error_message(pp_error_msgs,
                                       "D3DCompile: invalid Flags2 bit specified\n", hr_invalid_arg);
        }
        if ((flags2 & flag2_root_sig_mask) == flag2_root_sig_mask) {
            return write_error_message(pp_error_msgs,
                                       "D3DCompile: conflicting root signature Flags2 bits specified\n", hr_invalid_arg);
        }
        if (flags2 & flag2_root_sig_mask) {
            return write_error_message(pp_error_msgs,
                                       "D3DCompile: root signature compilation flags in Flags2 are not supported\n",
                                       hr_not_impl);
        }

        if (!p_target) {
            return write_error_message(pp_error_msgs,
                                       "D3DCompile: pTarget pointer is null\n", hr_invalid_arg);
        }
        std::string target;
        if (read_bounded_narrow(memory, p_target, max_target, target) != StringStatus::Ok || target.empty()) {
            return write_error_message(pp_error_msgs,
                                       "D3DCompile: invalid or oversized target profile string\n", hr_invalid_arg);
        }

        const auto target_info = classify_target(target);
        if (target_info.disposition == ProfileDisposition::UnsupportedEffect) {
            return write_error_message(
                pp_error_msgs,
                "D3DCompile: effect target profile '" + target + "' is not supported\n", hr_not_impl);
        }
        if (target_info.disposition == ProfileDisposition::UnsupportedSm6) {
            return write_error_message(
                pp_error_msgs,
                "D3DCompile: Shader Model 6+ target profile '" + target +
                    "' requires DXIL (dxcompiler.dll) and is not supported by d3dcompiler_47.dll\n",
                hr_not_impl);
        }
        if (target_info.disposition == ProfileDisposition::UnsupportedOther) {
            return write_error_message(
                pp_error_msgs,
                "D3DCompile: target profile '" + target + "' is not supported\n", hr_not_impl);
        }
        if (target_info.disposition == ProfileDisposition::Unknown) {
            return write_error_message(
                pp_error_msgs,
                "error X3506: unrecognized compiler target '" + target + "'\n", hr_invalid_arg);
        }

        if (!p_entrypoint) {
            return write_error_message(pp_error_msgs,
                                       "D3DCompile: pEntrypoint pointer is invalid\n", hr_invalid_arg);
        }
        std::string entrypoint;
        if (read_bounded_narrow(memory, p_entrypoint, max_entry_point, entrypoint) != StringStatus::Ok ||
            entrypoint.empty()) {
            return write_error_message(pp_error_msgs,
                                       "D3DCompile: invalid or oversized pEntrypoint string\n", hr_invalid_arg);
        }

        std::string source_name;
        const char* source_name_ptr = nullptr;
        if (p_source_name) {
            if (read_bounded_narrow(memory, p_source_name, max_source_name, source_name) != StringStatus::Ok) {
                return write_error_message(pp_error_msgs,
                                           "D3DCompile: pSourceName exceeds maximum supported length\n", hr_invalid_arg);
            }
            source_name_ptr = source_name.c_str();
        }

        // Read null-terminated D3D_SHADER_MACRO array into stable host storage.
        struct StoredMacro {
            std::string name;
            std::string value;
        };
        std::vector<StoredMacro> stored_macros;
        std::size_t macro_bytes = 0;
        if (p_defines) {
            for (std::size_t i = 0; ; ++i) {
                if (i == max_macros) {
                    return write_error_message(pp_error_msgs,
                                               "D3DCompile: pDefines exceeds 4096-macro limit or is unterminated\n",
                                               hr_invalid_arg);
                }
                const auto entry = memory.read<GuestMacro>(p_defines + i * sizeof(GuestMacro));
                if (!entry.name) break;
                StoredMacro m;
                if (read_bounded_narrow(memory, entry.name, max_macro_name, m.name) != StringStatus::Ok) {
                    return write_error_message(pp_error_msgs,
                                               "D3DCompile: macro name exceeds maximum length\n", hr_invalid_arg);
                }
                if (entry.definition) {
                    if (read_bounded_narrow(memory, entry.definition, max_macro_value, m.value) != StringStatus::Ok) {
                        return write_error_message(pp_error_msgs,
                                                   "D3DCompile: macro definition exceeds maximum length\n",
                                                   hr_invalid_arg);
                    }
                }
                // Note: when Definition is NULL, m.value stays "" (non-null)
                // because vkd3d-shader 2.2 passes macro.value directly to "%s".
                if (m.name.empty()) continue;
                const std::size_t entry_bytes = m.name.size() + m.value.size();
                if (entry_bytes > max_macro_total_bytes - macro_bytes) {
                    return write_error_message(pp_error_msgs,
                                               "D3DCompile: total macro text exceeds 4 MiB limit\n", hr_invalid_arg);
                }
                macro_bytes += entry_bytes;
                stored_macros.push_back(std::move(m));
            }
        }

        // Read the exact guest source span before touching the host compiler.
        std::vector<char> source(static_cast<std::size_t>(src_data_size));
        if (src_data_size > 0) {
            memory.read(p_src_data, source.data(), source.size());
        }
        // Win64 callers frequently pass sizeof(literal) (trailing NUL) or a
        // NUL-terminated fixed buffer. Truncate at the first NUL byte.
        std::size_t effective_source_size = source.size();
        if (!source.empty()) {
            if (const void* nul = std::memchr(source.data(), '\0', source.size())) {
                effective_source_size = static_cast<std::size_t>(static_cast<const char*>(nul) - source.data());
            }
        }

        // Lazily load optional WineHQ vkd3d-shader >= 2.2 backend.
        vkd3d_abi::Api compiler_api{};
        std::string backend_error;
        if (!ensure_backend(compiler_api, backend_error)) {
            return write_error_message(
                pp_error_msgs,
                "D3DCompile: optional vkd3d-shader 2.2 backend unavailable (" + backend_error +
                    "); set TRANSMUTE_VKD3D_SHADER=/absolute/path/libvkd3d-shader.dylib\n",
                hr_not_impl);
        }

        std::vector<vkd3d_abi::Macro> abi_macros;
        abi_macros.reserve(stored_macros.size());
        for (const auto& m : stored_macros) {
            abi_macros.push_back({m.name.c_str(), m.value.c_str()});
        }

        std::array<vkd3d_abi::CompileOption, 6> options{};
        unsigned int option_count = 0;
        auto push_option = [&](std::uint32_t name, unsigned int value) {
            options[option_count++] = {name, value};
        };
        push_option(vkd3d_abi::option_api_version, vkd3d_abi::api_version_2_2);
        push_option(vkd3d_abi::option_strip_debug, (flags1 & flag_debug) ? 0u : 1u);
        push_option(vkd3d_abi::option_ieee_754_fp, (flags1 & flag_ieee_strictness) ? 1u : 0u);
        if ((flags1 & flag_pack_matrix_row_major) && !(flags1 & flag_pack_matrix_column_major)) {
            push_option(vkd3d_abi::option_pack_matrix_order, vkd3d_abi::pack_matrix_row_major);
        } else {
            push_option(vkd3d_abi::option_pack_matrix_order, vkd3d_abi::pack_matrix_column_major);
        }
        std::uint32_t backcompat = vkd3d_abi::backcompat_const_global_uniforms;
        if (target_info.target_type == vkd3d_abi::target_d3d_bytecode) {
            backcompat |= vkd3d_abi::backcompat_double_as_float_alias;
        }
        if (flags1 & flag_enable_backwards_compatibility) {
            backcompat |= vkd3d_abi::backcompat_map_semantic_names |
                          vkd3d_abi::backcompat_allow_half_globals |
                          vkd3d_abi::backcompat_allow_packoffset_overlap;
        }
        push_option(vkd3d_abi::option_backward_compatibility, backcompat);
        push_option(vkd3d_abi::option_warn_implicit_truncation, 1u);

        IncludeGuardContext include_ctx{p_include, false, {}};

        vkd3d_abi::HlslSourceInfo hlsl_info{};
        hlsl_info.type = vkd3d_abi::struct_hlsl_source_info;
        hlsl_info.next = nullptr;
        hlsl_info.entry_point = entrypoint.c_str();
        hlsl_info.secondary_code = {nullptr, 0};
        hlsl_info.profile = target.c_str();

        vkd3d_abi::PreprocessInfo preproc_info{};
        preproc_info.type = vkd3d_abi::struct_preprocess_info;
        preproc_info.next = &hlsl_info;
        preproc_info.macros = abi_macros.empty() ? nullptr : abi_macros.data();
        preproc_info.macro_count = static_cast<unsigned int>(abi_macros.size());
        preproc_info.pfn_open_include = reject_open_include;
        preproc_info.pfn_close_include = reject_close_include;
        preproc_info.include_context = &include_ctx;

        static constexpr char empty_source[] = "";
        vkd3d_abi::CompileInfo compile_info{};
        compile_info.type = vkd3d_abi::struct_compile_info;
        compile_info.next = &preproc_info;
        compile_info.source.code = effective_source_size > 0 ? static_cast<const void*>(source.data())
                                                             : static_cast<const void*>(empty_source);
        compile_info.source.size = effective_source_size;
        compile_info.source_type = vkd3d_abi::source_hlsl;
        compile_info.target_type = target_info.target_type;
        compile_info.options = options.data();
        compile_info.option_count = option_count;
        compile_info.log_level = vkd3d_abi::log_warning;
        compile_info.source_name = source_name_ptr;

        vkd3d_abi::ShaderCode compiled{};
        char* raw_messages = nullptr;
        int ret = vkd3d_abi::error;
        {
            std::lock_guard compile_lock(compile_mutex);
            ret = compiler_api.compile(&compile_info, &compiled, &raw_messages);
        }

        struct ResultGuard {
            vkd3d_abi::Api api;
            vkd3d_abi::ShaderCode& code;
            char*& msgs;
            ~ResultGuard() {
                if (code.code) api.free_shader_code(&code);
                if (msgs) api.free_messages(msgs);
            }
        } guard{compiler_api, compiled, raw_messages};

        const std::string_view messages = (raw_messages && *raw_messages) ? std::string_view(raw_messages)
                                                                          : std::string_view{};

        if (ret < 0) {
            if (include_ctx.unsupported_hit) {
                std::string diag = "D3DCompile: #include";
                if (!include_ctx.failed_filename.empty()) diag += " \"" + include_ctx.failed_filename + "\"";
                diag += p_include == standard_file_include
                            ? " with D3D_COMPILE_STANDARD_FILE_INCLUDE is not supported\n"
                            : " with custom ID3DInclude callback is not supported\n";
                if (!messages.empty()) diag.append(messages);
                return write_error_message(pp_error_msgs, diag, hr_not_impl);
            }
            Dword hr = hr_fail;
            if (ret == vkd3d_abi::error_out_of_memory) hr = hr_out_of_memory;
            else if (ret == vkd3d_abi::error_invalid_argument) hr = hr_invalid_arg;
            else if (ret == vkd3d_abi::error_not_implemented) hr = hr_not_impl;
            if (!messages.empty()) {
                return write_error_message(pp_error_msgs, messages, hr);
            }
            return write_error_message(
                pp_error_msgs,
                "D3DCompile: vkd3d-shader failed (code " + std::to_string(ret) + ")\n", hr);
        }

        if ((flags1 & flag_warnings_are_errors) && !messages.empty()) {
            return write_error_message(pp_error_msgs, messages, hr_fail);
        }

        if (!compiled.code || compiled.size == 0) {
            return write_error_message(pp_error_msgs,
                                       "D3DCompile: vkd3d-shader returned an empty bytecode buffer\n", hr_fail);
        }
        if (compiled.size > max_blob_bytes) {
            return write_error_message(pp_error_msgs,
                                       "D3DCompile: compiled shader exceeds 64 MiB blob limit\n", hr_out_of_memory);
        }

        Va code_blob = 0;
        if (pp_code) {
            const Dword code_hr = create_blob(compiled.code, compiled.size, code_blob);
            if (code_hr != hr_ok) return code_hr;
        }

        Va err_blob = 0;
        if (pp_error_msgs && !messages.empty()) {
            const Dword err_hr = create_message_blob(messages, err_blob);
            if (err_hr != hr_ok) {
                if (code_blob) release_blob(code_blob);
                return err_hr;
            }
        }

        try {
            if (pp_code) memory.write(pp_code, code_blob);
            if (pp_error_msgs && err_blob) memory.write(pp_error_msgs, err_blob);
        } catch (...) {
            if (code_blob) release_blob(code_blob);
            if (err_blob) release_blob(err_blob);
            if (pp_code) {
                try { memory.write(pp_code, Va{0}); } catch (const MemoryFault&) {}
            }
            throw;
        }
        return hr_ok;
    }

    Va compile_api(Call& c) {
        return compile_common(c.arg(0), c.arg(1), c.arg(2), c.arg(3), c.arg(4), c.arg(5), c.arg(6),
                              Dword(c.arg(7)), Dword(c.arg(8)), c.arg(9), c.arg(10));
    }

    Va compile2_api(Call& c) {
        const Dword sec_flags = Dword(c.arg(9));
        const Va sec_data = c.arg(10);
        const Va sec_size = c.arg(11);
        const Va pp_code = c.arg(12);
        const Va pp_error_msgs = c.arg(13);

        if (pp_code && pp_error_msgs && pp_code == pp_error_msgs) return hr_invalid_arg;
        if (pp_error_msgs) memory.write(pp_error_msgs, Va{0});
        if (pp_code) memory.write(pp_code, Va{0});

        if ((sec_flags & ~valid_secdata_flags_mask) != 0) {
            return write_error_message(pp_error_msgs,
                                       "D3DCompile2: invalid SecondaryDataFlags bit specified\n", hr_invalid_arg);
        }
        if ((sec_data == 0) != (sec_size == 0) || (sec_flags != 0 && sec_data == 0)) {
            return write_error_message(pp_error_msgs,
                                       "D3DCompile2: invalid secondary data pointer/size combination\n", hr_invalid_arg);
        }
        if (sec_data != 0 || sec_size != 0 || sec_flags != 0) {
            return write_error_message(pp_error_msgs,
                                       "D3DCompile2: secondary data compilation is not supported\n", hr_not_impl);
        }

        return compile_common(c.arg(0), c.arg(1), c.arg(2), c.arg(3), c.arg(4), c.arg(5), c.arg(6),
                              Dword(c.arg(7)), Dword(c.arg(8)), pp_code, pp_error_msgs);
    }
};

D3DCompiler::D3DCompiler(Memory& memory, VirtualMemory& vm)
    : memory_(memory), vm_(vm), impl_(std::make_unique<Impl>(*this)) {}

D3DCompiler::~D3DCompiler() = default;

bool D3DCompiler::exports(Name name) {
    return name == "D3DCompile" || name == "D3DCompile2" || name == "D3DCreateBlob";
}

std::string D3DCompiler::library_path() {
    if (const char* path = std::getenv("TRANSMUTE_VKD3D_SHADER"); path && *path) return path;
#if defined(__APPLE__)
    std::uint32_t size = 0;
    _NSGetExecutablePath(nullptr, &size);
    std::string exe(size, '\0');
    if (size && _NSGetExecutablePath(exe.data(), &size) == 0) {
        exe.resize(std::strlen(exe.c_str()));
        std::error_code error;
        const auto beside = std::filesystem::path(exe).parent_path() / "libvkd3d-shader.dylib";
        if (std::filesystem::exists(beside, error)) return beside.string();
    }
#endif
    std::error_code error;
    if (*TRANSMUTE_VKD3D_SHADER_DEFAULT && std::filesystem::exists(TRANSMUTE_VKD3D_SHADER_DEFAULT, error)) {
        return TRANSMUTE_VKD3D_SHADER_DEFAULT;
    }
    return default_dylib_name();
}

bool D3DCompiler::verify_dxbc(std::span<const std::byte> container) noexcept {
    if (container.empty()) return false;
    static std::mutex mutex;
    static bool attempted = false;
    static vkd3d_abi::ParseDxbcFn parse_dxbc = nullptr;
    static vkd3d_abi::FreeDxbcFn free_dxbc = nullptr;
    vkd3d_abi::ParseDxbcFn parse_fn = nullptr;
    vkd3d_abi::FreeDxbcFn free_fn = nullptr;
    try {
        std::lock_guard lock(mutex);
        if (!attempted) {
            attempted = true;
            std::string dl_err;
            const std::string path = D3DCompiler::library_path();
            if (void* handle = open_dynamic_library(path, dl_err)) {
                vkd3d_abi::GetVersionFn get_version{};
                vkd3d_abi::SetLogCallbackFn set_log_callback{};
                vkd3d_abi::ParseDxbcFn candidate_parse{};
                vkd3d_abi::FreeDxbcFn candidate_free{};
                (void)resolve_symbol(handle, "vkd3d_shader_get_version", get_version);
                (void)resolve_symbol(handle, "vkd3d_shader_set_log_callback", set_log_callback);
                (void)resolve_symbol(handle, "vkd3d_shader_parse_dxbc", candidate_parse);
                (void)resolve_symbol(handle, "vkd3d_shader_free_dxbc", candidate_free);
                unsigned int major = 0, minor = 0;
                if (get_version && candidate_parse && candidate_free &&
                    (get_version(&major, &minor), major > 2 || (major == 2 && minor >= 2))) {
                    const char* debug_env = std::getenv("VKD3D_SHADER_DEBUG");
                    if (set_log_callback && (!debug_env || !*debug_env)) {
                        set_log_callback(silent_vkd3d_log);
                    }
                    parse_dxbc = candidate_parse;
                    free_dxbc = candidate_free;
                } else {
                    close_dynamic_library(handle);
                }
            }
        }
        parse_fn = parse_dxbc;
        free_fn = free_dxbc;
    } catch (...) {
        return false;
    }
    if (!parse_fn || !free_fn) return false;
    const vkd3d_abi::ShaderCode code{container.data(), container.size()};
    vkd3d_abi::DxbcDesc desc{};
    const int rc = parse_fn(&code, 0u, &desc, nullptr);
    if (rc != vkd3d_abi::ok) return false;
    free_fn(&desc);
    return true;
}

void D3DCompiler::bind(std::function<Va(std::string_view)> register_service) {
    std::lock_guard lock(impl_->state_mutex);
    register_service_ = std::move(register_service);
    if (!dxbc::container_verifier()) dxbc::set_container_verifier(&D3DCompiler::verify_dxbc);
}

std::optional<Va> D3DCompiler::dispatch(Name name, Call& call) {
    const bool is_blob = name.starts_with("D3DBlob.");
    if (!exports(name) && !is_blob) return std::nullopt;
    try {
        if (name == "D3DCompile") return impl_->compile_api(call);
        if (name == "D3DCompile2") return impl_->compile2_api(call);
        if (name == "D3DCreateBlob") return impl_->create_blob_api(call);
        return impl_->blob_method(name.substr(8), call);
    } catch (const MemoryFault&) {
        return hr_pointer;
    } catch (const std::bad_alloc&) {
        return hr_out_of_memory;
    }
}

Va D3DCompiler::live_blobs() const {
    std::lock_guard lock(impl_->state_mutex);
    return Va(impl_->blobs.size());
}

void D3DCompiler::use_backend(vkd3d_abi::Api api) {
    impl_->use_backend(api);
}

void D3DCompiler::set_library_path(std::string path) {
    impl_->set_library_path(std::move(path));
}

} // namespace transmute::win64
