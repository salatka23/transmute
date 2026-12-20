#pragma once

#include "win64/engine.hpp"
#include "win64/child_report.hpp"

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace transmute::win64 {

class Call;
class Files;
class Environment;

// Microsoft CRT parsing rules, including the special program-name field.
std::vector<std::u16string> split_command_line(std::u16string_view command);

// For a child launched by the runner, consume the validated executable
// descriptor and return the entire DWORD exit status to the parent.
std::filesystem::path child_image_source(const std::filesystem::path& fallback);
void report_child_exit(std::uint32_t code, const ChildReport& report) noexcept;

class ProcessApi {
public:
    ProcessApi(Files& files, std::filesystem::path prefix, Mode mode, Va instruction_limit,
               Environment* environment = nullptr, bool wait_children = false);
    ~ProcessApi();
    ProcessApi(const ProcessApi&) = delete;
    ProcessApi& operator=(const ProcessApi&) = delete;

    ChildReport finish_children();
    static bool supports(std::string_view name);
    std::optional<Va> dispatch(std::string_view name, Call& call);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace transmute::win64
