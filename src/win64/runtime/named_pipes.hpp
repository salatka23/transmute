#pragma once

#include "win64/memory.hpp"
#include "win64/runtime/wait_source.hpp"

#include <functional>
#include <optional>
#include <string_view>
#include <vector>

namespace transmute::win64 {

struct Transfer;
namespace darwin { class Pipe; class Shared; }
class Call;
class Files;
class CompletionPorts;

// Every process of a prefix can open the pipes of the others. A pipe that
// this process serves itself is preferred.
class NamedPipes {
public:
    static constexpr Va first = 0x48000, limit = 0x50000;
    static bool owns(Va token) { return token >= first && token < limit; }
    NamedPipes(CompletionPorts* ports, Files& files);
    ~NamedPipes();
    static bool supports(std::string_view name);
    std::optional<Va> dispatch(std::string_view name, Call& call);
    std::shared_ptr<darwin::Pipe> redirect(Va token, bool input);
    void bind_events(std::function<std::function<void()>(Va)> events);
    // The name below \Device\NamedPipe, or null for a bad handle.
    std::optional<std::u16string> name(Va token);
    // Handles for another process, as in ProcessApi.
    std::optional<Transfer> export_handle(Va token);
    Va import_handle(Transfer& from, unsigned access, unsigned flags, Va exact);
    std::vector<Va> inheritable() const;
    void bind_shared(std::shared_ptr<darwin::Shared> arena);
    void request_stop();
    // NtReadFile, NtWriteFile, FSCTL_PIPE_LISTEN, ReadFileEx and WriteFileEx:
    // an NTSTATUS, or null when the handle is not a named pipe's.
    struct Io {
        enum { listen, read, write } kind{};
        Va handle{}, buffer{};
        std::uint32_t length{};
        Va block{}; // IO_STATUS_BLOCK
        std::function<void()> signal{};
        std::function<void(unsigned,unsigned)> routine{}; // Win32 error and bytes
        bool port{};                                      // post to the completion port
    };
    std::optional<std::uint32_t> native(Call& call, const Io& io);
    WaitSource wait_source(Va handle, std::function<void()> wake);
    bool cancel_wait(unsigned thread); // ends a synchronous request of that thread

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace transmute::win64
