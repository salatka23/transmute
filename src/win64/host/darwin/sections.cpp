#include "win64/runtime/sections.hpp"
#include "win64/runtime/files.hpp"

#include <fcntl.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <utility>

namespace transmute::win64 {
namespace {

constexpr Va data_offset = 65536;
constexpr Va magic = 0x3150414d54524e54ull;
constexpr Va maximum = Va{1} << 40;
constexpr int safe_open = O_RDWR | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC;
constexpr Va round_pages(Va n) { return (n + page_size - 1) & ~(page_size - 1); }

// This header is private to the prefix. It is never mapped into guest memory.
// A shared revision invalidates translated code through any writable alias.
struct Header {
    Va signature, size, revision;
    unsigned protection, units;
    char16_t name[260];
};
static_assert(sizeof(Header) < data_offset && std::atomic_ref<Va>::is_always_lock_free);

struct Fd {
    int value{-1};
    Fd() = default;
    explicit Fd(int value) : value(value) {}
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
    ~Fd() { if (value >= 0) close(value); }
};

[[noreturn]] void fail(const char* operation) {
    unsigned code = 31;
    if (errno == ENOENT) code = 2;
    else if (errno == EACCES || errno == EPERM || errno == ELOOP) code = 5;
    else if (errno == ENOSPC || errno == EDQUOT) code = 112;
    else if (errno == ENOMEM || errno == EFBIG) code = 8;
    else if (errno == EMFILE || errno == ENFILE) code = 4;
    throw FileError(code, operation);
}

struct stat checked_file(int fd, int directory) {
    struct stat value{}, root{};
    if (fd < 0 || fstat(fd, &value) || fstat(directory, &root)) fail("section metadata");
    if (!S_ISREG(value.st_mode) || value.st_nlink != 1 || value.st_dev != root.st_dev ||
        value.st_uid != geteuid()) throw FileError(5, "invalid section metadata");
    return value;
}

void lock(int fd, int operation) {
    while (flock(fd, operation)) if (errno != EINTR) fail("lock guest section");
}

bool exclusive(int fd) {
    for (;;) {
        if (!flock(fd, LOCK_EX | LOCK_NB)) return true;
        if (errno == EWOULDBLOCK) return false;
        if (errno != EINTR) fail("probe section lifetime");
    }
}

// Serialize lookup, lease acquisition and final unlink with other runners.
// Live references hold shared locks on their own section, not this lock.
struct DirectoryLock {
    Fd fd;
    explicit DirectoryLock(int directory)
        : fd(openat(directory, "section-lock", safe_open | O_CREAT, 0600)) {
        checked_file(fd.value, directory);
        lock(fd.value, LOCK_EX);
    }
};

std::string leaf_name(std::u16string_view name) {
    Va id = 14695981039346656037ull;
    for (auto unit : name) id = (id ^ unit) * 1099511628211ull;
    // The full, case-sensitive name is compared before opening the object.
    // The hash only selects a candidate metadata file.
    if (name.empty()) arc4random_buf(&id, sizeof id);
    char path[40];
    std::snprintf(path, sizeof path, "section-%c-%016llx", name.empty() ? 'u' : 'n', id);
    return path;
}

void* map_pages(int fd, Va offset, Va size, bool writable, bool copy) {
    const auto access = PROT_READ | (writable ? PROT_WRITE : 0);
    auto* bytes = mmap(nullptr,size,access,copy ? MAP_PRIVATE : MAP_SHARED,fd,static_cast<off_t>(offset));
    if (bytes == MAP_FAILED) fail("map Windows section");
    return bytes;
}

} // namespace

struct FileSection::Impl {
    Va size{};
    unsigned protection{};
    std::shared_ptr<File> file;
    Fd directory, storage;
    std::string leaf;
    Header* header{};
    Va local_revision{};

    ~Impl() {
        if (header) munmap(header, data_offset);
        if (leaf.empty() || storage.value < 0) return;
        try {
            DirectoryLock guard(directory.value);
            if (!exclusive(storage.value)) return;
            struct stat current{};
            if (fstatat(directory.value,leaf.c_str(),&current,AT_SYMLINK_NOFOLLOW)) return;
            const auto pinned = checked_file(storage.value,directory.value);
            if (pinned.st_ino == current.st_ino && pinned.st_dev == current.st_dev)
                unlinkat(directory.value,leaf.c_str(),0);
        } catch (const FileError&) {
            // A stale lease is recognized and retired by the next opener.
        }
    }

    std::atomic_ref<Va> version() noexcept {
        return std::atomic_ref<Va>(header ? header->revision : local_revision);
    }
};

struct FileSection::View final : MemoryView {
    Ptr owner;
    std::span<std::byte> mapped;
    bool private_copy{};

