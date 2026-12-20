#pragma once

#include "win64/runtime/file_api.hpp"
#include "win64/runtime/completion.hpp"

namespace transmute::win64 {

// Native I/O dispatch takes a stable snapshot of the handle under FileApi's
// table lock, then executes any returned blocking wait after releasing it.
class DirectoryChanges {
public:
    DirectoryChanges(Files& files, CompletionPorts& ports);
    ~DirectoryChanges();
    void bind(FileApi::Events events, FileApi::Apcs apcs);
    static bool owns(Va handle);
    WaitSource wait_source(Va handle, std::function<void()> wake);
    Va change_notification(std::string_view name, Call& call);
    using Wait = std::function<void()>;
    Wait read(std::shared_ptr<File> directory, CompletionPorts::Binding completion,
              unsigned access, Call& call);
    Wait pending(Va handle, Va overlap);
    void cancel(Va handle, Va overlap, bool extended);
    void close(Va handle);
    void request_stop();
    struct Stats { std::size_t active{}, pending{}, snapshots{}; };
    Stats statistics() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace transmute::win64
