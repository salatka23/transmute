#pragma once

#include "win64/runtime/nt_file.hpp"

namespace transmute::win64 {

bool nt_open_service(std::string_view name);

struct NtObjectName {
    Va root;
    std::u16string path;
    bool inherit;
};
struct NtObjectError { std::uint32_t code; };

// Capture the counted guest structures before interpreting the target
// namespace. Disk names and local named pipes share these ABI checks.
NtObjectName nt_object_name(const Memory& memory, Va address);

// The caller holds the FileApi handle-table lock across resolution, open and
// publication. Failures are NTSTATUS values and leave the Win32 TEB alone.
Va nt_open_call(Files& files, std::string_view name, Call& call, std::uint32_t access,
                const std::function<const File&(Va)>& root,
                const std::function<Va(OpenFile)>& add,
                const std::function<void(Va)>& discard);

} // namespace transmute::win64
