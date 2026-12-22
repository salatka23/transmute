#include "win64/runtime/byte_locks.hpp"
#include "win64/runtime/files.hpp"
#include "win64/host/darwin/state_file.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <utility>
#include <vector>

namespace transmute::win64 {
namespace {

using Offset = std::uint64_t;
struct Range {
    Offset begin, end;
    bool exclusive;
    // A lock of no bytes stands before the byte at its offset, so it only
    // meets ranges that hold bytes on both sides of that place.
    bool overlaps(const Range& other) const {
        return begin < other.end && other.begin < end;
    }
};

Range range_of(Offset begin, Offset size, bool exclusive = false) {
    // The end of a range up to the last of all bytes is not representable, so
    // that byte, far beyond the end of any file, counts as the one before it.
    if (size && size - 1 > UINT64_MAX - begin) throw FileError(307, "lock range wraps around");
    if (size) begin = std::min(begin, UINT64_MAX - 1);
    return {begin, size > UINT64_MAX - begin ? UINT64_MAX : begin + size, exclusive};
}

[[noreturn]] void fail(const char* operation) {
    switch (errno) {
    case ENOLCK: throw FileError(167, operation);
    case EMFILE: case ENFILE: throw FileError(4, operation);
    case ENOTSUP: case EINVAL: throw FileError(50, operation);
    default: throw FileError(5, operation);
    }
}

bool native(int fd, short type, Offset first, Offset end, bool query = false) {
    // Darwin's offsets are signed. All ranges beyond them share one byte, and
    // a length of zero, which would mean every byte from there, never occurs.
    if (first == end) return true;
    end = std::min<Offset>(end, INT64_MAX);
    first = std::min<Offset>(first, end - 1);
#if defined(F_OFD_GETLK) && defined(F_OFD_SETLK)
    struct flock lock{};
    lock.l_type = type;
    lock.l_whence = SEEK_SET;
    lock.l_start = static_cast<off_t>(first);
    lock.l_len = static_cast<off_t>(end - first);
    while (fcntl(fd, query ? F_OFD_GETLK : F_OFD_SETLK, &lock) < 0) {
        if (errno == EINTR) continue;
        if (!query && type != F_UNLCK && (errno == EAGAIN || errno == EACCES)) return false;
        fail("OFD byte lock");
    }
    return !query || lock.l_type == F_UNLCK;
#else
    (void)fd; (void)type; (void)first; (void)end; (void)query;
    throw FileError(50, "OFD byte locks unavailable");
#endif
}

} // namespace

// Darwin enforces the open mode of an OFD lock. Windows permits an exclusive
// lock even on a read-only handle. Use empty, owner-only per-inode proxies so
// that the data descriptor is never opened with broader access for locking.
struct ByteLocks::Domain {
    int root, directory{-1};
    dev_t device;
    std::mutex guard;

    explicit Domain(int prefix) {
        struct stat st{};
        if (fstat(prefix, &st)) fail("lock domain identity");
        device = st.st_dev;
        root = fcntl(prefix, F_DUPFD_CLOEXEC, 0);
        if (root < 0) fail("pin lock domain");
    }

    ~Domain() {
        if (directory >= 0) ::close(directory);
        ::close(root);
    }

    int open(const std::string& name, bool create) {
        constexpr auto safe = O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK;
        std::lock_guard lock(guard);
        if (directory < 0) {
            if (create && mkdirat(root, ".transmute", 0700) && errno != EEXIST) fail("create lock directory");
            int dir = openat(root, ".transmute", safe | O_DIRECTORY);
            if (dir < 0) {
                if (!create && errno == ENOENT) return -1;
                fail("open lock directory");
            }
            struct stat st{};
            if (fstat(dir, &st) || st.st_dev != device || st.st_uid != geteuid()) {
                ::close(dir);
                throw FileError(5, "invalid lock directory");
            }
            directory = dir;
        }
        const int fd = darwin::open_state_file(directory,name.c_str(),create);
        if (fd < 0) {
            if (!create && errno == ENOENT) return -1;
            fail("open lock proxy");
        }
        struct stat st{};
        if (fstat(fd, &st) || st.st_dev != device || st.st_uid != geteuid() || st.st_nlink != 1 ||
            !S_ISREG(st.st_mode) || st.st_size || (st.st_mode & 0077)) {
            ::close(fd);
            throw FileError(5, "unsafe lock proxy");
        }
        return fd;
    }
};

std::shared_ptr<ByteLocks::Domain> ByteLocks::domain(int directory) { return std::make_shared<Domain>(directory); }

struct ByteLocks::Impl {
    std::shared_ptr<Domain> domain;
    std::string name;
    int fd{-1};
    bool closed{};
    std::mutex guard;
    std::condition_variable changed;
    std::vector<Range> records;

    Impl(std::shared_ptr<Domain> owner, Offset inode)
        : domain(std::move(owner)), name("byte-lock-" + std::to_string(inode)) {}

