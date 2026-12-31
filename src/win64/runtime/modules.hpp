#pragma once

#include "win64/memory.hpp"

#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>

namespace transmute::win64 {

// What the loader keeps about a loaded module beside its table entry. A
// module without a record has the defaults. The loader lock guards the
// records, and a module's record goes away with the module, so an image that
// loads again at the same address starts afresh.
struct ModuleRecord {
    bool thread_library_calls_disabled{}; // DisableThreadLibraryCalls
};
using ModuleRecords = std::map<Va,ModuleRecord>;

inline ModuleRecords& module_records(std::mutex& guard, std::map<std::string,std::shared_ptr<void>,std::less<>>& states) {
    std::lock_guard lock(guard);
    auto& slot = states["loader.modules"];
    if (!slot) slot = std::make_shared<ModuleRecords>();
    return *std::static_pointer_cast<ModuleRecords>(slot);
}

} // namespace transmute::win64
