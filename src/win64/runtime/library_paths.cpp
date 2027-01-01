#include "win64/runtime/library_paths.hpp"
#include "win64/runtime/assembly.hpp"
#include "win64/abi/call.hpp"
#include "win64/host/darwin/process.hpp"
#include "win64/runtime/files.hpp"

#include <unistd.h>

#include <algorithm>
#include <map>
#include <mutex>

namespace transmute::win64 {
namespace {

constexpr unsigned dll_load_dir = 0x100, app_dir = 0x200, user_dirs = 0x400, system32 = 0x800;
constexpr unsigned default_dirs = 0x1000, search_dirs = app_dir | user_dirs | system32;
constexpr unsigned allowed_default = default_dirs | search_dirs;
// LOAD_WITH_ALTERED_SEARCH_PATH: an absolute path is loaded as named. It
// cannot be combined with the LOAD_LIBRARY_SEARCH_* flags.
constexpr unsigned altered_search = 8;

bool local_absolute(std::u16string_view text) {
    return text.size() >= 2 && (text[0] == u'C' || text[0] == u'c') && text[1] == u':' &&
           (text.size() == 2 || text[2] == u'\\' || text[2] == u'/');
}

std::u16string join(std::u16string directory, std::u16string_view name) {
    if (!directory.empty() && directory.back() != u'\\') directory += u'\\';
    directory += name;
    return directory;
}

std::vector<std::uint8_t> read_bytes(File& file) {
    const auto n = file.size();
    if (!n || n > (1ull << 30)) throw FileError(193, "invalid PE file size");
    std::vector<std::uint8_t> bytes(n);
    for (Va pos = 0; pos < n;) {
        const auto loaded = file.read(bytes.data() + pos, n - pos);
        if (!loaded) throw FileError(193, "truncated PE file");
        pos += loaded;
    }
    return bytes;
}

template<class T>
Va put_directory(Call& c, Va output, unsigned capacity, const std::basic_string<T>& text) {
    if (text.size() >= capacity) return text.empty() ? 0 : text.size() + 1;
    if (!output) throw FileError(87, "missing output buffer");
    c.memory.write(output, text.c_str(), (text.size()+1) * sizeof(T));
    return text.size();
}

} // namespace

struct LibraryPaths::Impl {
    Files& files;
    std::unique_ptr<Files> application;
    assembly::Redirects redirects;
    std::u16string app_path;
    std::optional<std::u16string> directory;
    std::map<Va, std::u16string> extra;
    Va next_cookie = 0x51000000;
    unsigned defaults{};
    std::mutex mutex;

    explicit Impl(Files& fs) : files(fs) {}

    std::u16string canonical(std::u16string_view path) const {
        // The parent of the virtual image C:\name.exe is often passed to
        // directory APIs with its trailing separator removed.
        if (path.size() == 2 && local_absolute(path)) return u"C:\\";
        return files.absolute(path);
    }

    struct Source {
        std::shared_ptr<File> file;
        std::u16string path;
    };

    std::optional<Source> open(Files& root, std::u16string_view name, unsigned mode) const {
        std::shared_ptr<File> file;
        try {
            // A plain datafile permits writers. Exclusive and image views
            // retain read sharing only, including via the prefix alias.
            file = root.open(name,0x80000000u,mode == as_datafile ? 7 : 1,3);
        } catch (const FileError& e) {
            if (e.code == 2 || e.code == 3) return std::nullopt;
            throw;
        }
        auto path = root.final_name(*file);
        if (&root == application.get()) {
            files.track_shared(*file);
            path = join(app_path,path.substr(3));
        }
        return Source{std::move(file),std::move(path)};
    }

    std::optional<Source> lookup(std::u16string_view dir, std::u16string_view name, unsigned mode) const {
        const auto resolved = canonical(dir);
        if (application && fold_case(resolved) == fold_case(app_path)) {
            if (auto result = open(*application,join(u"C:\\",name),mode)) return result;
        }
        return open(files,join(resolved,name),mode);
    }

