#pragma once

#include "win64/host/darwin/shared.hpp"
#include "win64/memory.hpp"
#include "win64/runtime/completion.hpp"
#include "win64/runtime/wait_source.hpp"

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <utility>

namespace transmute::win64 {

class Jobs;

// This process's reference to a Windows job object, shared by all of its
// handles to that job. The job itself lives in the arena of the prefix, so
// that a process's children, their children and every process with a handle
// see the same members and limits. JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE acts
// when the last process lets its reference go, also when it is killed.
class Job {
public:
    Job(std::shared_ptr<darwin::Shared::Share> share, Jobs& jobs) : share_(std::move(share)), jobs_(jobs) {}
    Job(const Job&) = delete;
    Job& operator=(const Job&) = delete;

    void assign(darwin::Shared::Ref process); // throws FileError
    bool contains(darwin::Shared::Ref process) const;
    // Ends every member but this process. True when this one is a member.
    bool terminate(std::uint32_t code);
    // QueryInformationJobObject and SetInformationJobObject, Win32 results.
    Va query(Memory& memory, std::uint32_t kind, Va data, std::uint32_t size, Va returned);
    Va set(Memory& memory, std::uint32_t kind, Va data, std::uint32_t size);
    WaitSource wait_source();
    std::pair<unsigned,std::uint32_t> place() const { return {share_->index(),share_->generation()}; }

private:
    std::shared_ptr<darwin::Shared::Share> share_;
    Jobs& jobs_;
};

// The jobs that this process uses, and the completion ports it gave to some
// of them. A port gets its job's messages for as long as the job has
// members, also after this process has closed its handles to the job.
//
// Messages follow JOBOBJECT_ASSOCIATE_COMPLETION_PORT: the packet's byte
// count is the JOB_OBJECT_MSG_* code, its key is the association's key and
// its OVERLAPPED pointer is the process ID (0 for job-wide messages).
class Jobs {
public:
    explicit Jobs(CompletionPorts* ports) : ports_(ports) {}
    void bind_shared(std::shared_ptr<darwin::Shared> arena);

    std::shared_ptr<Job> create(std::u16string_view path); // throws FileError
    std::shared_ptr<Job> wrap(const darwin::Shared::Made& made);
    std::shared_ptr<Job> adopt(unsigned index, std::uint32_t generation);
    // The innermost job of this process, or null.
    std::shared_ptr<Job> own();
    bool in_job(darwin::Shared::Ref process);

    // The exit of a direct child is announced once its exit code is known here.
    void started(std::uint32_t child);
    void finished(std::uint32_t child);
    // Moves the messages of the arena to the ports.
    void deliver();
    void associate(unsigned index, std::uint32_t generation, Va port, Va key);

private:
    using Key = std::pair<unsigned,std::uint32_t>;
    CompletionPorts* ports_;
    std::shared_ptr<darwin::Shared> arena_;
    std::mutex mutex_;    // jobs_, running_ and bindings_
    std::mutex delivery_; // keeps the messages in order; taken first
    std::map<Key,std::weak_ptr<Job>> jobs_;
    std::map<Key,CompletionPorts::Binding> bindings_;
    std::set<std::uint32_t> running_;
};

} // namespace transmute::win64