    ~View() override {
        if (!mapped.empty()) munmap(mapped.data(),mapped.size());
    }
    std::span<std::byte> bytes() const noexcept override { return mapped; }
    Va revision() const noexcept override {
        return owner->impl_->version().load(std::memory_order_acquire);
    }
    void changed() noexcept override {
        if (!private_copy) owner->impl_->version().fetch_add(1,std::memory_order_release);
    }
    void flush(std::size_t offset, std::size_t length) override {
        if (offset >= mapped.size() || length > mapped.size()-offset)
            throw FileError(87, "invalid flush range");
        if (private_copy || !owner->impl_->file) return;
        if (!length) length = mapped.size() - offset;
        const auto start = offset - offset % static_cast<std::size_t>(getpagesize());
        if (msync(mapped.data()+start, offset-start+length, MS_SYNC)) fail("flush Windows view");
    }
};

FileSection::FileSection() : impl_(std::make_unique<Impl>()) {}
FileSection::~FileSection() = default;

Va FileSection::size() const { return impl_->size; }
unsigned FileSection::protection() const { return impl_->protection; }

FileSection::Ptr FileSection::disk(Files& files, std::shared_ptr<File> file, Va size, unsigned protection) {
    if (size > maximum) throw FileError(8, "section too large");
    if (protection != 2 && protection != 4 && protection != 8)
        throw FileError(50, "executable disk sections unavailable");
    auto section = Ptr(new FileSection);
    auto& p = *section->impl_;
    p.storage.value = files.section_descriptor(*file,protection == 4,size);
    if (size > maximum) throw FileError(8, "section too large");
    p.file = std::move(file);
    p.size = size;
    p.protection = protection;
    return section;
}

FileSection::Ptr FileSection::pagefile(Files& files, std::u16string_view name, Va size,
                                       unsigned protection, bool create, bool& existing) {
    if (name.size() >= 260 || (!create && name.empty())) throw FileError(87,"invalid section name");
    if (size > maximum) throw FileError(8,"section too large");
    auto section = Ptr(new FileSection);
    auto& p = *section->impl_;
    p.directory.value = files.state_directory();
    const auto dir = p.directory.value;
    DirectoryLock guard(dir);
    const auto leaf = leaf_name(name);
    existing = false;
    auto& fd = p.storage.value;
    if (!name.empty()) {
        fd = openat(dir,leaf.c_str(),safe_open);
        if (fd < 0 && errno != ENOENT) fail("open guest section");
        if (fd >= 0) {
            const auto st = checked_file(fd,dir);
            Header info{};
            if (pread(fd,&info,sizeof info,0) != sizeof info || info.signature != magic ||
                !info.size || info.size > maximum || st.st_size != static_cast<off_t>(data_offset+round_pages(info.size)) ||
                info.units != name.size() || !std::equal(name.begin(),name.end(),info.name))
                throw FileError(13,"invalid or colliding guest section");
            if (exclusive(fd)) {
                // All owners exited before unlinking, e.g. a terminated child.
                if (unlinkat(dir,leaf.c_str(),0)) fail("remove stale guest section");
                close(fd);
                fd = -1;
            } else {
                lock(fd,LOCK_SH);
                p.size = info.size;
                p.protection = info.protection;
                existing = true;
            }
        }
    }
    if (!existing) {
        if (!create) throw FileError(2,"named guest section not found");
        if (!size) throw FileError(87,"empty anonymous section");
        fd = openat(dir,leaf.c_str(),safe_open | O_CREAT | O_EXCL,0600);
        if (fd < 0) fail("create guest section");
        try {
            checked_file(fd,dir);
            if (ftruncate(fd,static_cast<off_t>(data_offset+round_pages(size)))) fail("size guest section");
            lock(fd,LOCK_SH);
            p.header = static_cast<Header*>(map_pages(fd,0,data_offset,true,false));
            Header info{magic,size,0,protection,static_cast<unsigned>(name.size()),{}};
            std::copy(name.begin(),name.end(),info.name);
            std::memcpy(p.header,&info,sizeof info);
            p.size = size;
            p.protection = protection;
        } catch (...) {
            unlinkat(dir,leaf.c_str(),0);
            throw;
        }
        if (name.empty() && unlinkat(dir,leaf.c_str(),0)) fail("unlink anonymous section");
    } else {
        p.header = static_cast<Header*>(map_pages(fd,0,data_offset,true,false));
    }
    if (!name.empty()) p.leaf = leaf;
    return section;
}

std::shared_ptr<MemoryView> FileSection::view(Va offset, Va length, unsigned rights, bool copy) {
    if (!length || offset >= size() || length > size()-offset || offset % 65536)
        throw FileError(87,"invalid section extent");
    auto view = std::make_shared<View>();
    view->owner = shared_from_this();
    view->private_copy = copy;
    const auto bytes = round_pages(length);
    const auto pos = (impl_->file ? 0 : data_offset) + offset;
    auto* address = map_pages(impl_->storage.value,pos,bytes,rights & Write,copy);
    view->mapped = {static_cast<std::byte*>(address), static_cast<std::size_t>(bytes)};
    return view;
}

} // namespace transmute::win64
