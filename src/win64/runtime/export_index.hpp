#pragma once

#include <mutex>
#include <span>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace transmute::win64 {

// Service declarations and their strings have static storage. Index runs of
// the same DLL once, then hash only the exports of DLLs the guest uses.
// The directory is immutable after construction. Concurrent GetProcAddress
// calls can initialize different DLLs without a loader or dispatch lock.
template<class Entry> class ExportIndex {
    using Name = std::string_view;
    using List = std::span<const Entry>;
    using Names = std::unordered_map<Name,const Entry*>;
    struct Library {
        std::vector<List> runs;
        mutable std::once_flag once;
        mutable Names names;
    };
    std::unordered_map<Name,Library> libraries_;

public:
    explicit ExportIndex(std::span<const List> lists) {
        for (auto list : lists) {
            while (!list.empty()) {
                const auto dll = list.front().library;
                std::size_t count = 1;
                while (count < list.size() && list[count].library == dll) ++count;
                libraries_[dll].runs.push_back(list.first(count));
                list = list.subspan(count);
            }
        }
    }

    template<class Check> const Entry* find(Name dll, Name name, Check check) const {
        const auto it = libraries_.find(dll);
        if (it == libraries_.end()) return nullptr;
        const auto& library = it->second;
        std::call_once(library.once,[&] {
            std::size_t size = 0;
            for (auto run : library.runs) size += run.size();
            Names names;
            names.reserve(size);
            for (auto run : library.runs)
                for (const auto& entry : run)
                    check(entry,names.emplace(entry.name,&entry).second);
            library.names = std::move(names);
        });
        const auto found = library.names.find(name);
        return found == library.names.end() ? nullptr : found->second;
    }
};

} // namespace transmute::win64
