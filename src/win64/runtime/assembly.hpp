#pragma once

#include "win64/loader/pe.hpp"

#include <map>

namespace transmute::win64 {

class Files;

namespace assembly {

// Only exact file entries from matched private assemblies, keyed by folded
// DLL basename. Values are relative to the pinned application directory.
using Redirects = std::map<std::u16string, std::u16string>;

Redirects discover(Files& application, const Memory& memory, Va base, PeDirectory resources);

// True when the image's RT_MANIFEST asks for requireAdministrator or
// highestAvailable in trustInfo/security/requestedPrivileges.
bool requests_elevation(const Memory& memory, Va base, PeDirectory resources);

} // namespace assembly
} // namespace transmute::win64
