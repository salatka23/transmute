#pragma once

#include "win64/memory.hpp"
#include "win64/runtime/vm.hpp"
#include "win64/runtime/wait_source.hpp"

#include <optional>
#include <string_view>
#include <vector>

namespace transmute::win64 {

class Call;
class Files;
class File;
class CompletionPorts;
class ObjectNames;
struct FileTransfer;

// Native file services. Guest handles are process-local tokens. Calls on
// other handle classes are returned to the process dispatcher.
struct Transfer;
class FileApi {
public:
    explicit FileApi(Files& files);
    ~FileApi();
    FileApi(const FileApi&) = delete;
    FileApi& operator=(const FileApi&) = delete;

    // CRT descriptors share the Win32 cursor and object, never a host fd.
    Va add_file(std::shared_ptr<File> file, std::u16string path, unsigned access, unsigned flags = 0);
    std::shared_ptr<File> stream_file(Va token, unsigned& access);
    // The file behind a handle that a child process inherits as a standard
    // stream; null when the child would not get a usable handle.
    std::shared_ptr<File> inherited_stream(Va token, bool input);
    // Handles for another process, as in ProcessApi.
    std::optional<Transfer> export_handle(Va token);
    Va import_handle(Transfer& from, unsigned access, unsigned flags, Va exact = 0);
    std::vector<Va> inheritable() const;
    Va duplicate_file(Va token, const File& expected);
    void close_file(Va token, const File& expected, bool borrowed = false);

    bool native_transfer(FileTransfer& request);
    CompletionPorts& completion_ports();
    using Events = std::function<std::function<void()>(Va)>;
    using Apcs = std::function<std::function<void(unsigned,unsigned)>(Va,Va)>;
    void bind_events(Events events, Apcs apcs = {});
    // Section names share the namespace of the other kernel objects.
    void bind_names(ObjectNames& names);
    struct SectionRequest {
        bool create{}, native{}; // native: `path` was already resolved
        std::u16string path;
        Va file{~Va{}}, size{};
        unsigned protection{}, access{UINT32_MAX}, flags{}; // access: page rights, by default all there are
    };
    // Creates or opens a section; `existing` tells which. Throws FileError.
    Va section_handle(const SectionRequest& request, bool& existing);
    // Shared by every handle that DuplicateHandle made from one open file.
    std::shared_ptr<void> file_identity(Va handle);
    struct SectionInfo { Va size; unsigned protection, rights; std::shared_ptr<void> object; Va preferred{}; };
    std::optional<SectionInfo> section_info(Va handle);
    // One view of a section. `access` holds FILE_MAP_* bits. The view takes
    // the place of a placeholder in `replaces`, or the first free addresses
    // within the limits of `within`. Throws FileError.
    struct ViewRequest {
        Va section{}, offset{}, bytes{}, address{};
        unsigned access{};
        VirtualMemory* replaces{};
        std::optional<std::pair<VirtualMemory*,VirtualMemory::Placement>> within{};
    };
    Va map_view(Memory& memory, const ViewRequest& request);
    // `holder` keeps the addresses as a placeholder; only a view that took
    // the place of one can become one again.
    void unmap_view(Memory& memory, Va address, VirtualMemory* holder = nullptr);
    // The file behind the view that contains an address; empty for the page
    // file and for other memory.
    std::u16string mapped_file(Va address);
    // Guest environment lookup for GetTempPath.
    using Variables = std::function<std::optional<std::u16string>(std::u16string_view)>;
    void bind_environment(Variables variables);
    // Told of each view of an image section: its address and size, 0 when it
    // goes. Set once, before any program runs.
    void bind_images(std::function<void(Va,Va)> changed);
    static bool owns_wait(Va handle);
    WaitSource wait_source(Va handle, std::function<void()> wake);
    void request_stop(); // release any indefinite completion waits before joining guest workers
    static bool supports(std::string_view name);
    // Disk services on a standard stream that the host redirected to a file.
    static bool stream_service(std::string_view name);
    Va stream(std::string_view name, Call& call, unsigned index);
    std::optional<Va> dispatch(std::string_view name, Call& call);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace transmute::win64
