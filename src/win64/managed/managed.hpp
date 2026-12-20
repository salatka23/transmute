#pragma once

#include "win64/loader/pe.hpp"

#include <optional>

namespace transmute::win64::managed {

// A sibling CLI DLL pinned by the guest loader for this process.
struct AssemblyImage {
    Va base{};
    std::uint32_t size{};
    PeDirectory cli{};
};

// UTF-16 paths and Win32 error codes stay inside the guest file namespace.
// AppendEncoded payload is [one-byte preamble length][preamble][content].
// The guest file adapter writes the preamble only when the file is empty.
enum class FileAction { Read, Write, Append, Delete, Exists, AppendEncoded };
struct FileReply {
    std::uint32_t error{};
    std::vector<std::uint8_t> data;
};
struct PathReply {
    std::uint32_t error{};
    std::u16string path;
};

// A cursor owns one open guest file until Dispose or collection. Only
// guest access, sharing and disposition flags cross this interface.
// Read and Write use a call-scoped buffer and return a byte count. Seek
// operations return the new absolute offset. SetLength never reopens a file.
enum class StreamAction { Read, Write, SeekBegin, SeekCurrent, SeekEnd, Length, SetLength, Flush };
struct StreamReply {
    std::uint32_t error{};
    Va result{};
};
using FileCursor = std::function<StreamReply(StreamAction, std::int64_t, std::span<std::uint8_t>)>;
struct OpenReply {
    std::uint32_t error{};
    FileCursor cursor;
};

// Marshal each unique buffer once. Argument numbers in aliases refer to
// the same temporary guest address and never receive independent copyouts.
struct NativeBuffer {
    std::size_t argument{};
    std::vector<std::uint8_t> data;
    bool write_back{};
    std::vector<std::size_t> aliases;
};

// The CLI interpreter never holds host library or function pointers for
// guest imports. Runtime lookup and the Win64 call boundary remain shared
// with native PE modules.
struct Host {
    std::function<void(std::string_view)> write;
    std::function<Va(std::string_view dll, std::string_view symbol, std::span<const Va>)> invoke;
    std::function<void(Va)> progress{}; // cumulative IL count for cancellation and shared budgets
    std::function<std::optional<AssemblyImage>(std::string_view simple_name)> assembly{};
    std::function<FileReply(FileAction, std::u16string_view, std::span<const std::uint8_t>)> file{};
    std::function<PathReply(std::u16string_view)> path{}; // empty requests the guest current directory
    std::function<Va(std::string_view dll, std::string_view symbol, std::span<const Va>,
                     std::span<NativeBuffer>)> invoke_buffers{};
    std::function<OpenReply(std::u16string_view path, std::uint32_t access, std::uint32_t share,
                            std::uint32_t disposition)> open{};
    // Guest one-code-unit casing. A true second argument selects uppercase.
    std::function<char16_t(char16_t,bool)> change_case{};
};

struct Result {
    std::uint32_t exit_code{};
    Va instructions{}, methods{}, native_calls{}, allocations{};
    // Collected object count and tracked object + payload storage. These
    // are managed heap counters, independent of host allocator overhead.
    Va collections{}, reclaimed{}, live_bytes{}, peak_bytes{};
    // A synchronously completed await does not save or resume a state machine.
    Va suspensions{}, resumptions{};
};

Result execute(const Memory& memory, Va image_base, std::uint32_t image_size, PeDirectory cli,
               std::span<const std::string> arguments, Va budget, const Host& host);

} // namespace transmute::win64::managed
