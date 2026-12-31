#include "win64/runtime/files.hpp"
#include "win64/runtime/byte_locks.hpp"
#include "win64/runtime/file_copy.hpp"
#include "win64/host/darwin/state_file.hpp"

#include "win64/runtime/core_foundation.hpp"
#include <dirent.h>
#include <fcntl.h>
#include <sys/attr.h>
#include <sys/event.h>
#include <sys/file.h>
#include <cstdlib>
#include <sys/stat.h>
#include <sys/stdio.h>
#include <sys/statvfs.h>
#include <sys/xattr.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <climits>
#include <mutex>
#include <optional>
#include <type_traits>
#include <utility>

namespace transmute::win64 {
namespace {

constexpr unsigned read_share = 1, write_share = 2, delete_share = 4;
constexpr unsigned readonly = 1, hidden = 2, system_file = 4, directory = 0x10, archive = 0x20, normal = 0x80;
constexpr unsigned stored_attributes = readonly | hidden | system_file | archive | 0x100 | 0x1000 | 0x2000;
constexpr unsigned create_new = 1, create_always = 2, existing = 3, open_always = 4, truncate_existing = 5;
constexpr unsigned backup_semantics = 0x02000000, delete_on_close = 0x04000000;
constexpr int safe_open = O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK;
constexpr char attributes_key[] = "org.transmute.win32.attributes";
constexpr std::int64_t epoch_seconds = 11644473600;
constexpr std::uint64_t ticks_per_second = 10000000;

[[noreturn]] void fail(const char* operation, int err = errno) {
    unsigned code;
    switch (err) {
    case ENOENT: code = 2; break;
    case ENOTDIR: code = 3; break;
    case EMFILE: case ENFILE: code = 4; break;
    case EPERM: case EACCES: case ELOOP: case EISDIR: case EROFS: code = 5; break;
    case EBADF: code = 6; break;
    case ENOMEM: code = 8; break;
    case EXDEV: code = 17; break;
    case EBUSY: code = 32; break;
    case EEXIST: code = 183; break;
    case EINVAL: case EOVERFLOW: code = 87; break;
    case ENOSPC: case EDQUOT: code = 112; break;
    case ENOTEMPTY: code = 145; break;
    case ENAMETOOLONG: code = 206; break;
    default: code = 31; break;
    }
    throw FileError(code, operation);
}

// Cooperating runners hold a shared advisory lock for each disk section.
// Shrinking a live mmap would otherwise let a guest provoke a host SIGBUS.
void resize_file(int fd, off_t length) {
    while (flock(fd, LOCK_EX | LOCK_NB)) {
        if (errno == EWOULDBLOCK) throw FileError(1224, "file has active mapped views");
        if (errno != EINTR) fail("lock file for resize");
    }
    const auto rc = ftruncate(fd, length);
    const auto error = errno;
    if (flock(fd, LOCK_UN)) fail("unlock file after resize");
    if (rc) fail("set file size", error);
}

void allocate_file(int fd,std::int64_t length) {
    struct stat st{};
    if (fstat(fd,&st)) fail("file allocation size");
    if (length<st.st_size) return resize_file(fd,length);
    const auto current=st.st_blocks*512;
    if (length<=current) return;
    fstore_t request{};
    request.fst_flags=F_ALLOCATEALL;
    request.fst_posmode=F_PEOFPOSMODE;
    request.fst_length=length-current;
    if (fcntl(fd,F_PREALLOCATE,&request)<0) fail("reserve allocation");
}

class Descriptor {
public:
    explicit Descriptor(int fd) : fd_(fd) {}
    Descriptor(Descriptor&& other) noexcept : fd_(other.release()) {}
    Descriptor& operator=(Descriptor&& other) noexcept {
        std::swap(fd_, other.fd_);
        return *this;
    }
    ~Descriptor() { if (fd_ >= 0) close(fd_); }
    int get() const { return fd_; }
    int release() { return std::exchange(fd_, -1); }

private:
    int fd_;
};

struct stat details(int fd) {
    struct stat s{};
    if (fstat(fd, &s)) fail("fstat");
    return s;
}

bool safe_node(const struct stat& st, dev_t drive) {
    return st.st_dev == drive && (S_ISDIR(st.st_mode) || (S_ISREG(st.st_mode) && st.st_nlink == 1));
}

// Every guest-supplied component is opened relative to a pinned directory.
// Never use O_TRUNC before checking the opened object's type and identity.
Descriptor checked(int parent, const char* name, const struct stat& expected, int flags) {
    Descriptor fd(openat(parent, name, flags | safe_open));
    if (fd.get() < 0) fail("openat");
    const auto actual = details(fd.get());
    if (!safe_node(actual, expected.st_dev) || actual.st_ino != expected.st_ino)
        throw FileError(5, "file changed during lookup");
    return fd;
}

template<class Visit>
void enumerate(int fd, Visit visit) {
    // dup() would share the previous directory stream's seek offset.
    Descriptor copy(openat(fd, ".", safe_open | O_DIRECTORY));
    if (copy.get() < 0) fail("open directory");
    std::unique_ptr<DIR, decltype(&closedir)> dir(fdopendir(copy.get()), &closedir);
    if (!dir) fail("fdopendir");
    copy.release();
    for (;;) {
        errno = 0;
        auto* entry = readdir(dir.get());
        if (!entry) {
            if (errno) fail("readdir");
            break;
        }
        const std::string_view name(entry->d_name, entry->d_namlen);
        if (name != "." && name != "..") visit(entry->d_name);
    }
}

} // namespace

std::u16string fold_case(std::u16string_view name) {
    if (std::all_of(name.begin(), name.end(), [](auto c) { return c < 128; })) {
        std::u16string result(name);
        for (auto& ch : result) if (ch >= 'A' && ch <= 'Z') ch += 'a' - 'A';
        return result;
    }
    std::vector<UniChar> chars(name.begin(), name.end());
    using MutableString = std::unique_ptr<std::remove_pointer_t<CFMutableStringRef>, decltype(&CFRelease)>;
    MutableString value(CFStringCreateMutable(nullptr, 0), &CFRelease);
    if (!value) throw std::bad_alloc();
    CFStringAppendCharacters(value.get(), chars.data(), static_cast<CFIndex>(chars.size()));
    CFStringFold(value.get(), kCFCompareCaseInsensitive, nullptr);
    CFStringNormalize(value.get(), kCFStringNormalizationFormC);
    const auto length = CFStringGetLength(value.get());
    chars.resize(static_cast<std::size_t>(length));
    CFStringGetCharacters(value.get(), CFRangeMake(0, length), chars.data());
    return {chars.begin(), chars.end()};
}

namespace {

struct Leaf {
    std::string name;
    struct stat status{};
    bool exists{};
};

Leaf lookup(int fd, std::u16string_view requested, dev_t drive) {
    Leaf result{utf8(requested)};
    if (fstatat(fd, result.name.c_str(), &result.status, AT_SYMLINK_NOFOLLOW)) {
        if (errno != ENOENT) fail("lookup");
        // The native lookup already folded names on case-insensitive APFS.
        // Avoid scanning a growing directory for each file extracted there.
        if (fpathconf(fd, _PC_CASE_SENSITIVE) == 0) return result;
        const auto key = fold_case(requested);
        bool found = false;
        enumerate(fd, [&](const char* text) {
            if (fold_case(utf16(text)) != key) return;
            if (found) throw FileError(5, "ambiguous file name");
            result.name = text;
            found = true;
        });
        if (!found) return result;
        if (fstatat(fd, result.name.c_str(), &result.status, AT_SYMLINK_NOFOLLOW)) fail("lookup");
    }
    if (!safe_node(result.status, drive)) throw FileError(5, "unsafe file type or link");
    result.exists = true;
    return result;
}

std::uint64_t ticks(timespec time) {
    if (time.tv_sec < -epoch_seconds) return 0;
    const auto seconds = static_cast<std::uint64_t>(time.tv_sec) + epoch_seconds;
    const auto fraction = static_cast<std::uint64_t>(time.tv_nsec / 100);
    if (seconds > (UINT64_MAX - fraction) / ticks_per_second) return UINT64_MAX;
    return seconds * ticks_per_second + fraction;
}

timespec timestamp(std::uint64_t time) {
    if (time == 0 || time == UINT64_MAX) return {0, UTIME_OMIT};
    return {static_cast<std::int64_t>(time / ticks_per_second) - epoch_seconds,
            static_cast<long>(time % ticks_per_second * 100)};
}

// Darwin's change time is read-only. Keep an explicitly assigned guest
// ChangeTime with the guest attributes, valid until the data changes.
// The original four-byte attribute record remains the common case.
struct AttributeState {
    std::uint32_t value, version;
    std::uint64_t change, write;
};

unsigned attributes(int fd, const struct stat& st, std::uint64_t* change=nullptr) {
    AttributeState state{};
    auto n = fgetxattr(fd, attributes_key, &state, sizeof(state), 0, 0);
    const bool extended = n==sizeof(state) && state.version==1;
    if (change) *change = extended && state.write==ticks(st.st_mtimespec)
        ? state.change : ticks(st.st_ctimespec);
    unsigned value = state.value;
    if (n != sizeof(value) && !extended) value = S_ISDIR(st.st_mode) ? 0 : archive;
    value &= stored_attributes;
    if (S_ISDIR(st.st_mode)) value |= directory;
    if (!(st.st_mode & S_IWUSR)) value |= readonly;
    return value ? value : normal;
}

void save_attributes(int fd, unsigned attributes, std::uint64_t change=0) {
    AttributeState state{attributes & stored_attributes,1,change,0};
    if (change) state.write=ticks(details(fd).st_mtimespec);
    const auto size = change ? sizeof(state) : sizeof(state.value);
    if (fsetxattr(fd, attributes_key, &state, size, 0, 0)) fail("set file attributes");
}

FileInfo metadata(int fd, std::u16string name) {
    auto st = details(fd);
    std::uint64_t change;
    const auto flags = attributes(fd,st,&change);
    const auto size = S_ISDIR(st.st_mode) ? 0 : static_cast<std::uint64_t>(st.st_size);
    const auto allocated = S_ISDIR(st.st_mode) ? 0 : std::uint64_t(st.st_blocks)*512;
    return {std::move(name),flags,size,ticks(st.st_birthtimespec),ticks(st.st_atimespec),
            ticks(st.st_mtimespec),st.st_ino,change,allocated};
}

struct AccessMode {
    bool read, write, append, set_times;
    unsigned required;
    explicit AccessMode(unsigned access) {
        const bool all = access & 0x10000000;
        read = all || (access & (0x80000000u | 1));
        write = all || (access & (0x40000000u | 2));
        append = !write && (access & 4);
        set_times = all || (access & (0x40000000u | 0x100));
        required = (read || (access & (0x20000000u | 0x20)) ? read_share : 0) |
                   (write || append ? write_share : 0) |
                   (all || (access & 0x10000) ? delete_share : 0);
    }
};

// A duplicate handle keeps the original File alive. Separate opens in the
// same Files instance share this disposition until the last object closes.
struct Deletion {
    std::mutex mutex;
    std::atomic<bool> pending{};
    const void* owner{};
    bool posix{}, on_close{};
    std::function<void()> remove;

