#pragma once

#include "win64/memory.hpp"
#include "win64/runtime/image_layout.hpp"

#include <string_view>

namespace transmute::win64 {

class File;
struct Transfer;
class Files;

// Native backing and lifetime of a Windows file-mapping object. The caller
// checks each handle's reduced access separately from the section's maximum.
class FileSection final : public std::enable_shared_from_this<FileSection> {
public:
    using Ptr = std::shared_ptr<FileSection>;

    static Ptr disk(Files& files, std::shared_ptr<File> file, Va size, unsigned protection);
    static Ptr pagefile(Files& files, std::u16string_view name, Va size, unsigned protection,
                        bool create, bool& existing);
    // SEC_IMAGE: `size` is the part of the image to map, 0 for all of it.
    static Ptr image(Files& files, std::shared_ptr<File> file, Va size, unsigned protection);
    ~FileSection();
    // A section on its way between processes.
    void pass(Files& files, Transfer& out) const;
    static Ptr receive(Files& files, Transfer& from);

    Va size() const;
    unsigned protection() const;
    bool of_file() const; // rather than of the page file
    const ImageLayout::Ptr& layout() const; // null unless it is an image
    unsigned attributes() const;            // SEC_*
    void attributes(unsigned value);
    std::shared_ptr<File> file() const; // null for the page file
    std::shared_ptr<MemoryView> view(Va offset, Va length, unsigned rights, bool copy);

private:
    FileSection();
    struct Impl;
    struct View;
    std::unique_ptr<Impl> impl_;
};

} // namespace transmute::win64
