#pragma once

#include "win64/memory.hpp"

#include <functional>
#include <optional>
#include <string_view>

namespace transmute::win64 {

namespace darwin { class Pipe; }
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
    void request_stop();
    bool cancel_wait(unsigned thread); // ends a synchronous request of that thread

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace transmute::win64