    std::optional<Source> find(std::u16string name, unsigned flags, unsigned mode, const Beside& beside) const {
        // DONT_RESOLVE_DLL_REFERENCES, LOAD_IGNORE_CODE_AUTHZ_LEVEL,
        // LOAD_LIBRARY_REQUIRE_SIGNED_TARGET and LOAD_LIBRARY_SAFE_CURRENT_DIRS
        // do not change where the file is found.
        flags &= ~(0x1u | 0x10u | 0x80u | 0x2000u);
        if (flags == altered_search) flags = 0;
        if (name.empty() || (flags & ~(allowed_default | dll_load_dir))) return std::nullopt;
        if ((flags & dll_load_dir) && !local_absolute(name)) return std::nullopt;
        const auto separator = name.find_last_of(u"\\/:");
        if (name.substr(separator + 1).find(u'.') == name.npos) name += u".dll";
        if (separator != name.npos) {
            const auto full = files.absolute(name);
            const auto at = full.find_last_of(u'\\');
            return lookup(full.substr(0, at), full.substr(at+1), mode);
        }

        // The activation context redirects exact basenames before the
        // normal DLL search. Explicit paths bypass private assembly lookup.
        if (auto match = redirects.find(fold_case(name)); match != redirects.end()) {
            if (!application || match->second.empty()) return std::nullopt;
            return open(*application, match->second, mode);
        }

        if (!flags) flags = defaults;
        const bool legacy = !flags;
        if (legacy || (flags & default_dirs)) flags |= search_dirs;
        if (!beside.directory.empty())
            if (auto value = lookup(beside.directory, name, mode)) return value;
        if ((flags & app_dir) && application && !beside.replaces_application)
            if (auto value = open(*application, name, mode)) return value;
        if (flags & user_dirs) {
            if (directory && !directory->empty())
                if (auto value = lookup(*directory, name, mode)) return value;
            for (const auto& [cookie, path] : extra)
                if (auto value = lookup(path, name, mode)) return value;
        }
        if (flags & system32)
            if (auto value = open(files, join(u"C:\\Windows\\System32", name), mode)) return value;
        if (legacy && !directory) return open(files, name, mode);
        return std::nullopt;
    }

