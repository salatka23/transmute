#pragma once

#include "win64/loader/datafile.hpp"

namespace transmute::win64 {

class File;
class Files;
class Call;

class LibraryPaths {
public:
    explicit LibraryPaths(Files& files);
    ~LibraryPaths();
    LibraryPaths(const LibraryPaths&) = delete;
    LibraryPaths& operator=(const LibraryPaths&) = delete;

    void initialize(std::u16string_view image_name, const std::filesystem::path& host_image);
    // Install redirects before resolving the IAT and report requested elevation.
    bool manifest(const Memory& memory, Va base, PeDirectory resources);
    static bool supports(std::string_view name);
    std::optional<Va> dispatch(std::string_view name, Call& call);
    struct Library {
        PeImage image;
        std::u16string path;
    };
    // Where the libraries that a library imports are looked for first: beside
    // it when it was loaded with LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR, or with
    // LOAD_WITH_ALTERED_SEARCH_PATH and then in place of the program's directory.
    struct Beside {
        std::u16string directory;
        bool replaces_application{};
    };
    static Beside beside(std::string_view requested, std::u16string_view found, unsigned flags);
    std::optional<Library> load(std::string_view requested, unsigned flags, const Beside& beside) const;
    static constexpr unsigned as_datafile = 2, as_image = 0x20, exclusive = 0x40;
    static constexpr unsigned datafile_flags = as_datafile | as_image | exclusive;
    struct DataFile {
        PeDataFile layout;
        std::shared_ptr<File> file;
    };
    void validate_datafile(std::string_view requested, unsigned flags) const;
    DataFile load_datafile(std::string_view requested, unsigned flags) const;
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace transmute::win64
