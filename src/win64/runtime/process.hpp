#pragma once

#include "win64/engine.hpp"
#include "win64/child_report.hpp"
#include "win64/host/darwin/shared.hpp"
#include "win64/runtime/named_pipes.hpp"
#include "win64/runtime/wait_source.hpp"

#include <array>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace transmute::win64 {

class Call;
class Files;
class File;
class Environment;
class CompletionPorts;
class ObjectNames;
struct Transfer;
namespace darwin { class Child; struct Inherited; }

// Microsoft CRT parsing rules, including the special program-name field.
std::vector<std::u16string> split_command_line(std::u16string_view command);

// For a child launched by the runner, consume the validated executable
// descriptor and return the entire DWORD exit status to the parent.
std::filesystem::path child_image_source(const std::filesystem::path& fallback);
void report_primary_exit(std::uint32_t code) noexcept;
void report_child_exit(std::uint32_t code, const ChildReport& report) noexcept;

class ProcessApi {
public:
    ProcessApi(Files& files, std::filesystem::path prefix, Mode mode, Va instruction_limit,
               Environment* environment = nullptr, bool wait_children = false,
               CompletionPorts* ports = nullptr);
    ~ProcessApi();
    ProcessApi(const ProcessApi&) = delete;
    ProcessApi& operator=(const ProcessApi&) = delete;

    // The processes of the prefix; bound before anything runs.
    void bind_shared(std::shared_ptr<darwin::Shared> arena);
    const std::shared_ptr<darwin::Shared>& arena() const;
    // This process's reference to a job that it found by name.
    std::shared_ptr<void> wrap_job(const darwin::Shared::Made& made);
    // TerminateJobObject ended a job that this process belongs to.
    bool ended_by_job() const;
    void trace_children(); // children print their service calls too
    // Children of a `--network host` process use the host network too.
    // `group` names the private network a child joins (unused with host).
    void inherit_network(bool host, std::function<std::string()> group);
    // Likewise for `--audio instant`.
    void inherit_audio(bool instant);
    void inherit_controllers(std::string source);
    void inherit_d3d(std::vector<std::string> routes);
    static std::uint32_t current_id();
    static std::uint32_t parent_id();
    // Every other process of the prefix, or only the children of this one
    // without an arena.
    struct ProcessInfo { std::uint32_t id, parent; std::u16string path; bool primary_active; };
    std::vector<ProcessInfo> other_processes() const;
    // The local process uses the runtime's own image. A child returns the
    // canonical guest path retained at launch, even after its image is moved.
    std::optional<std::u16string> inspect_process(Va token, unsigned required_access) const;
    std::uint32_t allocate_thread_id();
    bool cancel_wait(unsigned thread); // CancelSynchronousIo
    // The process or primary thread behind a handle of this table; no child
    // for this process itself. Empty for other handles.
    // `tid` is the thread's.
    struct Remote { std::shared_ptr<darwin::Child> child; bool thread; std::uint32_t access, tid; };
    std::optional<Remote> remote(Va handle) const;
    // Any running process by its ID, or a child that has ended; else null.
    std::shared_ptr<darwin::Child> process_by_id(std::uint32_t id);
    std::u16string image_path(const std::shared_ptr<darwin::Child>& process) const;
    Va open_thread(const std::shared_ptr<darwin::Child>& process, std::uint32_t tid, std::uint32_t access, std::uint32_t flags);
    // Handles for another process, as in ThreadApi. Both throw FileError.
    std::optional<Transfer> export_handle(Va handle);
    Va import_handle(Transfer& from, std::uint32_t access, std::uint32_t flags, Va exact = 0);
    std::vector<Va> inheritable() const;
    // What a child inherits: the inheritable handles, or those among `only`.
    using Inheritance = std::function<std::vector<darwin::Inherited>(const std::vector<Va>* only, bool any)>;
    void bind_inheritance(Inheritance inheritance);
    // NtQueryInformationProcess on a handle from this table. Returns the
    // NTSTATUS for a child; nullopt when the handle names this process.
    std::optional<Va> query_process(Call& call);
    // `narrow`: the ANSI title and desktop name of STARTUPINFO.
    void bind_parameters(Va parameters, std::array<Va,2> narrow);
    // A console-subsystem image starts with a console. The session is
    // created on first use of CONIN$ or CONOUT$; the standard handles are
    // whatever the host supplied.
    void set_console_subsystem(bool console);
    WaitSource wait_source(Va handle, std::function<void()> wake);
    void bind_events(std::function<std::function<void()>(Va)> events);
    // Finds an inheritable disk or null-device handle for a child's stream.
    using Streams = std::function<std::shared_ptr<File>(Va token, bool input)>;
    void bind_files(Streams streams);
    // The host stream (0 to 2) behind an open standard handle or a duplicate.
    std::optional<unsigned> standard_stream(Va handle) const;
    // Job names share the namespace of the other kernel objects.
    void bind_names(ObjectNames& names);
    // The NT view of jobs (nt_objects.cpp): a handle to `job`, or to a new
    // one with this path, and the job behind a handle.
    Va insert_job(const std::shared_ptr<void>& job, const std::u16string& path, std::uint32_t access, std::uint32_t flags);
    std::shared_ptr<void> job_object(Va handle) const;
    std::optional<std::u16string> pipe_name(Va handle);
    std::optional<std::uint32_t> pipe_io(Call& call, const NamedPipes::Io& io);
    void request_stop();
    ChildReport finish_children();
    static bool supports(std::string_view name);
    std::optional<Va> dispatch(std::string_view name, Call& call);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace transmute::win64
