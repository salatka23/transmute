#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace transmute::win64 {

enum class ObjectType : std::uint8_t {
    None, Directory, SymbolicLink, Event, Mutant, Semaphore, Timer, KeyedEvent, Section, IoCompletion, Job,
    Debug, Reserve, Thread, Process, Token, Key, Device
};
std::u16string_view object_type_name(ObjectType type);

namespace nt {
constexpr std::uint32_t exists = 0x40000000, access_violation = 0xc0000005, invalid_handle = 0xc0000008,
    invalid_parameter = 0xc000000d, denied = 0xc0000022, type_mismatch = 0xc0000024, name_invalid = 0xc0000033,
    name_missing = 0xc0000034, collision = 0xc0000035, path_missing = 0xc000003a, path_syntax = 0xc000003b;
}

// The NT object namespace of this process: a tree of directories whose
// names lead to kernel objects. Win32 names live in the BaseNamedObjects
// directory of the session, as on Windows. Objects are named while a handle
// or a permanent mark keeps them alive.
class ObjectNames {
public:
    ObjectNames();

    struct Found {
        std::uint32_t status{};  // 0, or the NTSTATUS of a bad path
        std::u16string path;     // of the object, or where it would be
        ObjectType type{ObjectType::None}; // None: no such object
        std::shared_ptr<void> object;
        std::u16string target;   // of a symbolic link
    };
    // `root` is a directory's path, or empty for an absolute name. A final
    // symbolic link is followed unless `open_link` is set.
    // Looks a full path up among the objects of other processes. The result
    // has a type only when there is one, and its true path.
    using Foreign = std::function<Found(const std::u16string& path, bool insensitive)>;
    void bind_foreign(Foreign foreign);
    Found find(std::u16string_view root, std::u16string_view name, bool insensitive, bool open_link = false);
    // Win32 names: relative to the session's directory, case-sensitive.
    Found find_win32(std::u16string_view name) { return find(session_directory,name,false); }
    // False when the path is taken.
    bool insert(const std::u16string& path, ObjectType type, const std::shared_ptr<void>& object,
                std::u16string target = {});
    // Keep a name without handles, or let it go with the last one.
    void permanent(const std::u16string& path, bool keep);

    std::u16string link_target(const std::u16string& path);
    // The name of an object, or empty.
    std::u16string path_of(const std::shared_ptr<void>& object);

    struct Child { std::u16string name; ObjectType type; };
    std::vector<Child> children(const std::u16string& directory);
    static constexpr std::u16string_view session_directory = u"\\Sessions\\1\\BaseNamedObjects";
    // The Win32 error CreateEvent and the like report for a status.
    static unsigned win32_error(std::uint32_t status);

private:
    struct Entry {
        ObjectType type;
        std::weak_ptr<void> object;
        std::shared_ptr<void> keep;
        std::u16string target;
    };
    std::mutex mutex_;
    std::map<std::u16string,Entry> entries_; // by full path
    Foreign foreign_;

    std::map<std::u16string,Entry>::iterator child(const std::u16string& directory, std::u16string_view name,
                                                   bool insensitive);
};

} // namespace transmute::win64
