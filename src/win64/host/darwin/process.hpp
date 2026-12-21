#pragma once

#include "win64/child_report.hpp"
#include "win64/cancellation.hpp"

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace transmute::win64 {

class File;
class Files;

namespace darwin {

std::optional<std::u16string> inherited_environment();
int inherited_image_descriptor();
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

class Pipe {
public:
    using Ptr = std::shared_ptr<Pipe>;
    static std::array<Ptr, 2> create(unsigned capacity_hint = 0);
    static std::array<Ptr, 2> duplex(unsigned inbound = 0, unsigned outbound = 0);
    unsigned capacity() const;
    static Ptr inherited_stream(unsigned index);
    static unsigned standard_type(unsigned index);
    ~Pipe();
    Pipe(const Pipe&) = delete;
    Pipe& operator=(const Pipe&) = delete;

    bool readable() const { return readable_; }
    bool writable() const { return writable_; }
    std::optional<std::size_t> try_read(void* data, std::size_t bytes);
    std::size_t try_write(const void* data, std::size_t bytes);
    void disconnect() noexcept;
    std::size_t queued() const;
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
    std::atomic<bool> nowait_{};
    std::mutex mutex_;
};

struct Redirect {
    Pipe::Ptr pipe;
    int standard = -1; // select an existing stdio stream, or -1 for /dev/null
    std::shared_ptr<File> file; // shares its position with the child
};

class Child {
public:
    static std::shared_ptr<Child> spawn(const File& image, std::vector<std::string> arguments,
                                        const std::array<Redirect, 3>& redirects,
                                        std::u16string environment, std::uint32_t guest_id, int identifiers,
                                        bool suspended = false);
    ~Child();
    unsigned resume_primary();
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
    int start_fd_{-1};
    std::mutex mutex_;
    std::condition_variable changed_;
    std::optional<std::uint32_t> code_, primary_code_, termination_;
    ChildReport report_;
    std::function<void()> wake_;
    std::vector<std::function<void(std::uint32_t)>> observers_;
};

} // namespace darwin
} // namespace transmute::win64
