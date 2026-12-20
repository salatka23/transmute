#pragma once

#include "win64/memory.hpp"

#include <functional>
#include <optional>
#include <string_view>

namespace transmute::win64 {

namespace darwin { class Pipe; }
class Call;
class CompletionPorts;

// The name directory is private to one guest process. Only connected pipe
// ends explicitly inherited as standard streams cross the spawn boundary.
class NamedPipes {
public:
    static constexpr Va first = 0x48000, limit = 0x50000;
    static bool owns(Va token) { return token >= first && token < limit; }
    explicit NamedPipes(CompletionPorts* ports);
    ~NamedPipes();
    static bool supports(std::string_view name);
    std::optional<Va> dispatch(std::string_view name, Call& call);
    std::shared_ptr<darwin::Pipe> redirect(Va token, bool input);
    void bind_events(std::function<std::function<void()>(Va)> events);
    void request_stop();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace transmute::win64
