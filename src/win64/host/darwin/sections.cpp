#include "win64/runtime/sections.hpp"
#include "win64/runtime/files.hpp"
#include "win64/runtime/handle_transfer.hpp"
#include "win64/host/darwin/state_file.hpp"

#include <fcntl.h>
#include <os/lock.h>
#include <sched.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <thread>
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
// These words live in MAP_SHARED files. Use the same lock-free Clang
// operations with every SDK, including libc++ versions before atomic_ref.
static_assert(sizeof(Header) < data_offset && __atomic_always_lock_free(sizeof(Va),nullptr));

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
        value.st_uid != geteuid() || (value.st_mode & 0077)) throw FileError(5, "invalid section metadata");
    return value;
}

bool try_lock(int fd, int operation) {
    for (;;) {
        if (!flock(fd,operation | LOCK_NB)) return true;
        if (errno == EWOULDBLOCK) return false;
        if (errno != EINTR) fail("lock guest section");
    }
}

bool exclusive(int fd) { return try_lock(fd,LOCK_EX); }

Va host_page_size() noexcept {
    static const Va cached = static_cast<Va>(getpagesize());
    return cached;
}

void lock_section(int fd, int operation) {
    if (try_lock(fd,operation)) return;
    // A forged metadata file with an unrelated advisory lock must not
    // hang the host. Normal contention lasts for one guest memory access.
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    for (unsigned attempt = 0; !try_lock(fd,operation); ++attempt) {
        if (attempt < 8) {
#if defined(__aarch64__)
            __builtin_arm_isb(15);
#endif
            if (attempt >= 4) sched_yield();
            continue;
        }
        if (std::chrono::steady_clock::now() > until) throw FileError(33,"section access timeout");
        std::this_thread::sleep_for(std::chrono::microseconds(20));
    }
}

// Serialize lookup, lease acquisition and final unlink with other runners.
// Live references hold shared locks on their own section, not this lock.
struct DirectoryLock {
    Fd fd;
    explicit DirectoryLock(int directory)
        : fd(darwin::open_state_file(directory,"section-lock")) {
        if (checked_file(fd.value,directory).st_size) throw FileError(13,"invalid section lock metadata");
        lock_section(fd.value, LOCK_EX);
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

void* map_pages(int fd, Va offset, Va size, bool writable) {
    const auto access = PROT_READ | (writable ? PROT_WRITE : 0);
    auto* bytes = mmap(nullptr,size,access,MAP_SHARED,fd,static_cast<off_t>(offset));
    if (bytes == MAP_FAILED) fail("map Windows section");
    return bytes;
}

// Coordinate different mappings of the same disk file as well as named and
// anonymous pagefile sections. Each section opens its own descriptor. flock
// releases it even when the previous runner died mid-transaction. The shared
// sequence gives ordinary uncontended reads a syscall-free path.
struct AccessGate final : MemoryFence {
    static constexpr Va signature = 0x31564d4741544554ull;
    struct State { Va signature, sequence; };
    Fd fd;
    Key identity{};
    State* shared{};
    alignas(128) os_unfair_lock local_ = OS_UNFAIR_LOCK_INIT;

    ~AccessGate() override {
        if (shared) munmap(shared, sizeof(State));
    }

    void open(int directory) {
        fd.value = darwin::open_state_file(directory,"section-access");
        const auto info = checked_file(fd.value,directory);
        identity = {static_cast<Va>(info.st_dev),static_cast<Va>(info.st_ino)};
        // Fast path: section-access is already initialized by the first opener.
        // Avoid flock(LOCK_EX) + flock(LOCK_UN) + second fstat on every section open.
        if (info.st_size == static_cast<off_t>(sizeof(State))) {
            auto* mapped = static_cast<State*>(map_pages(fd.value,0,sizeof(State),true));
            if (__atomic_load_n(&mapped->signature,__ATOMIC_ACQUIRE) == signature) {
                shared = mapped;
                return;
            }
            munmap(mapped, sizeof(State));
        } else if (info.st_size != 0) {
            throw FileError(13,"invalid section access metadata");
        }
        lock_section(fd.value,LOCK_EX);
        const auto current = checked_file(fd.value,directory);
        if (!current.st_size) {
            const State initial{signature,0};
            if (pwrite(fd.value,&initial,sizeof initial,0) != sizeof initial) fail("initialize section access");
        } else if (current.st_size != static_cast<off_t>(sizeof(State))) {
            throw FileError(13,"invalid section access metadata");
        }
        shared = static_cast<State*>(map_pages(fd.value,0,sizeof(State),true));
        if (__atomic_load_n(&shared->signature,__ATOMIC_ACQUIRE) != signature)
            throw FileError(13,"invalid section access signature");
        if (flock(fd.value,LOCK_UN)) fail("release section access metadata");
    }

    Key key() const noexcept override { return identity; }

    Va stamp() const noexcept override {
        return __atomic_load_n(&shared->sequence,__ATOMIC_ACQUIRE);
    }

    void lock() override {
        os_unfair_lock_lock(&local_);
        try {
            lock_section(fd.value,LOCK_EX);
        } catch (...) {
            os_unfair_lock_unlock(&local_);
            throw;
        }
        // An odd value can remain after an abrupt process exit. The held
        // exclusive lease proves that no active writer owns it any longer.
        __atomic_fetch_or(&shared->sequence,1,__ATOMIC_ACQ_REL);
    }

    void unlock() noexcept override {
        __atomic_fetch_add(&shared->sequence,1,__ATOMIC_RELEASE);
        while (flock(fd.value,LOCK_UN) && errno == EINTR) {}
        os_unfair_lock_unlock(&local_);
    }
};

} // namespace

struct FileSection::Impl {
    AccessGate gate;
    Va size{};
    unsigned protection{}, attributes{};
    std::shared_ptr<File> file;
    ImageLayout::Ptr layout;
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

