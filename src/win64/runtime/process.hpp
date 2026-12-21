#pragma once

#include "win64/engine.hpp"
#include "win64/child_report.hpp"
#include "win64/runtime/wait_source.hpp"

#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace transmute::win64 {

class Call;
class Files;
class Environment;
class CompletionPorts;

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

    // Children of a `--network host` process use the host network too.
    // `group` names the private network a child joins (unused with host).
    void inherit_network(bool host, std::function<std::string()> group);
    void inherit_d3d(std::vector<std::string> routes);
    static std::uint32_t current_id();
    static std::uint32_t parent_id();
    struct ChildInfo { std::uint32_t id; std::u16string path; bool primary_active; };
    std::vector<ChildInfo> active_children() const;
    // The local process uses the runtime's own image. A child returns the
    // canonical guest path retained at launch, even after its image is moved.
    std::optional<std::u16string> inspect_process(Va token, unsigned required_access) const;
    std::uint32_t allocate_thread_id();
    // NtQueryInformationProcess on a handle from this table. Returns the
    // NTSTATUS for a child; nullopt when the handle names this process.
    std::optional<Va> query_process(Call& call);
    void bind_parameters(Va parameters);
    // A console-subsystem image starts with a console. The session is
    // created on first use of CONIN$ or CONOUT$; the standard handles are
    // whatever the host supplied.
    void set_console_subsystem(bool console);
    WaitSource wait_source(Va handle, std::function<void()> wake);
    void bind_events(std::function<std::function<void()>(Va)> events);
    void request_stop();
    ChildReport finish_children();
    static bool supports(std::string_view name);
    std::optional<Va> dispatch(std::string_view name, Call& call);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace transmute::win64