    Va call(std::string_view name, Call& c) {
        const bool wide = name.ends_with('W');
        if (name == "SetDllDirectoryA" || name == "SetDllDirectoryW") {
            if (!c.arg(0)) directory.reset();
            else {
                auto path = wide ? c.wide(c.arg(0)) : utf16(c.narrow(c.arg(0)));
                if (!path.empty()) canonical(path);
                directory = std::move(path);
            }
            return 1;
        }
        if (name == "GetDllDirectoryA" || name == "GetDllDirectoryW") {
            const auto path = directory.value_or(u"");
            if (wide) return put_directory(c, c.arg(1), c.arg(0), path);
            return put_directory(c, c.arg(1), c.arg(0), utf8(path));
        }
        if (name == "SetDefaultDllDirectories") {
            const auto flags = static_cast<unsigned>(c.arg(0));
            if (!flags || (flags & ~allowed_default)) throw FileError(87, "invalid DLL search flags");
            defaults = flags;
            return 1;
        }
        if (name == "AddDllDirectory") {
            if (!c.arg(0)) throw FileError(87, "missing DLL search path");
            const auto path = c.wide(c.arg(0));
            if (!local_absolute(path)) throw FileError(87, "relative DLL search path");
            const auto normalized = canonical(path);
            if (!(files.info(normalized).attributes & 0x10)) throw FileError(3, "missing DLL directory");
            if (extra.size() >= 1024) throw FileError(8, "too many DLL directories");
            const auto cookie = next_cookie++;
            extra.emplace(cookie, normalized);
            return cookie;
        }
        if (name == "RemoveDllDirectory") {
            if (!extra.erase(c.arg(0))) throw FileError(87, "bad DLL directory cookie");
            return 1;
        }
        throw FileError(87, "unknown library directory operation");
    }
};

LibraryPaths::LibraryPaths(Files& files) : impl_(std::make_unique<Impl>(files)) {}
LibraryPaths::~LibraryPaths() = default;

void LibraryPaths::initialize(std::u16string_view image_name, const std::filesystem::path& host_image) {
    std::lock_guard lock(impl_->mutex);
    impl_->app_path = impl_->canonical(image_name.substr(0, image_name.find_last_of(u'\\')));
    impl_->application.reset();
    impl_->redirects.clear();
    try {
        impl_->application = impl_->files.application_directory(host_image, darwin::inherited_image_descriptor());
    } catch (const FileError&) {
        // No trusted application directory. Keep prefix-only search available.
    }
}

bool LibraryPaths::manifest(const Memory& memory, Va base, PeDirectory resources) {
    std::lock_guard lock(impl_->mutex);
    bool elevated{};
    impl_->redirects = assembly::discover(impl_->application.get(),memory,base,resources,elevated);
    return elevated;
}

bool LibraryPaths::supports(std::string_view name) {
    static constexpr std::string_view names[]{
        "SetDllDirectoryW", "SetDllDirectoryA", "GetDllDirectoryW", "GetDllDirectoryA",
        "AddDllDirectory", "RemoveDllDirectory", "SetDefaultDllDirectories"};
    return std::find(std::begin(names), std::end(names), name) != std::end(names);
}

std::optional<Va> LibraryPaths::dispatch(std::string_view name, Call& call) {
    if (!supports(name)) return std::nullopt;
    std::lock_guard lock(impl_->mutex);
    try { return impl_->call(name, call); }
    catch (const FileError& e) { call.error(e.code); return 0; }
    catch (const MemoryFault&) { call.error(998); return 0; }
}

LibraryPaths::Beside LibraryPaths::beside(std::string_view requested, std::u16string_view found, unsigned flags) {
    // A plain name says nothing about where the library is.
    if (!(flags & (altered_search | dll_load_dir)) || requested.find_first_of("\\/:") == requested.npos) return {};
    auto end = found.find_last_of(u'\\');
    if (end == found.npos) return {};
    if (end == 2) ++end; // the root keeps its separator
    return {std::u16string(found.substr(0, end)), (flags & altered_search) != 0};
}

std::optional<LibraryPaths::Library> LibraryPaths::load(std::string_view requested, unsigned flags, const Beside& beside) const {
    std::lock_guard lock(impl_->mutex);
    try {
        auto source = impl_->find(utf16(requested),flags,0,beside);
        if (!source) return std::nullopt;
        // Duplicate the handle resolved by Files. Reopening the guest path
        // would bypass application-directory pinning and race replacements.
        const auto size = source->file->size();
        if (!size || size > (1ull << 30)) throw PeError("invalid PE file size");
        source->file->check_io(false,true,0,size);
        Files::Passport passport;
        struct Descriptor {
            int fd;
            ~Descriptor() { close(fd); }
        } descriptor{impl_->files.pass(*source->file,passport)};
        auto image = PeImage::load(descriptor.fd,size,std::move(source->file));
        if (!image.is_dll()) throw PeError("expected DLL");
        return Library{std::move(image),std::move(source->path)};
    } catch (const FileError& e) {
        if (e.code == 193) throw PeError(e.what());
        return std::nullopt;
    }
}

void LibraryPaths::validate_datafile(std::string_view requested, unsigned flags) const {
    if (!(flags & datafile_flags) || (flags & ~(allowed_default | dll_load_dir | datafile_flags)) ||
        ((flags & dll_load_dir) && !local_absolute(utf16(requested))))
        throw FileError(87,"invalid resource search flags");
}

LibraryPaths::DataFile LibraryPaths::load_datafile(std::string_view requested, unsigned flags) const {
    std::lock_guard lock(impl_->mutex);
    validate_datafile(requested,flags);
    auto source = impl_->find(utf16(requested),flags & ~datafile_flags,flags & datafile_flags,{});
    if (!source) throw FileError(126,"resource file not found");
    auto layout = PeDataFile::parse(read_bytes(*source->file),flags & as_image);
    if (!layout) throw FileError(193,"bad PE resource layout");
    return {std::move(*layout),std::move(source->file)};
}

} // namespace transmute::win64
