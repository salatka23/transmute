#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace transmute::win64 {

namespace darwin { class Child; class DirectoryObserver; class Identifiers; class PipeDirectory; class Shared; }

struct FileError : std::runtime_error {
    unsigned code; // Win32 last-error value
    FileError(unsigned code, const char* operation);
};

// Explicit-length conversions, including embedded NUL. Ill-formed sequences
// fail with ERROR_NO_UNICODE_TRANSLATION. Paths reject embedded NUL separately.
std::string utf8(std::u16string_view text);
std::u16string utf16(std::string_view text);
std::u16string fold_case(std::u16string_view text);

struct FileInfo {
    std::u16string name;
    std::uint32_t attributes{};
    std::uint64_t size{};
    std::uint64_t creation_time{}, access_time{}, write_time{}; // FILETIME ticks
    std::uint64_t index{};
    std::uint64_t change_time{}, allocation_size{};
    bool delete_pending{};
};

struct PendingMoves {
    std::size_t applied{}, missing{}, failed{};
    unsigned first_error{};
};

struct FileSpace {
    static constexpr std::uint32_t sector_size = 512; // guest logical sector, independent of host page size
    std::uint64_t available{}, total{}, free{};
    std::uint32_t allocation_unit{};
};

class ByteLocks;
struct FileCopy;

class File {
public:
    ~File();
    File(const File&) = delete;
    File& operator=(const File&) = delete;

    std::size_t read(void* data, std::size_t size);
    std::size_t write(const void* data, std::size_t size);
    std::size_t read_at(void* data, std::size_t size, std::uint64_t offset);
    std::size_t write_at(const void* data, std::size_t size, std::uint64_t offset);
    std::uint64_t seek(std::int64_t distance, unsigned origin);
    std::uint64_t size() const;
    FileInfo info() const;
    bool existed() const; // CREATE_ALWAYS / OPEN_ALWAYS last-error handling
    ByteLocks& byte_locks();
    void cancel_locks() noexcept;
    void check_io(bool write, bool positioned, std::uint64_t offset, std::uint64_t length);
    void set_size(std::int64_t length);
    void set_allocation(std::int64_t length);
    void truncate(); // SetEndOfFile at current offset
    void flush();
    void set_times(std::uint64_t creation, std::uint64_t access, std::uint64_t write);
    void set_basic(std::uint64_t creation, std::uint64_t access, std::uint64_t write,
                   std::uint64_t change, std::uint32_t attributes);

private:
    friend class Files;
    friend class darwin::Child;
    friend class darwin::DirectoryObserver;
    int descriptor() const noexcept;
    struct Impl;
    explicit File(std::unique_ptr<Impl>);
    std::unique_ptr<Impl> impl_;
};

// C:\ names the supplied host directory. The working directory and open
// file table belong to this guest process, independent of Darwin's cwd.
class Files {
public:
    static constexpr std::u16string_view volume_guid = u"Volume{5452414e-534d-5554-4500-000000000001}";
    // Extra NT create semantics. An optional root is a pinned guest directory
    // handle, never a host path or the process's current working directory.
    struct NativeOpen {
        const File* root{};
        bool directory{}, non_directory{}, supersede{};
        std::uint64_t allocation{};
    };
    explicit Files(const std::filesystem::path& prefix);
    bool created_prefix() const;
    ~Files();
    Files(const Files&) = delete;
    Files& operator=(const Files&) = delete;

