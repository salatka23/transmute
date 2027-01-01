#pragma once

#include "win64/memory.hpp"

#include <array>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace transmute::win64 {

// Declarative PE validation failures can be reported to a dynamic loader
// without hiding faults raised by actual guest execution.
struct PeError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

struct PeDirectory {
    std::uint32_t rva{}, size{};
};

struct PeImport {
    std::string dll, symbol;  // Empty symbol selects an ordinal.
    std::uint16_t ordinal{};
    std::uint32_t iat_rva{};
    bool delayed{};
    std::uint32_t module_handle_rva{};
    std::uint16_t hint{}; // Index into the export name table, ignored for ordinals.
};

struct PeExport {
    std::string name;
    std::uint16_t ordinal{};
    std::uint32_t rva{};     // Zero for a forwarder.
    std::string forwarder;   // DLL.Name or DLL.#Ordinal
};

struct PeTls {
    std::uint32_t index_rva{}, template_rva{}, template_size{}, zero_fill{}, alignment{};
    // Callback RVAs in invocation order. Read the initial bytes from the
    // mapped template so pointers inside it have already been relocated.
    std::vector<std::uint32_t> callbacks;
};

using ImportResolver =
    std::function<Va(std::string_view dll, std::string_view symbol, std::uint16_t ordinal)>;
using ModuleResolver = std::function<Va(std::string_view dll)>;

// A validated, re-mappable AMD64 PE32+ image. The loader owns no host process
// handles or thunks. Module discovery, lifetime and calls belong to the runtime.
class PeImage {
public:
    static PeImage load(const std::filesystem::path& path);
    // Borrow an already resolved descriptor. The DLL's sharing lease lasts
    // until unload, independently of when the last demand fill completes.
    static PeImage load(int descriptor, std::size_t size, std::shared_ptr<const void> lease);
    static PeImage parse(std::span<const std::uint8_t> file);
    static PeImage parse(std::vector<std::uint8_t>&& file); // keeps the buffer instead of a copy

    Va preferred_base() const noexcept { return preferred_base_; }
    std::uint32_t size() const noexcept { return size_; } // page-rounded mapping extent
    std::uint32_t entry_rva() const noexcept { return entry_rva_; }
    std::uint16_t subsystem() const noexcept { return subsystem_; }
    bool is_dll() const noexcept { return is_dll_; }
    bool relocatable() const noexcept { return relocatable_; }
    Va stack_reserve() const noexcept { return stack_reserve_; }
    Va stack_commit() const noexcept { return stack_commit_; }

    const std::vector<PeImport>& imports() const noexcept { return imports_; }
    const std::vector<PeExport>& exports() const noexcept;
    const PeExport* find_export(std::string_view name, std::uint16_t ordinal = 0,
                                std::optional<std::uint16_t> hint = {}) const;
    // Binding and GetProcAddress only need the target. Forwarders borrow
    // the same lifetime as the entries returned by find_export().
    struct ExportTarget { std::uint32_t rva; std::string_view forwarder; };
    std::optional<ExportTarget> export_target(std::string_view name, std::uint16_t ordinal,
                                              std::optional<std::uint16_t> hint = {}) const;
    const std::optional<PeTls>& tls() const noexcept { return tls_; }
    PeDirectory exception_directory() const noexcept { return exception_directory_; }
    PeDirectory cli_directory() const noexcept { return cli_directory_; }
    PeDirectory resource_directory() const noexcept { return resource_directory_; }

    // Map before binding to support circular imports. Bind resolves everything
    // first, then makes only IAT pages writable until the new slots are set.
    // Leave delay thunks to the guest's helper unless eager binding is requested
    // by supplying a module-handle resolver.
    void map(Memory& memory, Va base) const;
    // Drops the file contents, which only map() uses. It cannot run again.
    // The memory keeps them while a page of a loaded file is still unread.
    void release_file() noexcept { contents_.reset(); }
    void bind(Memory& memory, Va base, const ImportResolver& resolve,
              const ModuleResolver& eager_delay = {}) const;
    void bind_imports(Memory& memory, Va base, const std::function<Va(const PeImport&)>& resolve,
                      const ModuleResolver& eager_delay = {}) const;

private:
    friend class PeReader;
    struct Segment {
        std::uint32_t rva;
        std::span<const std::uint8_t> data; // in Contents::file
    };
    struct Relocation {
        // The validated image is at most 2 GiB even after alignment.
        // Keep the fixup width in the spare bit of the target RVA.
        std::uint32_t rva : 31;
        std::uint32_t wide : 1;
        unsigned width() const { return wide ? 8 : 4; }
    };
    struct Contents {
        std::shared_ptr<const void> file;
        std::vector<std::array<std::uint32_t,3>> sorted_exceptions;
        std::vector<Segment> segments;
        std::vector<Relocation> relocations; // sorted, without overlaps
        // The image bytes from `rva` on for a base moved by `delta`.
        // `out` holds zeros, as does every part of an image without data.
        void copy(Va rva, std::span<std::byte> out, Va delta) const;
    };
    Va preferred_base_{}, stack_reserve_{}, stack_commit_{};
    std::uint32_t size_{}, entry_rva_{};
    std::uint16_t subsystem_{};
    bool is_dll_{}, relocatable_{};
    bool lazy_{}; // the contents are a mapped file, read them on first use
    std::shared_ptr<const void> lease_;
    PeDirectory exception_directory_, resource_directory_, cli_directory_;
    std::shared_ptr<Contents> contents_;
    std::vector<std::uint8_t> page_rights_;
    std::vector<PeImport> imports_;
    std::vector<PeExport> exports_;
    struct DenseExports;
    std::shared_ptr<DenseExports> dense_exports_;
    std::uint32_t ordinal_base_{};
    std::vector<std::uint32_t> ordinal_index_; // only for sparse or reordered exports
    std::size_t first_named_{};
    std::optional<PeTls> tls_;
};

} // namespace transmute::win64
