#pragma once

#include "win64/memory.hpp"

#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace transmute::win64 {

class Call;

// Enumerators keep copies. A subsequent FreeLibrary or HeapDestroy must not
// change any field in an already returned snapshot.
struct GuestModule {
    Va base, entry;
    std::uint32_t size;
    std::u16string path;
};

class Toolhelp {
public:
    struct Process { unsigned id, parent, threads; std::u16string name; };
    struct Thread { unsigned id, owner; int priority; };
    struct Catalog {
        unsigned pid{};
        std::vector<Process> processes;
        std::vector<Thread> threads;
        std::vector<GuestModule> modules;
        std::vector<Va> heaps;
    };
    Toolhelp();
    ~Toolhelp();
    static bool supports(std::string_view name);
    Va create(Call& call, Catalog catalog);
    std::optional<Va> dispatch(std::string_view name, Call& call);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace transmute::win64
