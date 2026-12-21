#pragma once

#include "win64/memory.hpp"
#include "win64/runtime/wait_source.hpp"

#include <optional>
#include <string_view>

namespace transmute::win64 {

class Call;
class Files;
class File;
class CompletionPorts;
struct FileTransfer;

// Native file services. Guest handles are process-local tokens. Calls on
// other handle classes are returned to the process dispatcher.
class FileApi {
public:
    explicit FileApi(Files& files);
    ~FileApi();
    FileApi(const FileApi&) = delete;
    FileApi& operator=(const FileApi&) = delete;

    // CRT descriptors share the Win32 cursor and object, never a host fd.
    Va add_file(std::shared_ptr<File> file, std::u16string path, unsigned access);
    std::shared_ptr<File> stream_file(Va token, unsigned& access);
    Va duplicate_file(Va token, const File& expected);
    void close_file(Va token, const File& expected, bool borrowed = false);

    bool native_transfer(FileTransfer& request);
    CompletionPorts& completion_ports();
    using Events = std::function<std::function<void()>(Va)>;
    using Apcs = std::function<std::function<void(unsigned,unsigned)>(Va,Va)>;
    void bind_events(Events events, Apcs apcs = {});
    // Guest environment lookup for GetTempPath.
    using Variables = std::function<std::optional<std::u16string>(std::u16string_view)>;
    void bind_environment(Variables variables);
    static bool owns_wait(Va handle);
    WaitSource wait_source(Va handle, std::function<void()> wake);
    void request_stop(); // release any indefinite completion waits before joining guest workers
    static bool supports(std::string_view name);
    std::optional<Va> dispatch(std::string_view name, Call& call);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace transmute::win64
