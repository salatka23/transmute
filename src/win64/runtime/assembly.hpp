#pragma once

#include "win64/loader/pe.hpp"

#include <map>

namespace transmute::win64 {

class Files;

namespace assembly {

// Only exact file entries from matched private assemblies, keyed by folded
// DLL basename. Values are relative to the pinned application directory.
using Redirects = std::map<std::u16string, std::u16string>;

// Read the executable manifest once. Even without a pinned application
// directory it can request requireAdministrator or highestAvailable.
Redirects discover(Files* application, const Memory& memory, Va base, PeDirectory resources, bool& elevated);

} // namespace assembly
} // namespace transmute::win64