    std::shared_ptr<File> open(std::u16string_view path, std::uint32_t access,
                               std::uint32_t share, std::uint32_t disposition, std::uint32_t flags = 0,
                               const NativeOpen* native = nullptr);
    FileInfo info(std::u16string_view path) const;
    // An open file on its way between processes. The descriptor shares its
    // position; the caller of pass() closes it, receive() takes it.
    struct Passport { std::u16string name; std::uint32_t required{}, allowed{}, modes{}; };
    int pass(const File& file, Passport& passport) const;
    std::shared_ptr<File> receive(int descriptor, const Passport& passport);
    // The regular file the host attached to a standard stream (0 to 2). It
    // shares the stream's position. Other kinds of stream are not files.
    std::shared_ptr<File> standard_stream(unsigned index);
    FileSpace space() const;
    // The entries "." and ".." come first where the caller asks for them.
    std::vector<FileInfo> find(std::u16string_view pattern, bool dots = false) const;
    std::vector<FileInfo> find(const File& directory, std::u16string_view pattern) const;
    void move(std::u16string_view from, std::u16string_view to, bool replace = false);
    void rename(const File& object, std::u16string_view name, std::uint32_t flags, const File* root = nullptr);
    // Sharing and pending-delete ownership are local to this Files instance.
    // Separate runners do not yet contribute to the last-close decision.
    void set_disposition(const File& object, std::uint32_t flags);
    // A null MoveFileEx destination is represented by an empty view here.
    // Replaying the prefix queue is explicit and never reboots the host.
    void defer_move(std::u16string_view from, std::u16string_view to, bool replace);
    PendingMoves apply_pending_moves();
    void copy(std::u16string_view from, std::u16string_view to, bool fail_if_exists);
    void copy(const FileCopy& request);
    void replace(std::u16string_view replaced,std::u16string_view replacement,
                 std::u16string_view backup,unsigned flags);
    void remove(std::u16string_view path, bool directory = false);
    void make_directory(std::u16string_view path);
    void set_attributes(std::u16string_view path, std::uint32_t attributes);
    std::u16string absolute(std::u16string_view path) const;
    // NUL (also "C:\\dir\\nul.txt", "\\\\.\\NUL") names the null device;
    // absolute() maps it to null_device_path, which open() accepts.
    static bool null_device(std::u16string_view path);
    static constexpr std::u16string_view null_device_path = u"\\\\.\\NUL";
    // GetFullPathName is lexical: wildcards are kept and nothing is opened.
    std::u16string full_path(std::u16string_view path) const;
    std::u16string final_name(const File& file) const;
    std::u16string current_directory() const;
    void set_current_directory(std::u16string_view path);

private:
    friend class FileSection;
    friend class darwin::DirectoryObserver;
    friend class darwin::Identifiers;
    friend class darwin::PipeDirectory;
    friend class darwin::Shared;
    int state_directory() const;
    // The same file for a section, which only keeps others from forbidding
    // writes while it can write itself.
    std::shared_ptr<File> section_file(const File& file, bool write);
    int section_descriptor(const File& file, bool writable, std::uint64_t& size) const;
    friend class Registry;
    friend class Gui; // Per-prefix virtual display preferences.
    // Darwin directory activity is only a wakeup. Registry notifications
    // are selected by reading the latest committed prefix state.
    class StateWatch {
        struct Impl;
        std::unique_ptr<Impl> impl_;
    public:
        explicit StateWatch(Files&);
        ~StateWatch();
        bool wait();
        void interrupt() noexcept;
    };
    friend class LibraryPaths;
    // Mirror an open application file's sharing policy into the prefix.
    void track_shared(const File& file);
    // Pin the application directory, including inherited child image checks.
    std::unique_ptr<Files> application_directory(const std::filesystem::path& image, int image_fd);
    Files() = default;
    friend class PersistentCache;
    // Serialize a prefix state update between processes. The callback
    // returns true to atomically replace the previous state.
    void update_state(std::string_view name, std::size_t limit,
                      const std::function<bool(std::vector<std::byte>&)>& edit);
    // A nonempty state file is replaced atomically. Only a client holding
    // the corresponding parsed state may supply a nonzero generation.
    struct StateGeneration {
        std::uint64_t inode{}, size{};
        std::int64_t seconds{}, nanos{};
        bool operator==(const StateGeneration&) const = default;
    };
    void update_state(std::string_view name, std::size_t limit, StateGeneration& generation,
                      const std::function<bool(std::vector<std::byte>&,bool unchanged)>& edit);
    std::vector<FileInfo> enumerate_directory(int dir, bool root, std::u16string_view glob, bool dots) const;
    using Path = std::vector<std::u16string>;
    static Path resolve(std::u16string_view path, const Path& cwd, bool pattern = false,
                        bool wildcards = false);
    static std::u16string full_name(const Path& path);
    static bool matches(std::u16string_view pattern, std::u16string_view name);
    static std::u16string lexical_path(std::u16string_view input, std::u16string_view current);
    static std::u16string search_expression(std::u16string pattern, bool final_dot);

    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace transmute::win64