    // OFD locks coalesce adjacent records. Keep the original Windows extents
    // and apply only changes to the strongest native lock covering each piece.
    std::vector<Offset> boundaries(const Range& range) const {
        std::vector<Offset> cuts{range.begin, range.end};
        for (const auto& r : records) {
            if (range.begin < r.begin && r.begin < range.end) cuts.push_back(r.begin);
            if (range.begin < r.end && r.end < range.end) cuts.push_back(r.end);
        }
        std::sort(cuts.begin(), cuts.end());
        cuts.erase(std::unique(cuts.begin(), cuts.end()), cuts.end());
        return cuts;
    }

    short strongest(Offset at, const Range* skip = nullptr) const {
        short mode = F_UNLCK;
        for (const auto& r : records) {
            if (&r == skip || at < r.begin || at >= r.end) continue;
            if (r.exclusive) return F_WRLCK;
            mode = F_RDLCK;
        }
        return mode;
    }

    bool try_lock(const Range& range) {
        bool overlap = false;
        for (const auto& r : records) {
            if (!range.overlaps(r)) continue;
            if (range.exclusive) return false;
            overlap = true;
        }
        if (!overlap) return native(fd, range.exclusive ? F_WRLCK : F_RDLCK, range.begin, range.end);
        const auto cuts = boundaries(range);
        std::size_t n = 1;
        auto rollback = [&] {
            for (std::size_t i = 1; i < n; ++i)
                if (strongest(cuts[i-1]) == F_UNLCK) native(fd, F_UNLCK, cuts[i-1], cuts[i]);
        };
        try {
            for (; n < cuts.size(); ++n) {
                if (strongest(cuts[n-1]) != F_UNLCK) continue;
                if (!native(fd, F_RDLCK, cuts[n-1], cuts[n])) break;
            }
        } catch (...) {
            rollback();
            throw;
        }
        if (n == cuts.size()) return true;
        rollback();
        return false;
    }
};

ByteLocks::ByteLocks(std::shared_ptr<Domain> owner, Offset inode)
    : impl_(std::make_unique<Impl>(std::move(owner), inode)) {}
ByteLocks::~ByteLocks() { close(); }

void ByteLocks::acquire(Offset offset, Offset length, bool exclusive, bool immediate, bool asynchronous,
                        const std::atomic<bool>& stopping) {
    const auto range = range_of(offset, length, exclusive);
    auto& p = *impl_;
    std::unique_lock lock(p.guard);
    for (;;) {
        if (p.closed || stopping.load()) throw FileError(995, "lock owner closed");
        if (p.fd < 0) p.fd = p.domain->open(p.name, true);
        // Reserve storage before changing the kernel lock. A failed
        // allocation must leave no untracked native range behind.
        if (p.records.size() == p.records.capacity())
            p.records.reserve(std::max<std::size_t>(4, p.records.size() * 2));
        if (p.try_lock(range)) {
            p.records.push_back(range);
            return;
        }
        if (immediate) throw FileError(33, "file lock conflict");
        if (asynchronous) throw FileError(50, "asynchronous lock waits unsupported");
        // Another process may release the conflicting lock. Never block in
        // SETLKW, where a simultaneous CloseHandle cannot cancel this call.
        p.changed.wait_for(lock, std::chrono::milliseconds(2));
    }
}

void ByteLocks::release(Offset offset, Offset length) {
    const auto range = range_of(offset, length);
    auto& p = *impl_;
    std::lock_guard lock(p.guard);
    if (p.closed) throw FileError(995, "lock owner closed");
    // Only a shared lock may overlap an existing exclusive one. Thus the
    // first matching extent releases the exclusive lock first, if present.
    auto it = std::find_if(p.records.begin(), p.records.end(), [&](const Range& r) {
        return r.begin == range.begin && r.end == range.end;
    });
    if (it == p.records.end()) throw FileError(158, "no matching lock extent");
    const auto cuts = p.boundaries(range);
    for (std::size_t i = 1; i < cuts.size(); ++i) {
        const auto type = p.strongest(cuts[i-1], &*it);
        if (type != p.strongest(cuts[i-1]) && !native(p.fd, type, cuts[i-1], cuts[i]))
            throw FileError(33, "lock downgrade conflict");
    }
    p.records.erase(it);
    p.changed.notify_all();
}

void ByteLocks::check(Offset offset, Offset length, bool write) {
    if (!length) return;
    const auto range = range_of(offset, length);
    auto& p = *impl_;
    std::lock_guard lock(p.guard);
    if (p.closed) throw FileError(995, "lock owner closed");
    if (p.fd < 0) p.fd = p.domain->open(p.name, false);
    if (p.fd < 0) return;
    if (write) for (const auto& r : p.records) {
        if (!r.exclusive && range.overlaps(r)) throw FileError(33, "shared lock denies write");
    }
    if (!native(p.fd, write ? F_WRLCK : F_RDLCK, range.begin, range.end, true))
        throw FileError(33, "file I/O lock conflict");
}

void ByteLocks::close() noexcept {
    auto& p = *impl_;
    std::lock_guard lock(p.guard);
    if (p.fd >= 0) ::close(std::exchange(p.fd, -1));
    p.closed = true;
    p.changed.notify_all();
}

} // namespace transmute::win64
