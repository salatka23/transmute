#pragma once

#include "win64/runtime/files.hpp"

#include <atomic>

namespace transmute::win64 {

class Call;
class FileApi;

struct FileCopy {
    enum Decision : unsigned { proceed, cancel, stop, quiet };
    using Progress = std::function<Decision(const std::shared_ptr<File>& source,
                                            const std::shared_ptr<File>& destination,
                                            std::uint64_t total, std::uint64_t done, bool first)>;
    std::u16string_view from,to;
    unsigned flags;
    Progress progress{};
    std::function<bool()> cancelled{};
};

void copy_file(Files& files,FileApi& handles,Call& call,bool extended,bool wide,
               const std::atomic<bool>& stopping);

} // namespace transmute::win64
