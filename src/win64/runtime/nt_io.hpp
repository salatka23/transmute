#pragma once

#include "win64/runtime/completion.hpp"

#include <string_view>

namespace transmute::win64 {

class Call;
class FileApi;
class ProcessApi;
class ThreadApi;

struct FileTransfer {
    static constexpr Va current=~Va{1}; // FILE_USE_FILE_POINTER_POSITION
    Memory& memory;
    Va handle, buffer, offset;
    std::uint32_t length;
    bool write, apc, extended;
    std::uint32_t done{};
    CompletionPorts::Binding completion{};
};

Va native_io(std::string_view name, Call& call, ProcessApi& process, FileApi& files, ThreadApi& threads);

} // namespace transmute::win64
