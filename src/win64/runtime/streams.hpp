#pragma once

#include "win64/memory.hpp"

#include <array>
#include <functional>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace transmute::win64 {

class Files;
class FileApi;
class ProcessApi;
class VirtualMemory;
class Call;

class Streams {
public:
    Streams(Files& files, VirtualMemory& vm);
    ~Streams();
    Streams(const Streams&) = delete;
    Streams& operator=(const Streams&) = delete;
    void bind(FileApi& file_api, ProcessApi& process, std::function<Va()> iob,
              std::function<Va()> fmode = {});
    Va descriptor_table(Memory& memory);
    Va error_table(Memory& memory, bool count);
    void thread_exit(Va teb);
    void flush_all();
    // The descriptors a child process takes over, in the form that C runtimes
    // use at lpReserved2: a count, a flag byte for each and then the handles.
    // The standard ones follow the standard handles and are left out.
    std::vector<std::uint8_t> inheritance(Memory& memory);
    // What the standard descriptors of a child stand for.
    void standard(Memory& memory, const std::array<Va,3>& handles);
    void inherit(Memory& memory, std::span<const std::uint8_t> data);
    // Every open FILE*, or only those that tmpfile created.
    std::vector<Va> open_files(bool temporary);
    void mark_temporary(Va file);
    // Text (true) or binary (false) translation of an open FILE*, if known.
    std::optional<bool> text_mode(Va file);
    // A stream that carries Unicode text, set up by _setmode(_O_U16TEXT) or
    // fopen's ccs flag: 1 stores UTF-16 and 2 UTF-8. Zero is any other stream.
    unsigned unicode_mode(Va file);
    static bool supports(std::string_view name);
    // Services that never call guest code, including on an error path.
    static bool supports_leaf(std::string_view name);
    std::optional<Va> dispatch(std::string_view name, Call& call, Va teb);
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace transmute::win64
