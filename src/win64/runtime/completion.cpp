#include "win64/runtime/completion.hpp"
#include "win64/abi/call.hpp"
#include "win64/runtime/files.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <vector>

namespace transmute::win64 {
namespace {
using Dword = std::uint32_t;
constexpr Dword abandoned = 735, timeout = 258;

// Win64 OVERLAPPED_ENTRY. lpOverlapped is opaque data on a user-posted
// packet, including when it is NULL or is not a valid guest pointer.
struct Packet {
    Va key, request, status;
    Dword bytes, padding;
};
static_assert(sizeof(Packet) == 32);
} // namespace

struct CompletionPorts::Port {
    std::condition_variable changed;
    std::deque<Packet> queue;
    bool closed{};

    void post(Va key, Va request, Dword bytes, Dword status = 0) {
        if (closed) return;
        queue.push_back({key, request, status, bytes, 0});
        changed.notify_one();
    }
};

bool CompletionPorts::service(std::string_view name) {
    return name == "PostQueuedCompletionStatus" || name == "GetQueuedCompletionStatus" ||
           name == "GetQueuedCompletionStatusEx" || name == "NtSetIoCompletion" || name == "NtRemoveIoCompletion";
}

Va CompletionPorts::create(Call& c, Binding* file) {
    const auto existing = c.arg(1);
    if (!file && existing) throw FileError(87, "missing file for existing completion port");
    if (file && (!file->overlapped || file->port)) throw FileError(87, "invalid file for completion port");
    std::lock_guard lock(mutex_);
    if (stopping_) throw FileError(abandoned, "guest is terminating");
    Va token = existing;
    if (existing) {
        if (!ports_.contains(token)) throw FileError(6, "invalid completion port");
    } else {
        if (ports_.size() == limit - first) throw FileError(4, "completion port table full");
        do {
            token = next_++;
            if (next_ == limit) next_ = first;
        } while (ports_.contains(token));
        ports_.emplace(token,std::make_shared<Port>());
    }
    if (file) {
        file->port = ports_.at(token);
        file->key = c.arg(2);
    }
    return token;
}

CompletionPorts::Binding CompletionPorts::associate(Va token, Va key) {
    std::lock_guard lock(mutex_);
    const auto found = ports_.find(token);
    if (found == ports_.end()) throw FileError(6, "invalid completion port");
    return {true, 0, key, found->second};
}

void CompletionPorts::complete(const Binding& file, Va request, Dword bytes, Dword status, bool deferred) {
    if (!file.port || (!deferred && (file.modes & 1))) return;
    std::lock_guard lock(mutex_);
    if (!stopping_) file.port->post(file.key,request,bytes,status);
}

void CompletionPorts::request_stop() {
    std::lock_guard lock(mutex_);
    stopping_ = true;
    for (const auto& entry : ports_) entry.second->changed.notify_all();
}

Va CompletionPorts::dispatch(std::string_view name, Call& c) {
    std::unique_lock lock(mutex_);
    auto found = ports_.find(c.arg(0));
    const bool native = name.starts_with("Nt");
    if (found == ports_.end()) {
        if (native) return 0xc0000008u; // STATUS_INVALID_HANDLE
        throw FileError(6, "invalid completion port");
    }
    auto port = found->second;
    if (name == "NtSetIoCompletion") { // (port, key, apc context, status, information)
        port->post(c.arg(1),c.arg(2),Dword(c.arg(4)),Dword(c.arg(3)));
        return 0;
    }
    if (name == "NtRemoveIoCompletion") {
        // (port, key*, apc context*, IO_STATUS_BLOCK*, timeout*): NTSTATUS.
        auto& m = c.memory;
        auto ready = [&] { return stopping_ || port->closed || !port->queue.empty(); };
        if (!c.arg(4)) port->changed.wait(lock,ready);
        else {
            const auto timeout = m.read<std::int64_t>(c.arg(4));
            // Relative 100 ns units when negative; an absolute time waits
            // no longer than it would from the Windows epoch now.
            std::int64_t ticks = timeout < 0 ? -timeout : 0;
            if (timeout > 0) {
                const auto now = std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::system_clock::now().time_since_epoch()).count() / 100 + 116444736000000000ll;
                ticks = std::max<std::int64_t>(0,timeout - now);
            }
            if (!port->changed.wait_for(lock,std::chrono::microseconds(ticks / 10),ready)) return 0x102; // STATUS_TIMEOUT
        }
        if (port->closed || stopping_) return 0x80u; // STATUS_ABANDONED_WAIT_0
        const auto packet = port->queue.front();
        if (c.arg(1)) m.write(c.arg(1),packet.key);
        if (c.arg(2)) m.write(c.arg(2),packet.request);
        if (c.arg(3)) {
            m.write<Va>(c.arg(3),packet.status);
            m.write<Va>(c.arg(3) + 8,packet.bytes);
        }
        port->queue.pop_front();
        if (!port->queue.empty()) port->changed.notify_one();
        return 0;
    }
    if (name == "CloseHandle") {
        port->closed = true;
        port->queue.clear();
        ports_.erase(found);
        port->changed.notify_all();
        return 1;
    }
    if (name == "PostQueuedCompletionStatus") {
        port->post(c.arg(2),c.arg(3),Dword(c.arg(1)));
        return 1;
    }
    const bool batch = name == "GetQueuedCompletionStatusEx";
    const auto count = batch ? Dword(c.arg(2)) : 1u;
    if (!count || !c.arg(1) || !c.arg(3) || (!batch && !c.arg(2))) throw FileError(87, "invalid packet outputs");
    if (batch && Dword(c.arg(5))) throw FileError(50, "alertable completion waits unsupported");
    auto& m = c.memory;
    if (batch) m.write(c.arg(3),0u);
    else m.write(c.arg(3),Va{0});
    const auto wait = Dword(c.arg(4));
    auto ready = [&] { return stopping_ || port->closed || !port->queue.empty(); };
    if (wait == UINT32_MAX) port->changed.wait(lock,ready);
    else if (!port->changed.wait_for(lock,std::chrono::milliseconds(wait),ready))
        throw FileError(timeout, "completion wait timed out");
    if (port->closed || stopping_) throw FileError(abandoned, "completion port closed while waiting");

    // Deliver complete records before consuming them. A guest memory fault
    // must not lose packets or hold the FileApi lock across a blocking wait.
    auto& queue = port->queue;
    const auto n = std::min<std::size_t>(count,queue.size());
    try {
        if (batch) {
            std::vector<Packet> copy(queue.begin(),queue.begin()+n);
            m.write(c.arg(1),copy.data(),n * sizeof(Packet));
            m.write(c.arg(3),Dword(n));
        } else {
            const auto& packet = queue.front();
            m.write(c.arg(1),packet.bytes);
            m.write(c.arg(2),packet.key);
            m.write(c.arg(3),packet.request);
        }
    } catch (...) {
        port->changed.notify_one();
        throw;
    }
    const auto status = batch ? 0 : queue.front().status;
    queue.erase(queue.begin(),queue.begin()+n);
    if (!queue.empty()) port->changed.notify_one();
    if (status) {
        c.error(status == 0xc0000120 ? 995 : status == 0xc000014b ? 109 : status == 0xc0000005 ? 998 : 31);
        return 0;
    }
    return 1;
}

} // namespace transmute::win64
