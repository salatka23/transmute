#pragma once

#include "win64/loader/pe.hpp"

namespace transmute::win64 {

// Data-only PE layout. No executable image is created and there is no
// dependency on the file's ISA, imports, relocation table, TLS or entrypoint.
class PeDataFile {
public:
    static std::optional<PeDataFile> parse(std::vector<std::uint8_t> file, bool image);
    bool image() const noexcept { return image_; }
    std::size_t size() const noexcept { return size_; }
    PeDirectory resource_directory() const noexcept { return directory_; }
    // Offset of the resource tree in this mapping, not necessarily its RVA.
    std::uint32_t resource_offset() const noexcept { return offset_; }
    void copy_to(Memory& memory, Va base) const;

private:
    struct Part {
        std::uint32_t rva, offset, size;
    };
    bool image_{};
    std::size_t size_{};
    PeDirectory directory_;
    std::uint32_t offset_{};
    std::vector<std::uint8_t> file_;
    std::vector<Part> parts_;
};

} // namespace transmute::win64
