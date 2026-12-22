#pragma once
#include "win64/memory.hpp"
#include "win64/runtime/wait_source.hpp"

#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string_view>

namespace transmute::win64 {

class Call;

// Process-local I/O completion packets. A binding belongs to the underlying
// open file and retains its port identity even after a handle token is reused.
class CompletionPorts {
    struct Port;
    static constexpr Va first = 0xa0000, limit = 0xb0000;
    std::mutex mutex_;
    std::map<Va,std::shared_ptr<Port>> ports_;
    Va next_{first};
    bool stopping_{};
    std::function<bool()> alerts_;
    enum class Wake { Packet, Timeout, Alert };
    Wake wait(std::unique_lock<std::mutex>& lock, Port& port, std::int64_t microseconds, bool alertable);

public:
    struct Binding {
        bool overlapped{};
        unsigned modes{};
        Va key{};
        std::shared_ptr<Port> port;
    };

    static bool owns(Va handle) { return handle >= first && handle < limit; }
    static bool service(std::string_view name);
    Va create(Call& call, Binding* file);
    // A job object's association. Packets keep reaching the port after the
    // guest closes its handle, until the port itself is closed.
    Binding associate(Va port, Va key);
    Va dispatch(std::string_view name, Call& call);
    void complete(const Binding& file, Va request, std::uint32_t bytes,
                  std::uint32_t status = 0, bool deferred = false);
    // The NT view (nt_objects.cpp): another handle for `port`, or for a new
    // one, and the port behind a handle.
    Va insert(std::shared_ptr<void> port = {});
    std::shared_ptr<void> object(Va handle);
    unsigned depth(Va handle);
    // Tells whether the calling thread has queued APCs, which end an
    // alertable wait with WAIT_IO_COMPLETION. The caller then runs them.
    void bind_alerts(std::function<bool()> pending) { alerts_ = std::move(pending); }
    // A wait on the port itself ends when a packet stays queued because no
    // thread waits for one, and when the port closes.
    WaitSource wait_source(Va handle, std::function<void()> wake);
    void request_stop();
};

} // namespace transmute::win64