    void apply() noexcept {
        if (!remove) return;
        auto action=std::exchange(remove,{});
        // Never retry on a replacement path after another actor renamed
        // or unlinked an open file. Destructors cannot report late errors.
        try { action(); } catch (const std::exception&) {}
    }

    void closed(const void* token) noexcept {
        std::lock_guard lock(mutex);
        if (owner!=token) return;
        owner=nullptr;
        pending=true;
        if (posix) apply();
    }
    ~Deletion() { apply(); }
};

struct Share {
    dev_t dev;
    ino_t ino;
    unsigned required;
    unsigned allowed;
    std::shared_ptr<Deletion> deletion;
};

} // namespace

struct File::Impl {
    Descriptor fd;
    std::u16string name;
    AccessMode access;
    bool existed;
    bool list_directory{};
    bool unbuffered{};
    std::shared_ptr<Share> share;
    std::unique_ptr<ByteLocks> locks;
    mutable std::mutex mutex;

    Impl(Descriptor handle, std::u16string name, AccessMode access, bool existed, unsigned allowed)
        : fd(std::move(handle)), name(std::move(name)), access(access), existed(existed) {
        const auto st = details(fd.get());
        share = std::make_shared<Share>(Share{st.st_dev, st.st_ino, access.required, allowed,{}});
    }
    ~Impl() { if (share->deletion) share->deletion->closed(share.get()); }

    void check_io(bool write, bool positioned, std::uint64_t offset, std::uint64_t length) {
        if (!length) return;
        if (write && access.append) offset = static_cast<std::uint64_t>(details(fd.get()).st_size);
        else if (!positioned) {
            const auto at = lseek(fd.get(), 0, SEEK_CUR);
            if (at < 0) fail("get file position for lock check");
            offset = static_cast<std::uint64_t>(at);
        }
        if (unbuffered && (offset % FileSpace::sector_size || length % FileSpace::sector_size))
            throw FileError(87, "unaligned unbuffered disk transfer");
        locks->check(offset, length, write);
    }

    std::size_t read(void* data, std::size_t size, bool positioned, std::uint64_t offset) {
        if (!access.read) throw FileError(5, "read access denied");
        if (offset > INT64_MAX) throw FileError(87, "invalid read offset");
        check_io(false, positioned, offset, size);
        const auto n = std::min<std::size_t>(size, INT_MAX);
        ssize_t result;
        do {
            result = positioned ? pread(fd.get(), data, n, static_cast<off_t>(offset)) : ::read(fd.get(), data, n);
        } while (result == -1 && errno == EINTR);
        if (result < 0) fail("read");
        return static_cast<std::size_t>(result);
    }

