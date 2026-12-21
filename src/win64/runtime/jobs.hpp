#pragma once

#include "win64/memory.hpp"
#include "win64/runtime/completion.hpp"
#include "win64/runtime/wait_source.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <vector>

namespace transmute::win64 {

namespace darwin { class Child; }

// A Windows job object, shared by every handle that refers to it. Members are
// direct children of this runner and, optionally, this process itself; a
// child's own descendants live in another runner and are not tracked.
//
// Messages follow JOBOBJECT_ASSOCIATE_COMPLETION_PORT: the packet's byte
// count is the JOB_OBJECT_MSG_* code, its key is the association's key and
// its OVERLAPPED pointer is the process ID (0 for job-wide messages).
class Job : public std::enable_shared_from_this<Job> {
public:
    using ChildPtr = std::shared_ptr<darwin::Child>;
    static constexpr std::uint32_t kill_on_close = 0x2000, breakaway_ok = 0x800, silent_breakaway = 0x1000;

    explicit Job(CompletionPorts* ports) : ports_(ports) {}
    Job(const Job&) = delete;
    Job& operator=(const Job&) = delete;

    // `child` is null for the calling process. Throws FileError.
    void assign(const ChildPtr& child, std::uint32_t id);
    bool contains(std::uint32_t id) const;
    std::uint32_t limit_flags() const;
    void terminate(std::uint32_t code);
    // Every handle is closed: JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE applies.
    void handles_closed();
    // QueryInformationJobObject and SetInformationJobObject, Win32 results.
    Va query(Memory& memory, std::uint32_t kind, Va data, std::uint32_t size, Va returned);
    Va set(Memory& memory, std::uint32_t kind, Va data, std::uint32_t size);
    WaitSource wait_source(std::function<void()> wake);

private:
    struct Member {
        ChildPtr child;
        std::uint32_t id;
        bool active;
    };
    void post(std::uint32_t message, Va process);
    void exited(std::uint32_t id, std::uint32_t code);

    CompletionPorts* ports_;
    mutable std::mutex mutex_;
    std::vector<Member> members_;
    std::array<std::byte,144> limits_{}; // JOBOBJECT_EXTENDED_LIMIT_INFORMATION as set
    std::uint32_t ui_restrictions_{}, end_of_job_action_{}, completion_filter_{};
    std::array<std::byte,8> cpu_rate_{};
    std::uint32_t total_{}, active_{};
    std::optional<CompletionPorts::Binding> port_;
    bool signaled_{};
    std::function<void()> wake_;
};

// One per CreateJobObject or OpenJobObject; duplicated handles share it.
struct JobHandle {
    std::shared_ptr<Job> job;
    explicit JobHandle(std::shared_ptr<Job> job) : job(std::move(job)) {}
    ~JobHandle() { job->handles_closed(); }
};

} // namespace transmute::win64
