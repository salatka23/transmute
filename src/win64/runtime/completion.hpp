#pragma once
#include "win64/memory.hpp"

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
    void request_stop();
};

} // namespace transmute::win64
