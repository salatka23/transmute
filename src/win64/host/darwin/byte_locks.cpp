#include "win64/runtime/byte_locks.hpp"
#include "win64/runtime/files.hpp"
#include "win64/host/darwin/state_file.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstring>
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

inline void cpu_relax() noexcept {
#if defined(__aarch64__)
    __builtin_arm_isb(15);
#elif defined(__x86_64__) || defined(_M_X64)
    __builtin_ia32_pause();
#endif
}

template<std::size_t StripeCount = 8>
class StripedRWLock {
    static_assert((StripeCount & (StripeCount - 1)) == 0);
    struct alignas(128) Stripe { std::atomic<std::uint32_t> readers{0}; };
    std::array<Stripe, StripeCount> stripes_{};
    alignas(128) std::atomic<bool> writer_active_{false};
    std::atomic<bool> writer_waiting_{false};
    std::mutex writer_mutex_;
    std::mutex wait_mutex_;
    std::condition_variable reader_cv_;
    std::condition_variable drain_cv_;

    static std::size_t own_stripe() noexcept {
        static std::atomic<std::size_t> next{0};
        thread_local const std::size_t slot = next.fetch_add(1, std::memory_order_relaxed) & (StripeCount - 1);
        return slot;
    }
    [[gnu::noinline]] void wait_for_writer() {
        std::unique_lock lk(wait_mutex_);
        reader_cv_.wait(lk, [&] { return !writer_active_.load(std::memory_order_acquire); });
    }
    [[gnu::noinline]] void wake_writer() {
        std::lock_guard lk(wait_mutex_);
        drain_cv_.notify_one();
    }

public:
    std::size_t lock_shared() {
        const auto idx = own_stripe();
        auto& s = stripes_[idx];
        for (;;) {
            if (writer_active_.load(std::memory_order_acquire)) { wait_for_writer(); continue; }
            s.readers.fetch_add(1, std::memory_order_seq_cst);
            if (!writer_active_.load(std::memory_order_seq_cst)) return idx;
            if (s.readers.fetch_sub(1, std::memory_order_seq_cst) == 1 &&
                writer_waiting_.load(std::memory_order_seq_cst)) wake_writer();
            wait_for_writer();
        }
    }
    void unlock_shared(std::size_t idx) {
        if (stripes_[idx].readers.fetch_sub(1, std::memory_order_seq_cst) == 1 &&
            writer_waiting_.load(std::memory_order_seq_cst)) wake_writer();
    }
    void lock() {
        writer_mutex_.lock();
        writer_active_.store(true, std::memory_order_seq_cst);
        for (auto& s : stripes_) {
            if (s.readers.load(std::memory_order_seq_cst) == 0) continue;
            for (unsigned spin = 0; spin < 200; ++spin) {
                if (s.readers.load(std::memory_order_acquire) == 0) break;
                cpu_relax();
            }
            if (s.readers.load(std::memory_order_acquire) != 0) {
                std::unique_lock lk(wait_mutex_);
                writer_waiting_.store(true, std::memory_order_seq_cst);
                drain_cv_.wait(lk, [&] { return s.readers.load(std::memory_order_seq_cst) == 0; });
                writer_waiting_.store(false, std::memory_order_relaxed);
            }
        }
    }
    void unlock() {
        {
            std::lock_guard lk(wait_mutex_);
            writer_active_.store(false, std::memory_order_release);
        }
        reader_cv_.notify_all();
        writer_mutex_.unlock();
    }
    struct ReadGuard {
        StripedRWLock& lock;
        std::size_t stripe;
        bool held{true};
        explicit ReadGuard(StripedRWLock& l) : lock(l), stripe(l.lock_shared()) {}
        ~ReadGuard() { if (held) lock.unlock_shared(stripe); }
        void unlock() { if (held) { held = false; lock.unlock_shared(stripe); } }
        ReadGuard(const ReadGuard&) = delete;
        ReadGuard& operator=(const ReadGuard&) = delete;
    };
    struct WriteGuard {
        StripedRWLock& lock;
        bool held{true};
        explicit WriteGuard(StripedRWLock& l) : lock(l) { lock.lock(); }
        ~WriteGuard() { if (held) lock.unlock(); }
        void unlock() { if (held) { held = false; lock.unlock(); } }
        WriteGuard(const WriteGuard&) = delete;
        WriteGuard& operator=(const WriteGuard&) = delete;
    };
};

