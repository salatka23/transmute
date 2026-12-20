#pragma once

#include "win64/runtime/files.hpp"

#include <map>
#include <memory>

namespace transmute::win64::darwin {

// One blocking queue per guest process. Notification identities are generations,
// never host descriptor values or pointers into the runtime.
class DirectoryQueue {
public:
    DirectoryQueue();
    ~DirectoryQueue();
    DirectoryQueue(const DirectoryQueue&) = delete;
    DirectoryQueue& operator=(const DirectoryQueue&) = delete;
    std::vector<std::uint64_t> wait();
    void interrupt() noexcept;

private:
    friend class DirectoryObserver;
    int queue_;
    unsigned descriptors_{};
};

class DirectoryObserver {
public:
    struct Entry : FileInfo {
        std::uint64_t parent{};
        unsigned mode{}, owner{}, group{};
    };
    using Snapshot = std::map<std::uint64_t,Entry>;
    DirectoryObserver(DirectoryQueue& queue, Files& files, std::shared_ptr<File> directory,
                      std::uint64_t generation, bool subtree, bool metadata);
    ~DirectoryObserver();
    Snapshot snapshot();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace transmute::win64::darwin
