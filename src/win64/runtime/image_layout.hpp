#pragma once

#include "win64/memory.hpp"

#include <array>
#include <memory>
#include <vector>

namespace transmute::win64 {

class File;

// What SEC_IMAGE makes of a PE file: its sections at their addresses. The
// file can be for any machine, and nothing in it is loaded, bound or run.
class ImageLayout {
public:
    using Ptr = std::shared_ptr<const ImageLayout>;
    static Ptr read(File& file); // throws FileError 193 when it is no such file

    Va size() const { return size_; }
    Va preferred_base() const { return base_; }
    bool relocatable() const { return !stripped_; }
    // SECTION_IMAGE_INFORMATION
    const std::array<std::uint8_t,64>& information() const { return information_; }
    // A private copy of the image at unused addresses, of which the first
    // `extent` bytes. Without `execute` no page can run code.
    void map(Memory& memory, Va base, Va extent, bool execute) const;

private:
    struct Part { std::uint32_t rva, offset, bytes, extent; unsigned rights; };
    std::vector<std::uint8_t> file_;
    std::vector<Part> parts_;
    std::array<std::uint8_t,64> information_{};
    Va size_{}, base_{};
    std::uint32_t relocations_{}, relocation_bytes_{};
    bool stripped_{};
};

} // namespace transmute::win64
