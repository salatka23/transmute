#pragma once

#include "win64/abi/call.hpp"
#include "win64/runtime/files.hpp"

namespace transmute::win64::stream_files {

// Keep filename acquisition at the guest ABI. No host paths are accepted
// by the imaging backend or retained in any Win64 stream record.
inline std::u16string name(Call& c,Va address,bool narrow=false) {
    if (!address) throw FileError(87,"null stream name");
    try { return narrow ? utf16(c.narrow(address)) : c.wide(address); }
    catch (const MemoryFault&) { throw; }
    catch (const FileError&) { throw; }
    catch (const std::runtime_error&) { throw FileError(206,"unterminated stream name"); }
}

constexpr unsigned read=0x80000000u,write=0x40000000u;
inline bool valid_access(unsigned value) { return value && !(value&~(read|write)); }

} // namespace transmute::win64::stream_files
