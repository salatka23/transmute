#pragma once

#include "win64/memory.hpp"

#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace transmute::win64 {

class Call;
class Gui;
class VirtualMemory;

// Private to one emulated process. No NSPasteboard or host data is used.
class Clipboard {
public:
    Clipboard(VirtualMemory& vm, Gui& gui) : vm_(vm), gui_(gui) {}
    static bool supports(std::string_view name);
    std::optional<Va> dispatch(std::string_view name, Call& call, Va thread);

private:
    VirtualMemory& vm_;
    Gui& gui_;
    std::mutex mutex_;
    std::vector<std::u16string> formats_;
    std::map<std::u16string,unsigned> names_;
    std::vector<std::pair<unsigned,Va>> contents_;
    std::set<Va> listeners_;
    Va thread_{}, window_{}, owner_{}, viewer_{};
    unsigned serial_{1};
    bool dirty_{};
};

} // namespace transmute::win64