void format_lock_name(char (&buf)[36], Offset inode) noexcept {
    static constexpr char prefix[] = "byte-lock-";
    constexpr std::size_t prefix_len = sizeof(prefix) - 1;
    std::memcpy(buf, prefix, prefix_len);
    char digits[24];
    std::size_t n = 0;
    Offset v = inode;
    do {
        digits[n++] = static_cast<char>('0' + (v % 10));
        v /= 10;
    } while (v);
    for (std::size_t i = 0; i < n; ++i) buf[prefix_len + i] = digits[n - 1 - i];
    buf[prefix_len + n] = '\0';
}

} // namespace

// Darwin enforces the open mode of an OFD lock. Windows permits an exclusive
// lock even on a read-only handle. Use empty, owner-only per-inode proxies so
// that the data descriptor is never opened with broader access for locking.
struct ByteLocks::Domain {
    static constexpr std::size_t lock_shards = 16;
    int root;
    std::atomic<int> directory{-1};
    dev_t device;
    std::mutex guard;
    std::array<StripedRWLock<8>, lock_shards> rwlocks;

    explicit Domain(int prefix) {
        struct stat st{};
        if (fstat(prefix, &st)) fail("lock domain identity");
        device = st.st_dev;
        root = fcntl(prefix, F_DUPFD_CLOEXEC, 0);
        if (root < 0) fail("pin lock domain");
    }

    ~Domain() {
        const int dir = directory.load(std::memory_order_relaxed);
        if (dir >= 0) ::close(dir);
        ::close(root);
    }

    StripedRWLock<8>& lock_for(Offset inode) noexcept {
        return rwlocks[static_cast<std::size_t>((inode * 0x9e3779b97f4a7c15ULL) >> 60)];
    }

    int ensure_directory(bool create) {
        int dir = directory.load(std::memory_order_acquire);
        if (dir >= 0) return dir;
        constexpr auto safe = O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK;
        std::lock_guard lock(guard);
        dir = directory.load(std::memory_order_relaxed);
        if (dir >= 0) return dir;
        if (create && mkdirat(root, ".transmute", 0700) && errno != EEXIST) fail("create lock directory");
        dir = openat(root, ".transmute", safe | O_DIRECTORY);
        if (dir < 0) {
            if (!create && errno == ENOENT) return -1;
            fail("open lock directory");
        }
        struct stat st{};
        if (fstat(dir, &st) || st.st_dev != device || st.st_uid != geteuid()) {
            ::close(dir);
            throw FileError(5, "invalid lock directory");
        }
        directory.store(dir, std::memory_order_release);
        return dir;
    }

