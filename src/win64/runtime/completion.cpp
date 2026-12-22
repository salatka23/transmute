#include "win64/runtime/completion.hpp"
#include "win64/abi/call.hpp"
#include "win64/runtime/files.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <optional>
#include <vector>

namespace transmute::win64 {
namespace {
using Dword = std::uint32_t;
constexpr Dword abandoned = 735, timeout = 258, alerted = 192;

// Win64 OVERLAPPED_ENTRY. lpOverlapped is opaque data on a user-posted
// packet, including when it is NULL or is not a valid guest pointer.
struct Packet {
    Va key, request, status;
    Dword bytes, padding;
};
static_assert(sizeof(Packet) == 32);
} // namespace

struct CompletionPorts::Port {
    // A packet goes straight to the thread that has waited the least, as
    // on Windows, and is queued only when no thread waits.
    struct Waiter {
        std::condition_variable changed;
        std::optional<Packet> packet;
    };
    std::vector<Waiter*> waiters;
    std::deque<Packet> queue;
    std::function<void()> wake; // threads that wait on the handle
    unsigned handles{1};
    bool closed{};

    // Returns what tells the threads waiting on the handle; it takes their
    // own lock, so the caller first releases the ports' lock.
    [[nodiscard]] std::function<void()> post(Va key, Va request, Dword bytes, Dword status = 0) {
        if (closed) return {};
        const Packet packet{key, request, status, bytes, 0};
        if (!waiters.empty()) {
            const auto waiter = waiters.back();
            waiters.pop_back();
            waiter->packet = packet;
            waiter->changed.notify_one();
            return {};
        }
        queue.push_back(packet);
        return wake;
    }
    void notify_all() {
        for (const auto waiter : waiters) waiter->changed.notify_all();
    }
};

bool CompletionPorts::service(std::string_view name) {
    return name == "PostQueuedCompletionStatus" || name == "GetQueuedCompletionStatus" ||
           name == "GetQueuedCompletionStatusEx" || name == "NtSetIoCompletion" || name == "NtRemoveIoCompletion" ||
           name == "NtRemoveIoCompletionEx";
}

Va CompletionPorts::insert(std::shared_ptr<void> existing) {
    std::lock_guard lock(mutex_);
    if (stopping_) throw FileError(abandoned, "guest is terminating");
    if (ports_.size() == limit - first) throw FileError(4, "completion port table full");
    Va token;
    do {
        token = next_++;
        if (next_ == limit) next_ = first;
    } while (ports_.contains(token));
    if (existing) ++std::static_pointer_cast<Port>(existing)->handles;
    ports_.emplace(token,existing ? std::static_pointer_cast<Port>(existing) : std::make_shared<Port>());
    return token;
}

std::shared_ptr<void> CompletionPorts::object(Va handle) {
    std::lock_guard lock(mutex_);
    const auto found = ports_.find(handle);
    return found == ports_.end() ? nullptr : found->second;
}

unsigned CompletionPorts::depth(Va handle) {
    std::lock_guard lock(mutex_);
    const auto found = ports_.find(handle);
    if (found == ports_.end()) throw FileError(6, "invalid completion port");
    return unsigned(found->second->queue.size());
}

// On Wake::Packet a packet is at the front of the queue, unless the port has
// closed. Negative time is infinite. APCs come from other host threads that
// do not know which port a thread waits on, so an alertable wait looks for
// them.
CompletionPorts::Wake CompletionPorts::wait(std::unique_lock<std::mutex>& lock, Port& port, std::int64_t microseconds,
                                            bool alertable) {
    using Clock = std::chrono::steady_clock;
    // A packet that is there already goes before any APC.
    if (stopping_ || port.closed || !port.queue.empty()) return Wake::Packet;
    if (alertable && alerts_) {
        lock.unlock();
        const bool alert = alerts_();
        lock.lock();
        if (alert) return Wake::Alert;
        if (stopping_ || port.closed || !port.queue.empty()) return Wake::Packet;
    }
    if (!microseconds) return Wake::Timeout;
    Port::Waiter self;
    port.waiters.push_back(&self);
    const auto finish = [&](Wake result) {
        if (self.packet) {
            port.queue.push_front(*self.packet);
            return Wake::Packet;
        }
        std::erase(port.waiters,&self);
        return result;
    };
    const auto ready = [&] { return stopping_ || port.closed || self.packet; };
    const auto start = Clock::now();
    for (;;) {
        const auto passed = std::chrono::duration_cast<std::chrono::microseconds>(Clock::now()-start).count();
        if (microseconds >= 0 && passed >= microseconds) return finish(Wake::Timeout);
        auto left = microseconds < 0 ? INT64_MAX : microseconds-passed;
        if (alertable) left = std::min<std::int64_t>(left,5000);
        if (left == INT64_MAX) self.changed.wait(lock,ready);
        else self.changed.wait_for(lock,std::chrono::microseconds(left),ready);
        if (ready()) return finish(Wake::Packet);
        if (alertable && alerts_) {
            lock.unlock();
            const bool alert = alerts_();
            lock.lock();
            if (alert) return finish(Wake::Alert);
        }
    }
}

WaitSource CompletionPorts::wait_source(Va handle, std::function<void()> wake) {
    std::lock_guard lock(mutex_);
    const auto found = ports_.find(handle);
    if (found == ports_.end()) return {{},6};
    found->second->wake = std::move(wake);
    return {[this,port = found->second] {
        std::lock_guard inner(mutex_);
        return port->closed || !port->queue.empty();
    }};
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
    std::function<void()> wake;
    {
        std::lock_guard lock(mutex_);
        if (!stopping_) wake = file.port->post(file.key,request,bytes,status);
    }
    if (wake) wake();
}

void CompletionPorts::request_stop() {
    std::lock_guard lock(mutex_);
    stopping_ = true;
    for (const auto& entry : ports_) entry.second->notify_all();
}

Va CompletionPorts::dispatch(std::string_view name, Call& c) {
    std::unique_lock lock(mutex_);
    auto found = ports_.find(c.arg(0));
    const bool native = name.starts_with("Nt");
    if (found == ports_.end()) {
        if (name == "NtRemoveIoCompletionEx" && c.arg(3)) c.memory.write(c.arg(3),0u);
        if (native) return 0xc0000008u; // STATUS_INVALID_HANDLE
        throw FileError(6, "invalid completion port");
    }
    auto port = found->second;
    if (name == "NtSetIoCompletion") { // (port, key, apc context, status, information)
        const auto wake = port->post(c.arg(1),c.arg(2),Dword(c.arg(4)),Dword(c.arg(3)));
        lock.unlock();
        if (wake) wake();
        return 0;
    }
    if (name.starts_with("NtRemoveIoCompletion")) {
        // (port, key*, apc context*, IO_STATUS_BLOCK*, timeout*), and for Ex
        // (port, entries*, count, returned*, timeout*, alertable): NTSTATUS.
        const bool many = name.ends_with("Ex");
        auto& m = c.memory;
        if (many && !Dword(c.arg(2))) return 0xc000000du;
        std::int64_t microseconds = -1;
        if (c.arg(4)) {
            const auto timeout = m.read<std::int64_t>(c.arg(4));
            // Relative 100 ns units when negative; an absolute time waits
            // no longer than it would from the Windows epoch now.
            std::int64_t ticks = timeout < 0 ? -timeout : 0;
            if (timeout > 0) {
                const auto now = std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::system_clock::now().time_since_epoch()).count() / 100 + 116444736000000000ll;
                ticks = std::max<std::int64_t>(0,timeout - now);
            }
            microseconds = ticks / 10;
        }
        switch (wait(lock,*port,microseconds,many && Dword(c.arg(5)) & 0xff)) {
        case Wake::Timeout:
            if (many) m.write(c.arg(3),1u); // as Windows reports it
            return 0x102; // STATUS_TIMEOUT
        case Wake::Alert:
            if (many) m.write(c.arg(3),1u);
            return 0xc0; // STATUS_USER_APC
        case Wake::Packet: break;
        }
        if (port->closed || stopping_) {
            if (many) m.write(c.arg(3),1u);
            return 0x80u; // STATUS_ABANDONED_WAIT_0
        }
        if (many) {
            auto& queue = port->queue;
            const auto n = std::min<std::size_t>(Dword(c.arg(2)),queue.size());
            std::vector<Packet> copy(queue.begin(),queue.begin()+n);
            m.write(c.arg(1),copy.data(),n * sizeof(Packet));
            m.write(c.arg(3),Dword(n));
            queue.erase(queue.begin(),queue.begin()+n);
            return 0;
        }
        const auto packet = port->queue.front();
        if (c.arg(1)) m.write(c.arg(1),packet.key);
        if (c.arg(2)) m.write(c.arg(2),packet.request);
        if (c.arg(3)) {
            m.write<Va>(c.arg(3),packet.status);
            m.write<Va>(c.arg(3) + 8,packet.bytes);
        }
        port->queue.pop_front();
        return 0;
    }
    if (name == "CloseHandle") {
        if (--port->handles) {
            ports_.erase(found);
            return 1;
        }
        port->closed = true;
        port->queue.clear();
        ports_.erase(found);
        port->notify_all();
        const auto wake = port->wake;
        lock.unlock();
        if (wake) wake();
        return 1;
    }
    if (name == "PostQueuedCompletionStatus") {
        const auto wake = port->post(c.arg(2),c.arg(3),Dword(c.arg(1)));
        lock.unlock();
        if (wake) wake();
        return 1;
    }
    const bool batch = name == "GetQueuedCompletionStatusEx";
    const auto count = batch ? Dword(c.arg(2)) : 1u;
    if (!count || !c.arg(1) || !c.arg(3) || (!batch && !c.arg(2))) throw FileError(87, "invalid packet outputs");
    auto& m = c.memory;
    if (batch) m.write(c.arg(3),0u);
    else m.write(c.arg(3),Va{0});
    const auto milliseconds = Dword(c.arg(4));
    switch (wait(lock,*port,milliseconds == UINT32_MAX ? -1 : std::int64_t{milliseconds}*1000,batch && Dword(c.arg(5)))) {
    case Wake::Timeout: throw FileError(timeout, "completion wait timed out");
    case Wake::Alert: throw FileError(alerted, "completion wait alerted");
    case Wake::Packet: break;
    }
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
        // Another waiter may take the packet that this call could not.
        // Without one the queue keeps its order.
        std::function<void()> wake = port->wake;
        if (!port->waiters.empty()) {
            const auto packet = queue.front();
            queue.pop_front();
            wake = port->post(packet.key,packet.request,packet.bytes,Dword(packet.status));
        }
        lock.unlock();
        if (wake) wake();
        throw;
    }
    const auto status = batch ? 0 : queue.front().status;
    queue.erase(queue.begin(),queue.begin()+n);
    if (status) {
        c.error(status == 0xc0000120 ? 995 : status == 0xc000014b ? 109 : status == 0xc0000005 ? 998 : 31);
        return 0;
    }
    return 1;
}

} // namespace transmute::win64