    std::size_t write(const void* data, std::size_t size, bool positioned, std::uint64_t offset) {
        if (!access.write && !access.append) throw FileError(5, "write access denied");
        if (offset > INT64_MAX || size > INT64_MAX - offset) throw FileError(87, "invalid write offset");
        check_io(true, positioned, offset, size);
        std::size_t done = 0;
        while (done < size) {
            const auto* src = static_cast<const std::byte*>(data) + done;
            const auto n = std::min<std::size_t>(size - done, INT_MAX);
            auto count = positioned && !access.append ? pwrite(fd.get(), src, n, static_cast<off_t>(offset + done))
                                                       : ::write(fd.get(), src, n);
            if (count < 0 && errno == EINTR) continue;
            if (count < 0) fail("write");
            if (count == 0) throw FileError(112, "short write");
            done += static_cast<std::size_t>(count);
        }
        return done;
    }
};

File::File(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
File::~File() = default;
int File::descriptor() const noexcept { return impl_->fd.get(); }

ByteLocks& File::byte_locks() {
    if (!impl_->access.read && !impl_->access.write && !impl_->access.append)
        throw FileError(5, "file lock requires read or write access");
    return *impl_->locks;
}

void File::cancel_locks() noexcept { impl_->locks->close(); }

void File::check_io(bool write, bool positioned, std::uint64_t offset, std::uint64_t length) {
    std::lock_guard lock(impl_->mutex);
    impl_->check_io(write, positioned, offset, length);
}

std::size_t File::read(void* data, std::size_t size) {
    std::lock_guard lock(impl_->mutex);
    return impl_->read(data, size, false, 0);
}

std::size_t File::write(const void* data, std::size_t size) {
    std::lock_guard lock(impl_->mutex);
    return impl_->write(data, size, false, 0);
}

std::size_t File::read_at(void* data, std::size_t size, std::uint64_t offset) {
    std::lock_guard lock(impl_->mutex);
    return impl_->read(data, size, true, offset);
}

std::size_t File::write_at(const void* data, std::size_t size, std::uint64_t offset) {
    std::lock_guard lock(impl_->mutex);
    return impl_->write(data, size, true, offset);
}

std::uint64_t File::seek(std::int64_t distance, unsigned origin) {
    std::lock_guard lock(impl_->mutex);
    if (origin > 2) throw FileError(87, "seek origin");
    const int origins[]{SEEK_SET, SEEK_CUR, SEEK_END};
    const auto pos = lseek(impl_->fd.get(), distance, origins[origin]);
    if (pos == -1 && errno == EINVAL && distance < 0) throw FileError(131, "negative seek");
    if (pos == -1) fail("seek");
    return static_cast<std::uint64_t>(pos);
}

std::uint64_t File::size() const { return info().size; }
FileInfo File::info() const {
    std::lock_guard lock(impl_->mutex);
    auto info=metadata(impl_->fd.get(), impl_->name);
    info.delete_pending=impl_->share->deletion->pending.load();
    return info;
}
bool File::existed() const { return impl_->existed; }

void File::set_size(std::int64_t length) {
    std::lock_guard lock(impl_->mutex);
    if (!impl_->access.write) throw FileError(5, "truncate access denied");
    if (length < 0) throw FileError(87, "negative file size");
    resize_file(impl_->fd.get(), length);
}

void File::set_allocation(std::int64_t length) {
    std::lock_guard lock(impl_->mutex);
    if (!impl_->access.write) throw FileError(5,"allocation access denied");
    if (length<0) throw FileError(87,"negative allocation size");
    allocate_file(impl_->fd.get(),length);
}

void File::truncate() {
    std::lock_guard lock(impl_->mutex);
    if (!impl_->access.write) throw FileError(5, "truncate access denied");
    const auto position = lseek(impl_->fd.get(), 0, SEEK_CUR);
    if (position == -1) fail("truncate position");
    resize_file(impl_->fd.get(), position);
}

void File::flush() {
    std::lock_guard lock(impl_->mutex);
    if (!impl_->access.write && !impl_->access.append) throw FileError(5, "flush access denied");
    if (fsync(impl_->fd.get())) fail("flush");
}

void File::set_times(std::uint64_t creation, std::uint64_t access, std::uint64_t write) {
    set_basic(creation,access,write,0,0);
}

static void set_birth(int fd,timespec birth) {
    struct attrlist list{};
    list.bitmapcount=ATTR_BIT_MAP_COUNT;
    list.commonattr=ATTR_CMN_CRTIME;
    if (fsetattrlist(fd,&list,&birth,sizeof(birth),0)) fail("set creation time");
}

void File::set_basic(std::uint64_t creation, std::uint64_t access, std::uint64_t write,
                     std::uint64_t change, std::uint32_t attrs) {
    std::lock_guard lock(impl_->mutex);
    if (!impl_->access.set_times) throw FileError(5, "set times access denied");
    if (attrs & ~(stored_attributes|directory|normal)) throw FileError(87,"unsupported file attributes");
    if ((attrs & directory) && !S_ISDIR(details(impl_->fd.get()).st_mode))
        throw FileError(87,"file cannot become a directory");
    for (auto value : {creation,access,write,change})
        if (value>INT64_MAX && value!=UINT64_MAX) throw FileError(87,"invalid file time");
    timespec times[]{timestamp(access), timestamp(write)};
    if ((access || write) && futimens(impl_->fd.get(), times)) fail("set file times");
    if (creation && creation!=UINT64_MAX) set_birth(impl_->fd.get(),timestamp(creation));
    if (change==UINT64_MAX) change=0;
    if (attrs || change) {
        const auto fd=impl_->fd.get();
        save_attributes(fd,attrs ? attrs : attributes(fd,details(fd)),change);
    }
}

struct Files::Impl {
    Descriptor drive;
    std::shared_ptr<ByteLocks::Domain> lock_domain;
    dev_t device;
    Path cwd;
    std::mutex mutex;
    std::vector<std::weak_ptr<Share>> shares;

    explicit Impl(Descriptor root) : drive(std::move(root)), device(details(drive.get()).st_dev) {}

    bool created{};
    explicit Impl(const std::filesystem::path& prefix) : drive(-1) {
        if (prefix.empty()) throw FileError(3, "missing prefix");
        drive = Descriptor(::open(prefix.c_str(), safe_open | O_DIRECTORY));
        if (drive.get() < 0 && errno == ENOENT) {
            created = mkdir(prefix.c_str(), 0700) == 0;
            if (!created && errno != EEXIST) fail("create prefix");
            drive = Descriptor(::open(prefix.c_str(), safe_open | O_DIRECTORY));
        }
        if (drive.get() < 0) fail("open prefix");
        device = details(drive.get()).st_dev;
    }

    Descriptor walk_from(int start,const Path& path) const {
        Descriptor dir(openat(start, ".", safe_open | O_DIRECTORY));
        if (dir.get() < 0) fail("open drive");
        for (const auto& part : path) {
            auto leaf = lookup(dir.get(), part, device);
            if (!leaf.exists || !S_ISDIR(leaf.status.st_mode)) throw FileError(3, "directory missing");
            dir = checked(dir.get(), leaf.name.c_str(), leaf.status, O_DIRECTORY);
        }
        return dir;
    }

    Descriptor walk(const Path& path) const { return walk_from(drive.get(),path); }

    struct Location {
        Descriptor dir;
        Leaf leaf;
        Descriptor open(int flags = 0) const {
            if (!leaf.exists) throw FileError(2, "file missing");
            return checked(dir.get(), leaf.name.c_str(), leaf.status, flags);
        }
    };

    Location locate(std::u16string_view text, bool allow_root = false) const {
        auto parts = resolve(text, cwd);
        if (!allow_root && parts.empty()) throw FileError(5, "cannot modify drive root");
        auto last = parts.empty() ? std::u16string(u".") : std::move(parts.back());
        if (!parts.empty()) parts.pop_back();
        auto parent = walk(parts);
        auto leaf = lookup(parent.get(), last, device);
        return {std::move(parent), std::move(leaf)};
    }

    Location relative(const File& root,std::u16string_view text) const {
        require_owned(root);
        const auto fd=root.descriptor();
        if (!S_ISDIR(details(fd).st_mode)) throw FileError(267,"relative root not a directory");
        // Verify that the root is still in the virtual drive, then walk from
        // its descriptor so replacing the original path cannot redirect us.
        path_of(fd);
        if (text.empty() || text.starts_with(u"\\") || text.find_first_of(u":/")!=text.npos)
            throw FileError(123,"invalid relative object name");
        auto parts=resolve(text,{});
        auto last=parts.empty() ? std::u16string(u".") : std::move(parts.back());
        if (!parts.empty()) parts.pop_back();
        auto parent=walk_from(fd,parts);
        auto leaf=lookup(parent.get(),last,device);
        return {std::move(parent),std::move(leaf)};
    }

    std::shared_ptr<Deletion> check_sharing(const struct stat& st, unsigned required, unsigned allowed,
                                           const Share* own=nullptr,bool native=false) {
        std::erase_if(shares, [](const auto& weak) { return weak.expired(); });
        std::shared_ptr<Deletion> existing;
        if (!required) allowed = 7; // handles for attributes only stay out of sharing
        for (const auto& weak : shares) {
            auto share = weak.lock();
            if (!share || share->dev != st.st_dev || share->ino != st.st_ino) continue;
            existing=share->deletion;
            if (existing->pending) throw FileError(native ? 303 : 5,"file pending deletion");
            if (share.get()==own) continue;
            if ((share->required && (required & ~share->allowed)) || (share->required & ~allowed))
                throw FileError(32, "sharing violation");
        }
        return existing;
    }

    std::u16string path_of(int fd) const;
    void require_owned(const File& file) const {
        if (!std::ranges::any_of(shares,[&](const auto& owner) {
            return owner.lock()==file.impl_->share;
        })) throw FileError(5,"foreign file handle");
    }
    void disposition(File::Impl& object, unsigned flags);
    void rename(Location source, std::u16string_view to, unsigned flags, const Share* owner);

    void can_remove(const Location& location,bool native=false) {
        check_sharing(location.leaf.status,delete_share,7,nullptr,native);
        if (S_ISREG(location.leaf.status.st_mode) &&
            (attributes(location.open().get(), location.leaf.status) & readonly))
            throw FileError(5, "read-only file");
    }
};

Files::Files(const std::filesystem::path& prefix) : impl_(std::make_unique<Impl>(prefix)) {}
bool Files::created_prefix() const { return impl_->created; }
Files::~Files() = default;

std::shared_ptr<File> Files::section_file(const File& file, bool write) {
    std::lock_guard lock(impl_->mutex);
    const auto& from = *file.impl_;
    Descriptor fd(fcntl(from.fd.get(),F_DUPFD_CLOEXEC,0));
    if (fd.get() < 0) fail("duplicate mapped file");
    auto object = std::make_unique<File::Impl>(std::move(fd),from.name,from.access,true,7);
    object->share->required = write ? write_share : 0;
    object->share->deletion = from.share->deletion;
    object->locks = std::make_unique<ByteLocks>(impl_->lock_domain,object->share->ino);
    impl_->shares.push_back(object->share);
    return std::shared_ptr<File>(new File(std::move(object)));
}

void Files::track_shared(const File& file) {
    std::lock_guard lock(impl_->mutex);
    const auto& share = file.impl_->share;
    impl_->check_sharing(details(file.impl_->fd.get()),share->required,share->allowed);
    impl_->shares.push_back(share);
}

std::unique_ptr<Files> Files::application_directory(const std::filesystem::path& image, int image_fd) {
    Descriptor parent(-1);
    if (image_fd >= 0) {
        // The child's main image came from a prevalidated descriptor. Anchor
        // every directory lookup at the prefix, then verify the leaf is still
        // that very object. A renamed or relinked parent cannot redirect us.
        std::lock_guard lock(impl_->mutex);
        std::array<char, PATH_MAX> path{};
        if (fcntl(impl_->drive.get(), F_GETPATH, path.data())) fail("prefix path");
        const std::filesystem::path root(path.data());
        auto part = image.begin();
        for (const auto& component : root) {
            if (part == image.end() || fold_case(utf16(part->string())) != fold_case(utf16(component.string())))
                throw FileError(5, "child image outside prefix");
            ++part;
        }
        Path guest;
        for (; part != image.end(); ++part) {
            auto name = utf16(part->string());
            if (name.empty() || name == u"." || name == u".." || name.find(u'\\') != name.npos)
                throw FileError(5, "invalid child image component");
            guest.push_back(std::move(name));
        }
        auto where = impl_->locate(full_name(guest));
        const auto opened = details(image_fd);
        if (!where.leaf.exists || !S_ISREG(opened.st_mode) || !safe_node(opened, impl_->device) ||
            opened.st_dev != where.leaf.status.st_dev || opened.st_ino != where.leaf.status.st_ino)
            throw FileError(5, "child image changed during launch");
        parent = std::move(where.dir);
    } else {
        const auto directory = std::filesystem::absolute(image).parent_path();
        parent = Descriptor(::open(directory.c_str(), O_RDONLY | O_CLOEXEC | O_DIRECTORY | O_NOFOLLOW_ANY));
        if (parent.get() < 0) fail("open application directory");
        struct stat st{};
        if (fstatat(parent.get(), image.filename().c_str(), &st, AT_SYMLINK_NOFOLLOW) ||
            !S_ISREG(st.st_mode) || !safe_node(st, details(parent.get()).st_dev))
            throw FileError(5, "invalid launch image");
    }
    std::unique_ptr<Files> result(new Files());
    result->impl_ = std::make_unique<Impl>(std::move(parent));
    return result;
}

std::shared_ptr<File> Files::open(std::u16string_view path, std::uint32_t access, std::uint32_t share,
                                  std::uint32_t disposition, std::uint32_t flags,const NativeOpen* native) {
    std::lock_guard lock(impl_->mutex);
    if (share > 7 || disposition < create_new || disposition > truncate_existing)
        throw FileError(87, "invalid open arguments");
    if (flags & delete_on_close) access|=0x10000; // DELETE
    if (path == null_device_path && !native) {
        // Reads see end of file and writes are discarded, as with \Device\Null.
        AccessMode mode(access);
        const int open_flags = mode.write || mode.append ? (mode.read ? O_RDWR : O_WRONLY) : O_RDONLY;
        Descriptor fd(::open("/dev/null", open_flags | O_CLOEXEC));
        if (fd.get() < 0) fail("open null device");
        auto object = std::make_unique<File::Impl>(std::move(fd), u"NUL", mode, true, 7);
        object->share->deletion = std::make_shared<Deletion>();
        if (!impl_->lock_domain) impl_->lock_domain = ByteLocks::domain(impl_->drive.get());
        object->locks = std::make_unique<ByteLocks>(impl_->lock_domain, object->share->ino);
        return std::shared_ptr<File>(new File(std::move(object)));
    }
    auto where = native && native->root ? impl_->relative(*native->root,path) :
        impl_->locate(path, flags & backup_semantics);
    const auto& leaf = where.leaf;
    const bool plain_folder = leaf.exists && !native && S_ISDIR(leaf.status.st_mode) && !(flags & backup_semantics);
    if (leaf.exists && disposition == create_new) throw FileError(plain_folder ? 5 : 80, "file exists");
    if (!leaf.exists && (disposition == existing || disposition == truncate_existing))
        throw FileError(2, "file missing");

    const bool folder=leaf.exists ? S_ISDIR(leaf.status.st_mode) : native && native->directory;
    if (native && ((native->directory && !folder) || (native->non_directory && folder)))
        throw FileError(267,"mismatched file type");
    const bool replace=leaf.exists && native && native->supersede;
    const auto reserve=native ? native->allocation : 0;
    if (reserve>INT64_MAX || (folder && reserve)) throw FileError(87,"invalid file allocation");
    AccessMode mode(access);
    const bool list_directory = folder && mode.read;
    const bool truncating = leaf.exists && !replace && (disposition == create_always || disposition == truncate_existing);
    if (truncating && !mode.write && disposition == truncate_existing) throw FileError(5, "truncate requires write access");
    if (folder) {
        if (!(flags & backup_semantics) || (disposition!=existing &&
            !(disposition==open_always || (native && disposition==create_new))))
            throw FileError(5, "directory handle");
        mode.read = mode.write = mode.append = false;
    }
    const bool direct = !folder && (flags & 0x20000000u);
    const bool synchronous = (mode.write || mode.append) && (flags & 0x80000000u);
    const int open_flags = (mode.write || mode.append ? (mode.read ? O_RDWR : O_WRONLY) : O_RDONLY) |
                           (mode.append ? O_APPEND : 0) | (synchronous ? O_SYNC : 0);
    if (reserve && (!leaf.exists || truncating || replace)) {
        const auto reusable=truncating ? std::uint64_t(leaf.status.st_blocks)*512 : 0;
        if (reserve>reusable && reserve-reusable>space().available) throw FileError(112,"insufficient allocation space");
    }
    // Darwin needs a writable descriptor for F_PREALLOCATE even when the
    // resulting guest handle is read-only. Reopen the same inode with the
    // requested access before installing it in the guest table.
    const int creation_flags=reserve && !mode.write && !mode.append ? O_RDWR : open_flags;
    Descriptor fd(-1);
    auto apply_buffering=[&] {
        if (direct && fcntl(fd.get(),F_NOCACHE,1)) fail("set unbuffered file access");
    };
    auto initialize=[&](int parent,const std::string& name) {
        if (flags & stored_attributes) save_attributes(fd.get(),flags|archive);
        if (reserve) allocate_file(fd.get(),reserve);
        if (creation_flags!=open_flags) fd=checked(parent,name.c_str(),details(fd.get()),open_flags);
        apply_buffering();
    };
    std::shared_ptr<Deletion> deletion;
    if (replace) {
        // FILE_SUPERSEDE detaches the old file. A duplicated or shared old
        // descriptor must continue reading its own data, unlike OVERWRITE.
        if (!(access & 0x10000)) throw FileError(5,"supersede requires DELETE access");
        impl_->can_remove(where,true);
        Descriptor state(state_directory());
        const auto temporary="supersede-"+std::to_string(arc4random());
        fd=Descriptor(openat(state.get(),temporary.c_str(),safe_open|creation_flags|O_CREAT|O_EXCL,0600));
        if (fd.get()<0) fail("create superseding file");
        try {
            initialize(state.get(),temporary);
            const auto checked=where.open();
            if (renameat(state.get(),temporary.c_str(),where.dir.get(),leaf.name.c_str())) fail("supersede file");
        } catch (...) {
            unlinkat(state.get(),temporary.c_str(),0);
            throw;
        }
    } else if (leaf.exists) {
        // Overwriting is a write, whatever access the handle is to have.
        deletion=impl_->check_sharing(leaf.status,mode.required|(truncating ? write_share : 0),share,nullptr,native!=nullptr);
        fd = where.open(open_flags);
        apply_buffering();
        if (mode.write || mode.append || truncating) {
            const auto prior = attributes(fd.get(), leaf.status);
            if (prior & readonly) throw FileError(5, "read-only file");
            if (disposition == create_always && (flags & normal) &&
                (prior & (hidden | system_file) & ~flags)) throw FileError(5, "protected file attributes");
        }
        if (truncating) {
            const auto writer = mode.write || mode.append ? Descriptor(-1) : where.open(O_RDWR);
            const int target = writer.get() < 0 ? fd.get() : writer.get();
            resize_file(target, 0);
            if (reserve) allocate_file(target,reserve);
            if (native && (flags & stored_attributes))
                save_attributes(fd.get(),attributes(fd.get(),leaf.status)|flags|archive);
        }
    } else if (folder) {
        if (mkdirat(where.dir.get(),leaf.name.c_str(),0700)) fail("create native directory");
        auto created=lookup(where.dir.get(),utf16(leaf.name),impl_->device);
        if (!created.exists || !S_ISDIR(created.status.st_mode)) throw FileError(5,"directory replaced");
        fd=checked(where.dir.get(),created.name.c_str(),created.status,O_DIRECTORY);
        if (flags & stored_attributes) save_attributes(fd.get(),flags);
    } else {
        fd = Descriptor(openat(where.dir.get(), leaf.name.c_str(), safe_open | creation_flags | O_CREAT | O_EXCL, 0600));
        if (fd.get() < 0) fail("create file");
        try {
            initialize(where.dir.get(),leaf.name);
        } catch (...) {
            struct stat actual{};
            if (!fstatat(where.dir.get(),leaf.name.c_str(),&actual,AT_SYMLINK_NOFOLLOW) &&
                actual.st_dev==impl_->device && actual.st_ino==details(fd.get()).st_ino)
                unlinkat(where.dir.get(),leaf.name.c_str(),0);
            throw;
        }
    }
    auto object = std::make_unique<File::Impl>(std::move(fd), utf16(leaf.name), mode, leaf.exists, share);
    object->share->deletion=deletion ? std::move(deletion) : std::make_shared<Deletion>();
    object->list_directory = list_directory;
    object->unbuffered = direct;
    if (!impl_->lock_domain) impl_->lock_domain = ByteLocks::domain(impl_->drive.get());
    object->locks = std::make_unique<ByteLocks>(impl_->lock_domain, object->share->ino);
    if (flags & delete_on_close) {
        if (native && leaf.exists && !folder && (attributes(object->fd.get(),details(object->fd.get())) & readonly))
            throw FileError(0xc0000121,"read-only file to delete"); // STATUS_CANNOT_DELETE
        impl_->disposition(*object,9);
    }
    impl_->shares.push_back(object->share);
    return std::shared_ptr<File>(new File(std::move(object)));
}

FileInfo Files::info(std::u16string_view path) const {
    std::lock_guard lock(impl_->mutex);
    auto where = impl_->locate(path, true);
    return metadata(where.open().get(), utf16(where.leaf.name));
}

FileSpace Files::space() const {
    struct statvfs stats{};
    if (fstatvfs(impl_->drive.get(), &stats)) fail("drive space");
    auto unit = static_cast<std::uint64_t>(stats.f_frsize ? stats.f_frsize : stats.f_bsize);
    return {stats.f_bavail * unit, stats.f_blocks * unit, stats.f_bfree * unit, static_cast<std::uint32_t>(unit)};
}

std::vector<FileInfo> Files::find(std::u16string_view pattern, bool dots) const {
    std::lock_guard lock(impl_->mutex);
    const auto slash = pattern.find_last_of(u"\\/");
    auto parts = resolve(pattern, impl_->cwd, true);
    auto glob = search_expression(fold_case(parts.back()), pattern.ends_with(u'.') &&
                                  pattern.substr(slash == pattern.npos ? 0 : slash+1) != u"..");
    parts.pop_back();
    Descriptor parent(-1);
    try { parent = impl_->walk(parts); }
    catch (const FileError& e) {
        // A file in the place of the directory is its own error.
        if (e.code != 3 || parts.empty()) throw;
        const auto name = parts.back();
        parts.pop_back();
        const auto above = impl_->walk(parts);
        if (lookup(above.get(), name, impl_->device).exists) throw FileError(267, "search below a file");
        throw;
    }
    return enumerate_directory(parent.get(), parts.empty(), glob, dots);
}

std::vector<FileInfo> Files::find(const File& directory, std::u16string_view pattern) const {
    std::lock_guard lock(impl_->mutex);
    if (!directory.impl_->list_directory ||
        !std::ranges::any_of(impl_->shares, [&](const auto& owner) {
            return owner.lock() == directory.impl_->share;
        })) throw FileError(5, "directory enumeration not permitted");
    const auto dir = directory.descriptor();
    const auto info = details(dir);
    if (!S_ISDIR(info.st_mode) || info.st_dev != impl_->device) throw FileError(267, "invalid directory");
    if (pattern.find_first_of(u"\\/:") != pattern.npos) throw FileError(87, "invalid directory filter");
    auto parts = resolve(pattern, {}, true);
    if (parts.size() != 1) throw FileError(87, "invalid directory filter");
    return enumerate_directory(dir, info.st_ino == details(impl_->drive.get()).st_ino, fold_case(parts.front()), true);
}

std::vector<FileInfo> Files::enumerate_directory(int dir, bool root, std::u16string_view glob, bool dots) const {
    std::vector<FileInfo> entries, itself;
    if (dots && !root && matches(glob, u".")) {
        itself.push_back(metadata(dir, u"."));
        const Descriptor parent(openat(dir, "..", safe_open | O_DIRECTORY));
        if (parent.get() < 0) fail("open parent directory");
        itself.push_back(metadata(parent.get(), u".."));
    }
    enumerate(dir, [&](const char* name) {
        auto text = utf16(name);
        const auto key = fold_case(text);
        if ((root && key == u".transmute") || !matches(glob, key)) return;
        struct stat st{};
        if (fstatat(dir, name, &st, AT_SYMLINK_NOFOLLOW)) {
            if (errno == ENOENT) return;
            fail("find file");
        }
        if (!safe_node(st, impl_->device)) return;
        auto fd = checked(dir, name, st, O_RDONLY);
        entries.push_back(metadata(fd.get(), std::move(text)));
    });
    if (entries.empty() && itself.empty()) throw FileError(2, "no files found");
    std::sort(entries.begin(), entries.end(), [](const auto& a, const auto& b) { return a.name < b.name; });
    entries.insert(entries.begin(), std::make_move_iterator(itself.begin()), std::make_move_iterator(itself.end()));
    return entries;
}

void Files::copy(std::u16string_view from, std::u16string_view to, bool fail_if_exists) {
    copy(FileCopy{from,to,unsigned(fail_if_exists)});
}

void Files::copy(const FileCopy& request) {
    constexpr unsigned fail_if_exists=1,restartable=2,source_write=4,no_buffering=0x1000;
    constexpr unsigned supported=fail_if_exists|restartable|source_write|8|0x800|no_buffering|0x10000000;
    if (request.flags & ~supported) throw FileError(87,"invalid copy flags");
    const bool restart=request.flags & restartable;
    const bool exclusive=request.flags & fail_if_exists;
    auto cancelled=[&] { return request.cancelled && request.cancelled(); };
    if (cancelled()) throw FileError(1235,"copy cancelled");
    std::u16string source_name, dest_name;
    {
        // Resolve both arguments against the same snapshot of the guest cwd.
        std::lock_guard lock(impl_->mutex);
        source_name = full_name(resolve(request.from, impl_->cwd));
        dest_name = full_name(resolve(request.to, impl_->cwd));
    }
    auto source=open(source_name,(request.flags & source_write) ? 0xc0000000u : 0x80000000u,7,existing);
    const auto metadata = source->info();
    if (!exclusive) {
        std::lock_guard lock(impl_->mutex);
        const auto target=impl_->locate(dest_name);
        if (target.leaf.exists && target.leaf.status.st_ino==details(source->descriptor()).st_ino)
            throw FileError(32,"copy of a file to itself");
    }
    auto dest=open(dest_name,restart ? 0xc0000000u : 0x40000000u,read_share|write_share,
                   exclusive && !restart ? create_new : open_always);
    bool remove_on_error=!dest->existed();
    // Whether a cancelled copy may delete its target is settled here: others
    // that have it open may not allow that, whatever happens to them later.
    const bool removable=[&] {
        std::lock_guard lock(impl_->mutex);
        try { impl_->check_sharing(details(dest->descriptor()),delete_share,7,dest->impl_->share.get()); }
        catch (const FileError&) { return false; }
        return true;
    }();
    try {
        const auto target=dest->info();
        if (dest->existed() && (target.attributes & hidden)) throw FileError(5,"hidden copy destination");
        const auto fd=dest->descriptor();
        if ((request.flags & no_buffering) &&
            (fcntl(source->descriptor(),F_NOCACHE,1) || fcntl(fd,F_NOCACHE,1)))
            fail("disable per-copy file caching");

        constexpr char marker[]="org.transmute.win32.copy.progress";
        struct Checkpoint { std::uint64_t version,source,size,write_time,target,done; };
        Checkpoint saved{},state{1,metadata.index,metadata.size,metadata.write_time,target.index,0};
        std::vector<std::byte> buffer(65536);
        bool resume=false;
        if (restart && dest->existed() && fgetxattr(fd,marker,&saved,sizeof(saved),0,0)==sizeof(saved) &&
            saved.version==state.version && saved.source==state.source && saved.size==state.size &&
            saved.write_time==state.write_time && saved.target==state.target &&
            saved.done<=target.size && saved.done<=state.size) {
            // A checkpoint is a hint only. Validate every byte of the prefix
            // before skipping it, including after a fresh process launch.
            std::vector<std::byte> prior(buffer.size());
            resume=true;
            for (std::uint64_t pos=0;pos<saved.done;) {
                if (cancelled()) throw FileError(1235,"copy cancelled");
                const auto n=std::min<std::uint64_t>(buffer.size(),saved.done-pos);
                if (source->read_at(buffer.data(),n,pos)!=n || dest->read_at(prior.data(),n,pos)!=n ||
                    !std::equal(buffer.begin(),buffer.begin()+n,prior.begin())) {
                    resume=false;
                    break;
                }
                pos+=n;
            }
            if (resume) state.done=saved.done;
        }
        if (dest->existed() && exclusive && !resume) throw FileError(80,"copy target exists");
        if (target.size!=state.done) dest->set_size(state.done);
        auto checkpoint=[&] {
            if (!restart) return;
            dest->flush();
            if (fsetxattr(fd,marker,&state,sizeof(state),0,0)) fail("save restartable copy progress");
            remove_on_error=false;
        };
        auto forget=[&] {
            if (fremovexattr(fd,marker,0) && errno!=ENOATTR && errno!=ENOTSUP)
                fail("clear restartable copy progress");
        };
        if (!restart && dest->existed()) forget();
        checkpoint();
        bool quiet=false;
        auto notify=[&](bool first) {
            auto result=FileCopy::proceed;
            if (!quiet && request.progress && !cancelled())
                result=request.progress(source,dest,state.size,state.done,first);
            if (result==FileCopy::cancel || cancelled()) {
                remove_on_error=true;
                throw FileError(1235,"copy cancelled");
            }
            if (result==FileCopy::stop) {
                remove_on_error=false;
                throw FileError(1235,"copy stopped");
            }
            if (result==FileCopy::quiet) quiet=true;
        };
        notify(true);
        while (state.done<state.size) {
            const auto bytes=std::min<std::uint64_t>(state.size-state.done,buffer.size());
            // Callbacks can operate on both handles, including their cursors.
            const auto n=source->read_at(buffer.data(),bytes,state.done);
            if (!n) throw FileError(38,"source shortened during copy");
            if (dest->write_at(buffer.data(),n,state.done)!=n) throw FileError(112,"short file copy");
            state.done+=n;
            checkpoint();
            notify(false);
        }
        dest->set_times(0, 0, metadata.write_time);
        save_attributes(fd,metadata.attributes);
        if (restart) forget();
    } catch (...) {
        // Do not remove a replacement that appeared at the same path.
        if (remove_on_error && removable) try {
            std::lock_guard lock(impl_->mutex);
            auto where = impl_->locate(dest_name);
            if (where.leaf.exists && where.leaf.status.st_ino == details(dest->descriptor()).st_ino) {
                impl_->check_sharing(where.leaf.status,delete_share,7,dest->impl_->share.get());
                unlinkat(where.dir.get(), where.leaf.name.c_str(), 0);
            }
        } catch (const FileError&) {}
        throw;
    }
}

void Files::replace(std::u16string_view replaced,std::u16string_view replacement,
                    std::u16string_view backup,unsigned flags) {
    if (flags & ~7u) throw FileError(87,"invalid replacement flags");
    if (flags & 1) throw FileError(50,"write-through replacement unsupported");
    std::lock_guard lock(impl_->mutex);
    auto old=impl_->locate(replaced);
    auto next=impl_->locate(replacement);
    if (!old.leaf.exists || !next.leaf.exists) throw FileError(2,"missing replacement endpoint");
    if (!S_ISREG(old.leaf.status.st_mode) || !S_ISREG(next.leaf.status.st_mode))
        throw FileError(5,"replacement requires ordinary files");
    if (old.leaf.status.st_ino==next.leaf.status.st_ino) throw FileError(87,"aliased replacement endpoints");
    impl_->check_sharing(old.leaf.status,read_share|delete_share,7);
    impl_->check_sharing(next.leaf.status,read_share|delete_share,0);
    auto prior=old.open(),candidate=next.open();
    if ((attributes(prior.get(),old.leaf.status) | attributes(candidate.get(),next.leaf.status)) & readonly)
        throw FileError(5,"read-only replacement endpoint");
    std::optional<Impl::Location> saved;
    if (!backup.empty()) {
        saved=impl_->locate(backup);
        if (saved->leaf.exists) {
            const auto& st=saved->leaf.status;
            if (st.st_ino==old.leaf.status.st_ino || st.st_ino==next.leaf.status.st_ino)
                throw FileError(87,"backup aliases replacement endpoint");
            if (!S_ISREG(st.st_mode)) throw FileError(5,"backup is not a regular file");
            impl_->can_remove(*saved);
        }
    }

    auto matches=[&](const Impl::Location& path,const struct stat& expected) {
        struct stat st{};
        return !fstatat(path.dir.get(),path.leaf.name.c_str(),&st,AT_SYMLINK_NOFOLLOW) &&
            safe_node(st,impl_->device) && st.st_ino==expected.st_ino;
    };
    auto exchange=[&] {
        return renameatx_np(next.dir.get(),next.leaf.name.c_str(),old.dir.get(),old.leaf.name.c_str(),RENAME_SWAP);
    };
    // The replacement retains its file ID, data and last-write time. The
    // replaced file contributes its creation time. The virtual volume has
    // no ACLs, compression, named streams or short-name aliases to merge.
    bool merged=false,published=false;
    try {
        try {
            set_birth(candidate.get(),old.leaf.status.st_birthtimespec);
            merged=true;
        } catch (const FileError&) { if (!(flags & 2)) throw; }
        if (!matches(old,old.leaf.status) || !matches(next,next.leaf.status))
            throw FileError(5,"replacement input changed");
        if (!saved) {
            if (renameat(next.dir.get(),next.leaf.name.c_str(),old.dir.get(),old.leaf.name.c_str()))
                fail("publish replacement");
            return;
        }
        // APFS exchanges the two names atomically. Even another process
        // looking up the original name will see either complete file.
        if (exchange()) {
            if (errno==ENOTSUP) throw FileError(50,"atomic backup replacement unavailable");
            fail("swap replacement");
        }
        published=true;
        if (matches(next,old.leaf.status) && matches(old,next.leaf.status) &&
            (!saved->leaf.exists || matches(*saved,saved->leaf.status)) &&
            !renameatx_np(next.dir.get(),next.leaf.name.c_str(),saved->dir.get(),saved->leaf.name.c_str(),
                          saved->leaf.exists ? 0 : RENAME_EXCL)) return;
        // Never roll back through a substituted path. On a clean rollback
        // both original names and the candidate's metadata are restored.
        if (!matches(next,old.leaf.status) || !matches(old,next.leaf.status) || exchange())
            throw FileError(1177,"replacement backup and rollback failed");
        published=false;
        throw FileError(1176,"replacement backup failed");
    } catch (...) {
        if (merged && !published) set_birth(candidate.get(),next.leaf.status.st_birthtimespec);
        throw;
    }
}

void Files::move(std::u16string_view from, std::u16string_view to, bool replace) {
    std::lock_guard lock(impl_->mutex);
    impl_->rename(impl_->locate(from),to,replace,nullptr);
}

void Files::rename(const File& file, std::u16string_view name, std::uint32_t flags, const File* root) {
    std::lock_guard lock(impl_->mutex);
    impl_->require_owned(file);
    if (!(file.impl_->access.required & delete_share)) throw FileError(5,"rename requires DELETE");
    if (flags & ~0x43u) throw FileError(50,"unsupported rename flags");
    if (name.empty() || name.front()==u':') throw FileError(123,"invalid rename target");
    const auto source=impl_->path_of(file.descriptor());
    std::u16string relative;
    if (root) {
        impl_->require_owned(*root);
        if (!S_ISDIR(details(root->descriptor()).st_mode)) throw FileError(267,"rename root is not a directory");
        if (name.front()==u'\\' || name.front()==u'/' || name.find(u':')!=name.npos)
            throw FileError(87,"absolute name with root handle");
        relative=impl_->path_of(root->descriptor());
        if (relative.back()!=u'\\') relative.push_back(u'\\');
        relative.append(name);
        name=relative;
    }
    impl_->rename(impl_->locate(source),name,flags,file.impl_->share.get());
}

void Files::Impl::rename(Location source, std::u16string_view to, unsigned flags, const Share* owner) {
    if (!source.leaf.exists) throw FileError(2, "move source missing");
    if (owner && (owner->ino!=source.leaf.status.st_ino || owner->dev!=source.leaf.status.st_dev))
        throw FileError(5,"rename source identity changed");
    auto destination = locate(to);
    check_sharing(source.leaf.status,delete_share,7,owner);
    bool replace=flags&1;
    if (destination.leaf.exists && source.leaf.status.st_ino == destination.leaf.status.st_ino) {
        // A case-only rename must retain the spelling supplied by the caller,
        // even on a case-sensitive volume where lookup found the old name.
        destination.leaf.name = utf8(resolve(to,cwd).back());
        replace = true;
    } else if (destination.leaf.exists) {
        if (!replace) throw FileError(183, "move destination exists");
        if (S_ISDIR(destination.leaf.status.st_mode)) throw FileError(5, "move destination is a directory");
        if (!(flags&2)) check_sharing(destination.leaf.status,delete_share,7);
        if (!(flags&0x40) && (attributes(destination.open().get(),destination.leaf.status)&readonly))
            throw FileError(5,"read-only rename target");
    }
    if (renameatx_np(source.dir.get(), source.leaf.name.c_str(), destination.dir.get(),
                     destination.leaf.name.c_str(), replace ? 0 : RENAME_EXCL))
        fail("move");
    // A replaced name takes the spelling of the new one as well. The volume
    // may ignore case and keep the old one, which the lookup does not show.
    if (!replace) return;
    const auto wanted = resolve(to,cwd).back();
    const auto moved = locate(to);
    if (!moved.leaf.exists) return;
    const auto path = path_of(moved.open().get());
    const auto actual = path.substr(path.rfind(u'\\')+1);
    if (actual != wanted &&
        renameat(moved.dir.get(),utf8(actual).c_str(),moved.dir.get(),utf8(wanted).c_str()))
        fail("spell moved file");
}

void Files::set_disposition(const File& object, std::uint32_t flags) {
    std::lock_guard lock(impl_->mutex);
    impl_->require_owned(object);
    impl_->disposition(*object.impl_,flags);
}

void Files::Impl::disposition(File::Impl& object, unsigned flags) {
    if (!(object.access.required & delete_share)) throw FileError(5,"disposition requires DELETE");
    if (flags & ~31u) throw FileError(87,"invalid disposition flags");
    auto& state=*object.share->deletion;
    std::lock_guard lock(state.mutex);
    if (state.remove && state.owner!=object.share.get()) throw FileError(5,"other handle marked deletion");
    if (!(flags&1)) {
        if (state.on_close && !(flags&8)) throw FileError(5,"delete-on-close disposition");
        state.remove={};
        state.owner=nullptr;
        state.pending=state.posix=state.on_close=false;
        return;
    }
    auto where=locate(path_of(object.fd.get()));
    const auto& st=where.leaf.status;
    if (!where.leaf.exists || object.share->ino!=st.st_ino || object.share->dev!=st.st_dev)
        throw FileError(5,"delete target changed");
    const bool folder=S_ISDIR(st.st_mode);
    auto fd=where.open();
    if (folder) {
        enumerate(fd.get(),[](const char*) { throw FileError(145,"directory not empty"); });
    } else {
        if (!(flags&16) && (attributes(fd.get(),st)&readonly)) throw FileError(5,"read-only file");
        while (flock(fd.get(),LOCK_EX|LOCK_NB)) {
            if (errno==EWOULDBLOCK) throw FileError(5,"file has an active section");
            if (errno!=EINTR) fail("check mapped delete target");
        }
    }
    // Keep an independent handle on both the drive and object. Recover the
    // current name at close and reject symlinks, moved-out objects and inode
    // swaps instead of unlinking whatever now occupies the original name.
    auto anchor=std::make_shared<Impl>(walk({}));
    auto pin=std::make_shared<Descriptor>(fcntl(object.fd.get(),F_DUPFD_CLOEXEC,0));
    if (pin->get()<0) fail("pin pending delete");
    state.remove=[anchor,pin,folder] {
        const auto location=anchor->locate(anchor->path_of(pin->get()));
        const auto pinned=details(pin->get());
        if (!location.leaf.exists || location.leaf.status.st_ino!=pinned.st_ino ||
            location.leaf.status.st_dev!=pinned.st_dev) return;
        if (unlinkat(location.dir.get(),location.leaf.name.c_str(),folder ? AT_REMOVEDIR : 0))
            fail("complete pending delete");
    };
    state.owner=object.share.get();
    state.posix=flags&2;
    state.on_close=flags&8;
    state.pending=!state.on_close;
}

void Files::remove(std::u16string_view path, bool is_directory) {
    std::lock_guard lock(impl_->mutex);
    auto where = impl_->locate(path);
    if (!where.leaf.exists) throw FileError(is_directory ? 3 : 2, "remove target missing");
    if (is_directory != bool(S_ISDIR(where.leaf.status.st_mode)))
        throw FileError(is_directory ? 267 : 5, "wrong remove target type");
    impl_->can_remove(where);
    if (unlinkat(where.dir.get(), where.leaf.name.c_str(), is_directory ? AT_REMOVEDIR : 0)) fail("remove");
}

void Files::make_directory(std::u16string_view path) {
    std::lock_guard lock(impl_->mutex);
    auto where = impl_->locate(path);
    if (where.leaf.exists) throw FileError(183, "directory exists");
    if (mkdirat(where.dir.get(), where.leaf.name.c_str(), 0700)) fail("make directory");
}

void Files::set_attributes(std::u16string_view path, std::uint32_t attributes) {
    std::lock_guard lock(impl_->mutex);
    auto where = impl_->locate(path);
    save_attributes(where.open().get(), attributes);
}

int Files::section_descriptor(const File& file, bool writable, std::uint64_t& length) const {
    // Open a separate description so another handle, including the original
    // file handle, cannot upgrade or release this section's lifetime lock.
    if (file.impl_->share->deletion->pending) throw FileError(5,"mapping a pending delete");
    if (!file.impl_->access.read || (writable && !file.impl_->access.write))
        throw FileError(5, "section access exceeds file access");
    const auto name = final_name(file);
    std::lock_guard lock(impl_->mutex);
    const auto source = details(file.descriptor());
    auto where = impl_->locate(name);
    if (!where.leaf.exists || !S_ISREG(source.st_mode) || source.st_dev != where.leaf.status.st_dev ||
        source.st_ino != where.leaf.status.st_ino) throw FileError(5, "mapping file identity changed");
    auto fd = where.open(writable ? O_RDWR : O_RDONLY);
    if (length > INT64_MAX) throw FileError(87, "invalid section length");
    if (length > static_cast<std::uint64_t>(details(fd.get()).st_size)) {
        if (!writable) throw FileError(5, "mapping extension requires a writable file");
        resize_file(fd.get(), static_cast<off_t>(length));
    }
    while (flock(fd.get(), LOCK_SH | LOCK_NB)) {
        if (errno == EWOULDBLOCK) throw FileError(32, "concurrent file resize");
        if (errno != EINTR) fail("lock mapping source");
    }
    const auto size = static_cast<std::uint64_t>(details(fd.get()).st_size);
    if (!length) length = size;
    if (!length) throw FileError(1006, "empty file");
    if (length > size) throw FileError(32, "concurrent file resize");
    return fd.release();
}

int Files::state_directory() const {
    const auto drive = impl_->drive.get();
    // Metadata always has the exact spelling even on case-sensitive APFS.
    Leaf location{".transmute"};
    if (!fstatat(drive, location.name.c_str(), &location.status, AT_SYMLINK_NOFOLLOW)) {
        location.exists = safe_node(location.status, impl_->device);
    } else {
        if (errno != ENOENT) fail("lookup prefix metadata");
        if (mkdirat(drive, ".transmute", 0700) && errno != EEXIST) fail("create prefix metadata");
        location = lookup(drive, u".transmute", impl_->device);
    }
    if (!location.exists || !S_ISDIR(location.status.st_mode)) throw FileError(5, "invalid prefix metadata");
    auto dir = checked(drive, location.name.c_str(), location.status, O_DIRECTORY);
    return dir.release();
}

struct Files::StateWatch::Impl {
    Descriptor directory;
    Descriptor queue;
    explicit Impl(Files& files) : directory(files.state_directory()), queue(kqueue()) {
        if (queue.get()<0 || fcntl(queue.get(),F_SETFD,FD_CLOEXEC)<0) fail("create prefix watcher");
        struct kevent changes[2];
        EV_SET(&changes[0],directory.get(),EVFILT_VNODE,EV_ADD|EV_CLEAR,
               NOTE_WRITE|NOTE_DELETE|NOTE_RENAME|NOTE_REVOKE,0,nullptr);
        EV_SET(&changes[1],1,EVFILT_USER,EV_ADD|EV_CLEAR,0,0,nullptr);
        while (kevent(queue.get(),changes,2,nullptr,0,nullptr)<0)
            if (errno!=EINTR) fail("register prefix watcher");
    }
};

Files::StateWatch::StateWatch(Files& files) : impl_(std::make_unique<Impl>(files)) {}
Files::StateWatch::~StateWatch() = default;

bool Files::StateWatch::wait() {
    struct kevent event;
    for (;;) {
        const auto count=kevent(impl_->queue.get(),nullptr,0,&event,1,nullptr);
        if (count<0 && errno!=EINTR) fail("wait for prefix update");
        if (count==1) break;
    }
    if (event.flags & EV_ERROR) fail("prefix watcher event",int(event.data));
    if (event.filter==EVFILT_USER) return false;
    if (event.fflags & (NOTE_DELETE|NOTE_RENAME|NOTE_REVOKE)) throw FileError(995,"prefix detached");
    return true;
}

void Files::StateWatch::interrupt() noexcept {
    struct kevent change;
    EV_SET(&change,1,EVFILT_USER,0,NOTE_TRIGGER,0,nullptr);
    while (kevent(impl_->queue.get(),&change,1,nullptr,0,nullptr)<0 && errno==EINTR) {}
}

void Files::update_state(std::string_view name, std::size_t limit,
                         const std::function<bool(std::vector<std::byte>&)>& edit) {
    StateGeneration ignored;
    update_state(name,limit,ignored,[&](auto& bytes,bool) { return edit(bytes); });
}

void Files::update_state(std::string_view name, std::size_t limit, StateGeneration& generation,
                         const std::function<bool(std::vector<std::byte>&,bool)>& edit) {
    auto identify = [](const struct stat& st) -> StateGeneration {
        return {st.st_ino,static_cast<std::uint64_t>(st.st_size),
                st.st_mtimespec.tv_sec,st.st_mtimespec.tv_nsec};
    };
    if (name.empty() || name.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-") != name.npos)
        throw std::invalid_argument("invalid prefix state name");
    Descriptor dir(state_directory());
    Descriptor lock(darwin::open_state_file(dir.get(),"lock"));
    if (lock.get() < 0) fail("open prefix lock");
    auto st = details(lock.get());
    if (!S_ISREG(st.st_mode) || !safe_node(st, impl_->device)) throw FileError(5, "unsafe prefix lock");
    while (flock(lock.get(), LOCK_EX)) if (errno != EINTR) fail("acquire prefix lock");

    std::vector<std::byte> bytes;
    const auto file = lookup(dir.get(), utf16(name), impl_->device);
    const auto current = file.exists ? identify(file.status) : StateGeneration{};
    const bool unchanged = file.exists && generation == current;
    if (file.exists) {
        if (!S_ISREG(file.status.st_mode) || file.status.st_size <= 0 ||
            static_cast<std::uint64_t>(file.status.st_size) > limit) throw FileError(1009, "invalid prefix state");
        auto fd = checked(dir.get(), file.name.c_str(), file.status, O_RDONLY);
        if (!unchanged) {
            bytes.resize(static_cast<std::size_t>(file.status.st_size));
            for (std::size_t pos = 0; pos < bytes.size();) {
                auto n = ::read(fd.get(), bytes.data() + pos, bytes.size() - pos);
                if (n < 0 && errno == EINTR) continue;
                if (n < 0) fail("read prefix state");
                if (!n) throw FileError(1009, "truncated prefix state");
                pos += static_cast<std::size_t>(n);
            }
        }
    }
    generation = current;
    if (!edit(bytes,unchanged)) return;
    if (bytes.size() > limit) throw FileError(8, "prefix state too large");
    const auto tmp = std::string(name) + "." + std::to_string(arc4random());
    Descriptor fd(openat(dir.get(), tmp.c_str(), safe_open | O_CREAT | O_EXCL | O_WRONLY, 0600));
    if (fd.get() < 0) fail("create temporary prefix state");
    try {
        for (std::size_t pos = 0; pos < bytes.size();) {
            auto n = ::write(fd.get(), bytes.data() + pos, bytes.size() - pos);
            if (n < 0 && errno == EINTR) continue;
            if (n < 0) fail("write prefix state");
            if (!n) throw FileError(112, "short prefix write");
            pos += static_cast<std::size_t>(n);
        }
        if (fsync(fd.get())) fail("sync prefix state");
        const auto published = identify(details(fd.get()));
        if (renameat(dir.get(), tmp.c_str(), dir.get(), file.name.c_str()))
            fail("publish prefix state");
        generation = published;
    } catch (...) {
        unlinkat(dir.get(), tmp.c_str(), 0);
        throw;
    }
}

int Files::pass(const File& file, Passport& passport) const {
    const auto& from = *file.impl_;
    const auto& mode = from.access;
    const bool modes[]{mode.read,mode.write,mode.append,mode.set_times,from.list_directory,from.unbuffered};
    passport = {from.name,from.share->required,from.share->allowed,0};
    for (unsigned i = 0; i < std::size(modes); ++i) passport.modes |= unsigned(modes[i]) << i;
    const int fd = fcntl(from.fd.get(),F_DUPFD_CLOEXEC,8);
    if (fd < 0) fail("duplicate file for another process");
    return fd;
}

std::shared_ptr<File> Files::receive(int descriptor, const Passport& passport) {
    Descriptor fd(descriptor);
    if (fd.get() < 0) throw FileError(6,"missing file descriptor");
    AccessMode mode(0);
    mode.read = passport.modes & 1;
    mode.write = passport.modes & 2;
    mode.append = passport.modes & 4;
    mode.set_times = passport.modes & 8;
    mode.required = passport.required;
    std::lock_guard lock(impl_->mutex);
    auto object = std::make_unique<File::Impl>(std::move(fd),passport.name,mode,true,passport.allowed);
    object->list_directory = passport.modes & 16;
    object->unbuffered = passport.modes & 32;
    object->share->deletion = std::make_shared<Deletion>();
    if (!impl_->lock_domain) impl_->lock_domain = ByteLocks::domain(impl_->drive.get());
    object->locks = std::make_unique<ByteLocks>(impl_->lock_domain,object->share->ino);
    impl_->shares.push_back(object->share);
    return std::shared_ptr<File>(new File(std::move(object)));
}

std::shared_ptr<File> Files::standard_stream(unsigned index) {
    struct stat st{};
    if (index > 2 || fstat(int(index),&st)) throw FileError(6,"no standard stream");
    if (!S_ISREG(st.st_mode)) throw FileError(S_ISCHR(st.st_mode) ? 1 : 6,"standard stream is not a file");
    Descriptor fd(fcntl(int(index),F_DUPFD_CLOEXEC,3));
    if (fd.get() < 0) fail("open standard stream");
    std::lock_guard lock(impl_->mutex);
    auto object = std::make_unique<File::Impl>(std::move(fd),u"",AccessMode(index ? 0x40000000u : 0x80000000u),true,7);
    object->share->deletion = std::make_shared<Deletion>();
    if (!impl_->lock_domain) impl_->lock_domain = ByteLocks::domain(impl_->drive.get());
    object->locks = std::make_unique<ByteLocks>(impl_->lock_domain,object->share->ino);
    return std::shared_ptr<File>(new File(std::move(object)));
}

std::u16string Files::final_name(const File& file) const {
    std::lock_guard lock(impl_->mutex);
    impl_->require_owned(file);
    return impl_->path_of(file.descriptor());
}

std::u16string Files::Impl::path_of(int fd) const {
    // Recover a renamed object's path only if it is still reachable at the
    // same identity from the pinned guest root. No host paths reach the guest.
    std::array<char, PATH_MAX> root{}, path{};
    if (fcntl(drive.get(), F_GETPATH, root.data()) ||
        fcntl(fd, F_GETPATH, path.data())) fail("final handle path");
    const std::string_view prefix(root.data());
    std::string_view relative(path.data());
    if (!relative.starts_with(prefix)) throw FileError(5, "file outside guest root");
    relative.remove_prefix(prefix.size());
    if ((!relative.empty() && relative.front() != '/') || relative.find('\\') != relative.npos)
        throw FileError(5, "invalid final path");
    const auto name = relative.empty() ? std::u16string(u"C:\\") : full_name(resolve(utf16(relative), {}));
    const auto pinned = details(fd);
    const auto where = locate(name,true);
    if (!where.leaf.exists || where.leaf.status.st_ino != pinned.st_ino ||
        where.leaf.status.st_dev != pinned.st_dev) throw FileError(5, "final handle changed");
    return name;
}

std::u16string Files::absolute(std::u16string_view path) const {
    if (null_device(path)) return std::u16string(null_device_path);
    std::lock_guard lock(impl_->mutex);
    return full_name(resolve(path, impl_->cwd));
}

std::u16string Files::full_path(std::u16string_view path) const {
    std::lock_guard lock(impl_->mutex);
    return lexical_path(path,full_name(impl_->cwd));
}

std::u16string Files::current_directory() const {
    std::lock_guard lock(impl_->mutex);
    return full_name(impl_->cwd);
}

void Files::set_current_directory(std::u16string_view path) {
    std::lock_guard lock(impl_->mutex);
    auto parts = resolve(path, impl_->cwd);
    impl_->walk(parts);
    impl_->cwd = std::move(parts);
}

} // namespace transmute::win64