    int open(const char* name, bool create) {
        const int dir = ensure_directory(create);
        if (dir < 0) return -1;
        // Run open_state_file + fstat outside Domain::guard so concurrent I/O
        // across different files never serializes on one domain mutex.
        const int fd = darwin::open_state_file(dir, name, create);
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
    struct Cuts {
        std::array<Offset, 32> inline_buf{};
        std::vector<Offset> heap_buf;
        std::size_t count{0};

        void push(Offset v) {
            if (heap_buf.empty() && count < inline_buf.size()) {
                inline_buf[count++] = v;
                return;
            }
            if (heap_buf.empty()) heap_buf.assign(inline_buf.begin(), inline_buf.begin() + count);
            heap_buf.push_back(v);
            count = heap_buf.size();
        }
        Offset* data() noexcept { return heap_buf.empty() ? inline_buf.data() : heap_buf.data(); }
        const Offset* data() const noexcept { return heap_buf.empty() ? inline_buf.data() : heap_buf.data(); }
        std::size_t size() const noexcept { return count; }
        Offset operator[](std::size_t i) const noexcept { return data()[i]; }
        void finish() {
            auto* b = data();
            auto* e = b + count;
            std::sort(b, e);
            count = static_cast<std::size_t>(std::unique(b, e) - b);
            if (!heap_buf.empty()) heap_buf.resize(count);
        }
    };

    std::shared_ptr<Domain> domain;
    Offset inode;
    char name[36]{};
    int fd{-1};
    bool closed{};
    std::atomic<bool> closed_atomic{false};
    std::atomic<std::uint64_t> epoch{0};
    std::atomic<std::uint32_t> waiters{0};
    std::mutex wait_mutex;
    std::condition_variable changed;
    std::vector<Range> records;

    Impl(std::shared_ptr<Domain> owner, Offset inode_value)
        : domain(std::move(owner)), inode(inode_value) {
        format_lock_name(name, inode_value);
    }

    StripedRWLock<8>& rwlock() noexcept { return domain->lock_for(inode); }

    // OFD locks coalesce adjacent records. Keep the original Windows extents
    // and apply only changes to the strongest native lock covering each piece.
    Cuts boundaries(const Range& range) const {
        Cuts cuts;
        cuts.push(range.begin);
        cuts.push(range.end);
        for (const auto& r : records) {
            if (range.begin < r.begin && r.begin < range.end) cuts.push(r.begin);
            if (range.begin < r.end && r.end < range.end) cuts.push(r.end);
        }
        cuts.finish();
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
    for (;;) {
        std::uint64_t seen = 0;
        {
            StripedRWLock<8>::WriteGuard lock(p.rwlock());
            if (p.closed || stopping.load(std::memory_order_acquire)) throw FileError(995, "lock owner closed");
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
            seen = p.epoch.load(std::memory_order_acquire);
        }
        // Release the shard write lock before sleeping so unrelated files and
        // readers never block during the 2 ms inter-process retry window.
        struct WaiterScope {
            std::atomic<std::uint32_t>& count;
            explicit WaiterScope(std::atomic<std::uint32_t>& c) : count(c) {
                count.fetch_add(1, std::memory_order_seq_cst);
            }
            ~WaiterScope() { count.fetch_sub(1, std::memory_order_release); }
        } waiting(p.waiters);
        std::unique_lock wlock(p.wait_mutex);
        p.changed.wait_for(wlock, std::chrono::milliseconds(2), [&] {
            return p.epoch.load(std::memory_order_acquire) != seen ||
                   p.closed_atomic.load(std::memory_order_acquire) ||
                   stopping.load(std::memory_order_acquire);
        });
    }
}

void ByteLocks::release(Offset offset, Offset length) {
    const auto range = range_of(offset, length);
    auto& p = *impl_;
    {
        StripedRWLock<8>::WriteGuard lock(p.rwlock());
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
        p.epoch.fetch_add(1, std::memory_order_seq_cst);
    }
    if (p.waiters.load(std::memory_order_seq_cst)) {
        std::lock_guard wlock(p.wait_mutex);
        p.changed.notify_all();
    }
}

void ByteLocks::check(Offset offset, Offset length, bool write) {
    if (!length) return;
    const auto range = range_of(offset, length);
    auto& p = *impl_;
    StripedRWLock<8>::ReadGuard lock(p.rwlock());
    if (p.closed) throw FileError(995, "lock owner closed");
    if (p.fd >= 0) {
        if (write) for (const auto& r : p.records) {
            if (!r.exclusive && range.overlaps(r)) throw FileError(33, "shared lock denies write");
        }
        if (!native(p.fd, write ? F_WRLCK : F_RDLCK, range.begin, range.end, true))
            throw FileError(33, "file I/O lock conflict");
        return;
    }
    // Common unlocked path: probe under striped shared lock using pre-formatted
    // inline name so concurrent I/O scales linearly across cores.
    const int probed = p.domain->open(p.name, false);
    if (probed < 0) return;
    lock.unlock();
    StripedRWLock<8>::WriteGuard ulock(p.rwlock());
    if (p.closed) {
        ::close(probed);
        throw FileError(995, "lock owner closed");
    }
    if (p.fd < 0) p.fd = probed;
    else ::close(probed);
    if (write) for (const auto& r : p.records) {
        if (!r.exclusive && range.overlaps(r)) throw FileError(33, "shared lock denies write");
    }
    if (!native(p.fd, write ? F_WRLCK : F_RDLCK, range.begin, range.end, true))
        throw FileError(33, "file I/O lock conflict");
}

void ByteLocks::close() noexcept {
    auto& p = *impl_;
    {
        StripedRWLock<8>::WriteGuard lock(p.rwlock());
        if (p.fd >= 0) ::close(std::exchange(p.fd, -1));
        p.closed = true;
        p.closed_atomic.store(true, std::memory_order_release);
        p.epoch.fetch_add(1, std::memory_order_seq_cst);
    }
    if (p.waiters.load(std::memory_order_seq_cst)) {
        std::lock_guard wlock(p.wait_mutex);
        p.changed.notify_all();
    }
}

} // namespace transmute::win64
