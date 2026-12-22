#pragma once

#include "win64/child_report.hpp"
#include "win64/host/darwin/shared.hpp"
#include "win64/cancellation.hpp"
#include "win64/runtime/handle_transfer.hpp"

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace transmute::win64 {

class File;
class Files;

namespace darwin {

// What STARTUPINFO tells a child besides its standard handles.
struct StartupFields {
    // dwX, dwY, dwXSize, dwYSize, dwXCountChars, dwYCountChars,
    // dwFillAttribute, dwFlags, wShowWindow
    std::array<std::uint32_t,9> values{};
    std::u16string title, desktop;
    // cbReserved2 bytes at lpReserved2: how a C runtime passes on descriptors.
    std::vector<std::uint8_t> runtime_data{};
    // hStdInput, hStdOutput, hStdError: the host's streams, or inherited handles.
    std::array<std::uint64_t,3> standard{0x100,0x101,0x102};
};
std::optional<std::u16string> inherited_environment();
// Empty in a program that was not started by another; valid after
// inherited_environment().
const std::optional<StartupFields>& inherited_startup();
int inherited_image_descriptor();
// The entry in the arena (Shared) that the parent has reserved, or -1.
int inherited_place();
std::uint32_t guest_process_id();
// Give a runner that was not started by a guest its process ID. Without this
// call the ID is 1.
// `id` 0: choose a new one.
void begin_launch_tree(std::uint32_t id = 0);
std::uint32_t guest_parent_id();

// IDs are private to one launch tree. The first spawn shares an
// unlinked descriptor whose file position is the next free identifier.
class Identifiers {
public:
    Identifiers();
    ~Identifiers();
    Identifiers(const Identifiers&) = delete;
    Identifiers& operator=(const Identifiers&) = delete;
    std::uint32_t thread();
    std::pair<std::uint32_t,int> process(Files& files);
private:
    std::mutex mutex_;
    int fd_{-1};
    std::uint32_t next_{};
    std::uint32_t reserve(unsigned count);
};

// What the two ends of a duplex pipe know of each other, in memory that
// follows them between processes. A socket does not tell its writer how much
// the other end has yet to read.
class PipeMeter {
public:
    struct Flow {
        std::atomic<std::uint64_t> sent, taken;           // bytes in the socket
        std::atomic<std::uint64_t> marks_sent, marks_taken; // of these, message lengths
    };
    struct Page { Flow flows[2]; std::atomic<std::uint32_t> dropped; };
    static std::shared_ptr<PipeMeter> create();
    static std::shared_ptr<PipeMeter> adopt(int fd); // takes the descriptor
    ~PipeMeter();
    PipeMeter(const PipeMeter&) = delete;
    PipeMeter& operator=(const PipeMeter&) = delete;
    Page& page() const { return *page_; }
    int descriptor() const { return fd_; }
private:
    PipeMeter(int fd, Page* page) : fd_(fd), page_(page) {}
    int fd_;
    Page* page_;
};

class Pipe {
public:
    using Ptr = std::shared_ptr<Pipe>;
    static std::array<Ptr, 2> create(unsigned capacity_hint = 0);
    static std::array<Ptr, 2> duplex(unsigned inbound = 0, unsigned outbound = 0);
    unsigned capacity() const;
    static Ptr inherited_stream(unsigned index);
    static unsigned standard_type(unsigned index);
    // One end of a pipe on its way between processes.
    static Ptr adopt(int fd, bool readable, bool writable) {
        auto pipe = Ptr(new Pipe(fd,readable));
        pipe->writable_ = writable;
        return pipe;
    }
    // One end of a duplex pipe. `side` tells the two ends apart.
    static Ptr adopt(int fd, int meter, unsigned side);
    int copy_descriptor() const; // the caller closes it
    int copy_meter() const;
    unsigned side() const { return side_; }
    bool other_end(const Pipe& pipe) const { return meter_ && meter_ == pipe.meter_ && side_ != pipe.side_; }
    ~Pipe();
    Pipe(const Pipe&) = delete;
    Pipe& operator=(const Pipe&) = delete;

    bool readable() const { return readable_; }
    bool writable() const { return writable_; }
    std::optional<std::size_t> try_read(void* data, std::size_t bytes);
    std::size_t try_write(const void* data, std::size_t bytes);
    void disconnect() noexcept;
    bool peer_closed() const noexcept; // nobody can read what is written now
    unsigned asked{4096};              // the size that CreatePipe's caller wanted
    std::size_t queued() const;        // bytes that the other end has yet to read
    // Duplex pipes only. Payload counts leave out the lengths of messages.
    void mark(bool sent, std::size_t bytes);
    std::uint64_t payload_sent() const;
    std::uint64_t payload_taken() const; // of what this end sent
    void drop() noexcept;                // by the server: unread data is lost
    bool dropped() const { return meter_ && meter_->page().dropped.load(); }
    std::size_t read(void* data, std::size_t size, Cancellation& stop);
    std::size_t write(const void* data, std::size_t size, Cancellation& stop);
    bool nowait() const { return nowait_.load(); }
    void nowait(bool mode);
    std::pair<std::size_t, std::size_t> peek(void* data, std::size_t size);

private:
    friend class Child;
    friend class PipeDirectory;
    Pipe(int fd, bool readable, bool duplex = false)
        : fd_(fd), readable_(readable), writable_(duplex || !readable) {}
    int fd_;
    bool readable_, writable_;
    std::shared_ptr<PipeMeter> meter_;
    unsigned side_{};
    std::atomic<bool> nowait_{};
    std::mutex mutex_;
};

// A private socket on which one process answers the requests of another:
// between a child and the process that launched it, where it also starts a
// suspended child, or to the station of any process of the prefix.
class Link {
public:
    using Bytes = std::vector<std::uint8_t>;
    struct Message { Bytes data; Descriptors fds; };
    explicit Link(int fd) : fd_(fd) {}
    ~Link();
    Link(const Link&) = delete;
    Link& operator=(const Link&) = delete;
    // Parent: one request and its answer. Empty when the child is gone.
    Bytes request(std::span<const std::uint8_t> data) { return exchange(data,{}).data; }
    Message exchange(std::span<const std::uint8_t> data, std::span<const int> fds);
    // Child: the next request, empty when the parent is gone.
    Message receive();
    bool send(std::span<const std::uint8_t> data, std::span<const int> fds = {});
    // An answer. Descriptors stay here until the other side has its own.
    bool answer(const Message& message);
    // Wake both sides for good.
    void close() noexcept;
private:
    int fd_;
    std::mutex exchange_;
};
// A socket by its name in a directory: listening, or connected to it. -1: no.
int local_socket(int directory, const std::string& name, bool listening);

// A handle that a child has from the start, with its value.
struct Inherited { std::uint64_t token; Transfer handle; };
// In a child: what CreateProcess passed on. Each call after the first gives none.
std::vector<Inherited> inherited_handles();

// The first byte of the message that starts a child.
constexpr std::uint8_t start_child = 1;
// In a child: the link, and whether it has to wait for its start.
std::shared_ptr<Link> parent_link();
bool launched_suspended();

struct Redirect {
    Pipe::Ptr pipe;
    int standard = -1; // select an existing stdio stream, or -1 for /dev/null
    std::shared_ptr<File> file; // shares its position with the child
};

// Another process: one that this process launched, or any of the prefix.
class Child {
public:
    static std::shared_ptr<Child> attach(std::shared_ptr<Shared> arena, Shared::Ref place, std::uint32_t id);
    bool foreign() const { return foreign_; }
    Shared::Ref place() const { return place_; }
    const std::shared_ptr<Shared>& arena() const { return arena_; }
    static std::shared_ptr<Child> spawn(const File& image, std::vector<std::string> arguments,
                                        const std::array<Redirect, 3>& redirects,
                                        std::u16string environment, StartupFields startup,
                                        std::uint32_t guest_id, int identifiers, bool suspended,
                                        std::shared_ptr<Shared> arena, Shared::Ref place,
                                        std::vector<Inherited> handles);
    ~Child();
    unsigned resume_primary();
    // Asks the child's runtime (child_control.cpp). Empty: it has ended.
    Link::Bytes request(std::span<const std::uint8_t> data) { return exchange(data,{}).data; }
    Link::Message exchange(std::span<const std::uint8_t> data, std::span<const int> fds);
    // SuspendThread on a first thread that has not started; the prior count.
    std::optional<unsigned> hold_primary();
    bool started();
    // The message that starts a suspended child, made when it is resumed.
    void start_with(std::function<Link::Bytes()> order);
    void cancel_start();
    std::uint32_t id() const { return id_; }
    bool wait(std::uint32_t milliseconds, Cancellation& stop, bool primary = false);
    bool terminate(std::uint32_t exit_code);
    void notify_exit(std::function<void()> wake);
    // Each observer runs once with the final exit code, on the reaper
    // thread or immediately when the child has already been reaped.
    void on_exit(std::function<void(std::uint32_t)> observer);
    std::optional<std::uint32_t> exit_code(bool primary = false);
    ChildReport join();

private:
    std::uint32_t id_{}, host_pid_{};
    std::shared_ptr<Shared> arena_;
    Shared::Ref place_;
    std::shared_ptr<Link> link_;
    bool started_{}, foreign_{};
    unsigned holds_{}; // further suspensions before the start
    std::function<Link::Bytes()> order_;
    std::mutex mutex_;
    std::condition_variable changed_;
    std::optional<std::uint32_t> code_, primary_code_, termination_;
    ChildReport report_;
    std::function<void()> wake_;
    std::vector<std::function<void(std::uint32_t)>> observers_;
};

} // namespace darwin
} // namespace transmute::win64
