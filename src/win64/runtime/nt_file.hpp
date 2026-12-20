#pragma once

#include "win64/runtime/files.hpp"
#include "win64/runtime/completion.hpp"
#include "win64/memory.hpp"
#include <optional>

namespace transmute::win64 {

class Call;

// FileApi owns both the Win32 descriptor and its NT directory cursor.
// NtQuery... and ordinary Win32 operations share a position and access checks.
struct OpenFile {
    std::shared_ptr<File> file;
    std::u16string path;
    std::optional<std::vector<FileInfo>> entries;
    std::size_t next{};
    std::u16string pattern;
    CompletionPorts::Binding completion;
    std::uint32_t access{}, mode{};
};

bool nt_file_service(std::string_view name);
Va nt_file_call(Files& files, OpenFile* object, std::string_view name, Call& call);
void get_file_information(Files& files, OpenFile& object, Call& call);
void set_file_information(OpenFile& object, Call& call);

} // namespace transmute::win64
