#pragma once

#include "win64/loader/pe.hpp"

namespace transmute::win64 {

class Files;
class Call;

class LibraryPaths {
public:
    explicit LibraryPaths(Files& files);
    ~LibraryPaths();
    LibraryPaths(const LibraryPaths&) = delete;
    LibraryPaths& operator=(const LibraryPaths&) = delete;

    void initialize(std::u16string_view image_name, const std::filesystem::path& host_image);
    // Install redirects from the main executable before resolving its IAT.
    void manifest(const Memory& memory, Va base, PeDirectory resources);
    static bool supports(std::string_view name);
    std::optional<Va> dispatch(std::string_view name, Call& call);
    struct Library {
        PeImage image;
        std::u16string path;
    };
    std::optional<Library> load(std::string_view requested, unsigned flags) const;
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace transmute::win64