    Va* version() noexcept {
        return header ? &header->revision : &local_revision;
    }
};

struct FileSection::View final : MemoryView {
    Ptr owner;
    std::span<std::byte> mapped;
    // A Windows page offset may start inside a host page: the bytes before
    // the view that had to be mapped with it.
    std::size_t lead{};
    bool private_copy{};

    ~View() override {
        if (!mapped.empty()) munmap(mapped.data()-lead,mapped.size()+lead);
    }
    std::span<std::byte> bytes() const noexcept override { return mapped; }
    MemoryFence& fence() const noexcept override { return owner->impl_->gate; }
    bool copy_on_write() const noexcept override { return private_copy; }
    Va revision() const noexcept override {
        return __atomic_load_n(owner->impl_->version(),__ATOMIC_ACQUIRE);
    }
    void changed() noexcept override {
        if (!private_copy) __atomic_fetch_add(owner->impl_->version(),1,__ATOMIC_RELEASE);
    }
    void flush(std::size_t offset, std::size_t length) override {
        if (offset >= mapped.size() || length > mapped.size()-offset)
            throw FileError(87, "invalid flush range");
        if (private_copy || !owner->impl_->file) return;
        if (!length) length = mapped.size() - offset;
        offset += lead;
        const auto start = offset - offset % static_cast<std::size_t>(host_page_size());
        if (msync(mapped.data()-lead+start, offset-start+length, MS_SYNC)) fail("flush Windows view");
    }
};

FileSection::FileSection() : impl_(std::make_unique<Impl>()) {}
FileSection::~FileSection() = default;

Va FileSection::size() const { return impl_->size; }
unsigned FileSection::protection() const { return impl_->protection; }
bool FileSection::of_file() const { return bool(impl_->file); }
const ImageLayout::Ptr& FileSection::layout() const { return impl_->layout; }
unsigned FileSection::attributes() const { return impl_->attributes; }
void FileSection::attributes(unsigned value) { impl_->attributes = value; }
std::shared_ptr<File> FileSection::file() const { return impl_->file; }

FileSection::Ptr FileSection::disk(Files& files, std::shared_ptr<File> file, Va size, unsigned protection) {
    if (size > maximum) throw FileError(8, "section too large");
    // PAGE_EXECUTE_READ and PAGE_EXECUTE_WRITECOPY views never write the
    // file, like PAGE_READONLY and PAGE_WRITECOPY. A writable executable
    // file section is not offered.
    if (protection != 2 && protection != 4 && protection != 8 && protection != 0x20 && protection != 0x80)
        throw FileError(50, "writable executable disk sections unavailable");
    auto section = Ptr(new FileSection);
    auto& p = *section->impl_;
    Fd directory(files.state_directory());
    p.gate.open(directory.value);
    p.storage.value = files.section_descriptor(*file,protection == 4,size);
    if (size > maximum) throw FileError(8, "section too large");
    // The section outlives the handle, but not the handle's sharing.
    p.file = files.section_file(*file,protection == 4);
    p.size = size;
    p.protection = protection;
    return section;
}

FileSection::Ptr FileSection::image(Files& files, std::shared_ptr<File> file, Va size, unsigned protection) {
    auto layout = ImageLayout::read(*file);
    if (size > layout->size()) throw FileError(8,"section larger than its image");
    auto section = disk(files,std::move(file),0,protection == 4 || protection == 0x40 ? 2 : protection);
    auto& p = *section->impl_;
    p.size = size ? size : layout->size();
    p.layout = std::move(layout);
    return section;
}

FileSection::Ptr FileSection::pagefile(Files& files, std::u16string_view name, Va size,
                                       unsigned protection, bool create, bool& existing) {
    if (name.size() >= 260 || (!create && name.empty())) throw FileError(87,"invalid section name");
    auto valid_protection = [](unsigned value) {
        return value == 2 || value == 4 || value == 8 || value == 0x20 || value == 0x40 || value == 0x80;
    };
    if (create && !valid_protection(protection)) throw FileError(87,"invalid section protection");
    if (size > maximum) throw FileError(8,"section too large");
    auto section = Ptr(new FileSection);
    auto& p = *section->impl_;
    p.directory.value = files.state_directory();
    const auto dir = p.directory.value;
    DirectoryLock guard(dir);
    p.gate.open(dir);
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
                !info.size || info.size > maximum || !valid_protection(info.protection) ||
                st.st_size != static_cast<off_t>(data_offset+round_pages(info.size)) ||
                info.units != name.size() || !std::equal(name.begin(),name.end(),info.name))
                throw FileError(13,"invalid or colliding guest section");
            if (exclusive(fd)) {
                // All owners exited before unlinking, e.g. a terminated child.
                if (unlinkat(dir,leaf.c_str(),0)) fail("remove stale guest section");
                close(fd);
                fd = -1;
            } else {
                lock_section(fd,LOCK_SH);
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
            lock_section(fd,LOCK_SH);
            p.header = static_cast<Header*>(map_pages(fd,0,data_offset,true));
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
        p.header = static_cast<Header*>(map_pages(fd,0,data_offset,true));
    }
    if (!name.empty()) p.leaf = leaf;
    return section;
}

