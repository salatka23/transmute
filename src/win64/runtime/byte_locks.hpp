#pragma once

#include <atomic>
#include <cstdint>
#include <memory>

namespace transmute::win64 {

// One lock owner per open file description, shared by operations on that handle.
// The domain is pinned to the guest prefix, independent of any process cwd.
class ByteLocks {
public:
    struct Domain;
    static std::shared_ptr<Domain> domain(int directory);
    ByteLocks(std::shared_ptr<Domain>, std::uint64_t inode);
    ~ByteLocks();

    void acquire(std::uint64_t offset, std::uint64_t length, bool exclusive, bool immediate, bool asynchronous,
                 const std::atomic<bool>& stopping);
    void release(std::uint64_t offset, std::uint64_t length);
    void check(std::uint64_t offset, std::uint64_t length, bool write);
    void close() noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace transmute::win64
