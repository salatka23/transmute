#pragma once

#include "win64/memory.hpp"

#include <optional>
#include <string_view>

namespace transmute::win64 {

class Call;
class Files;
class CompletionPorts;

// Native file services. Guest handles are process-local tokens. Calls on
// other handle classes are returned to the process dispatcher.
class FileApi {
public:
    explicit FileApi(Files& files);
    ~FileApi();
    FileApi(const FileApi&) = delete;
    FileApi& operator=(const FileApi&) = delete;

    CompletionPorts& completion_ports();
    void request_stop(); // release any indefinite completion waits before joining guest workers
    static bool supports(std::string_view name);
    std::optional<Va> dispatch(std::string_view name, Call& call);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace transmute::win64