void FileSection::pass(Files& files, Transfer& out) const {
    const auto& p = *impl_;
    out.kind = Transfer::Kind::section;
    out.put(p.size);
    out.put(p.protection);
    out.put(p.attributes);
    out.put(static_cast<std::uint8_t>(p.file ? 1 : 0));
    if (p.leaf.empty()) {
        const int copy = fcntl(p.storage.value,F_DUPFD_CLOEXEC,8);
        if (copy < 0) fail("duplicate section");
        out.fds.add(copy);
        out.put(std::u16string_view{});
        if (!p.file) return;
        Files::Passport passport;
        out.fds.add(files.pass(*p.file,passport));
        out.put(passport.name);
        out.put(passport.required);
        out.put(passport.allowed);
        out.put(passport.modes);
        return;
    }
    // The name goes with the last lease, so the receiver needs its own.
    DirectoryLock guard(p.directory.value);
    const int opened = openat(p.directory.value,p.leaf.c_str(),safe_open);
    if (opened < 0) fail("share named section");
    out.fds.add(opened);
    lock_section(opened,LOCK_SH);
    out.put(utf16(p.leaf));
}

FileSection::Ptr FileSection::receive(Files& files, Transfer& from) {
    Transfer::Reader in(from);
    auto section = Ptr(new FileSection);
    auto& p = *section->impl_;
    p.size = in.next<Va>();
    p.protection = in.next<unsigned>();
    p.attributes = in.next<unsigned>();
    const bool disk = in.next<std::uint8_t>();
    p.leaf = utf8(in.text());
    p.directory.value = files.state_directory();
    p.gate.open(p.directory.value);
    p.storage.value = from.fds.take(0);
    if (p.storage.value < 0) throw FileError(6,"missing section storage");
    if (disk) {
        Files::Passport passport;
        passport.name = in.text();
        passport.required = in.next<unsigned>();
        passport.allowed = in.next<unsigned>();
        passport.modes = in.next<unsigned>();
        p.file = files.receive(from.fds.take(1),passport);
        if (p.attributes & 0x01000000) p.layout = ImageLayout::read(*p.file); // SEC_IMAGE
    } else p.header = static_cast<Header*>(map_pages(p.storage.value,0,data_offset,true));
    return section;
}

std::shared_ptr<MemoryView> FileSection::view(Va offset, Va length, unsigned rights, bool copy) {
    if (!length || offset >= size() || length > size()-offset || offset % 4096)
        throw FileError(87,"invalid section extent");
    auto view = std::make_shared<View>();
    view->owner = shared_from_this();
    view->private_copy = copy;
    const auto bytes = round_pages(length);
    view->lead = offset % host_page_size();
    const auto pos = (impl_->file ? 0 : data_offset) + offset - view->lead;
    // Darwin MAP_PRIVATE would detach an entire 16 KiB host page. Memory
    // implements FILE_MAP_COPY with sparse private 4 KiB guest pages instead.
    auto* address = map_pages(impl_->storage.value,pos,bytes+view->lead,!copy && (rights & Write));
    view->mapped = {static_cast<std::byte*>(address)+view->lead, static_cast<std::size_t>(bytes)};
    return view;
}

} // namespace transmute::win64
