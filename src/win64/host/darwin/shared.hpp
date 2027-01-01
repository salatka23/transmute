#pragma once

#include <os/lock.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace transmute::win64 {

class Files;

// The state of an event, mutex, semaphore or timer. It lives in its process,
// or in the arena once another process can use the object.
struct SyncState {
    std::uint32_t count{}, maximum{};
    std::uint32_t pulses{}, pulse_tokens{}, waiting{}; // PulseEvent and the threads it can release
    std::uint8_t manual{}, abandoned{};
    std::uint16_t owner_process{};  // index of the owner's process in the arena
    std::uint32_t owner_thread{};   // its guest thread ID
    std::uint64_t owner{};          // its host thread; 0: a mutex without owner
    std::uint32_t epoch{};          // counts the settings of a timer
};

namespace darwin {

// The processes and kernel objects that the runners of one prefix share: a
// file in the prefix that each of them maps. It holds no guest memory. The
// file belongs to the running processes; the first one clears it.
//
// One lock guards the whole file. It is held for a few memory accesses at a
// time, and taken over when its holder dies. A process that waits for shared
// state sleeps on its own monitor: whoever changes the state rings the bell
// of each process that waits, and a thread there wakes the monitor.
class Shared {
public:
    static constexpr unsigned process_count = 512, object_count = 8192, name_units = 520;
    static constexpr unsigned none = 0xffff;
    using Mask = std::array<std::uint64_t,process_count/64>;
    static bool test(const Mask& mask, unsigned index) { return mask[index/64] >> index%64 & 1; }
    static void mark(Mask& mask, unsigned index, bool on = true) {
        const auto bit = std::uint64_t{1} << index%64;
        mask[index/64] = on ? mask[index/64] | bit : mask[index/64] & ~bit;
    }
    static bool empty(const Mask& mask) {
        for (const auto word : mask) if (word) return false;
        return true;
    }

    enum class Life : std::uint32_t { free, starting, running, ended };
    struct Process {
        Life life;
        std::uint32_t generation, id, parent, host;
        std::uint32_t starter;            // the host process that is launching it
        std::uint64_t started;            // by the host's clock
        std::uint64_t ended;              // order of endings, to reuse the oldest first
        std::uint32_t has_code, code, has_primary, primary, has_termination, termination;
        std::atomic<std::uint32_t> bell, asleep, station_wanted, job_watch;
        char station[48];                 // the socket that answers other processes
        char16_t path[name_units];        // of the image
    };
    struct JobMessage { std::uint32_t message, process; };
    struct Job {
        std::array<std::byte,144> limits; // JOBOBJECT_EXTENDED_LIMIT_INFORMATION as set
        std::uint32_t ui, end_action, filter, total, signaled;
        std::array<std::byte,8> cpu_rate;
        Mask members;                     // processes ever in the job, while their entry exists
        std::uint32_t port_process;       // index+1 of the process with the completion port
        std::uint32_t head, tail;
        std::array<JobMessage,64> log;    // messages the port's process has not yet taken
    };
    struct Object {
        std::uint32_t generation, units;
        SyncState sync;
        Mask holders, waiters;            // processes with a handle, and with a waiting thread
        Job job;
        char16_t name[name_units];        // full path in the object namespace, or empty
    };

    // Null when the prefix has no usable arena; objects then stay local.
    static std::shared_ptr<Shared> open(Files& files);
    ~Shared();
    Shared(const Shared&) = delete;
    Shared& operator=(const Shared&) = delete;

    // Holds the arena's lock. Bells ring when it is released.
    class Hold {
    public:
        explicit Hold(Shared& shared) : shared_(shared) { shared.lock(); }
        ~Hold();
        Hold(const Hold&) = delete;
        Hold& operator=(const Hold&) = delete;
        void ring(const Mask& processes) { for (std::size_t i = 0; i < bells_.size(); ++i) bells_[i] |= processes[i]; }
        void ring(unsigned process) { mark(bells_,process); }
        void kill(unsigned process, std::uint32_t code); // after the release
    private:
        Shared& shared_;
        Mask bells_{};
        std::vector<int> victims_;
    };

    // ---- This process ----
    unsigned self() const { return self_; }
    // Register, or take the entry that the parent reserved.
    void enter(std::uint32_t id, std::uint32_t parent, std::u16string_view path, int reserved = -1);
    void primary_ended(std::uint32_t code);
    // Runs on the bell's thread, whenever something may have changed.
    void on_bell(std::function<void()> wake);
    // The program has ended, and its handles close one by one: closing a job
    // no longer ends this process, which has yet to report.
    void ending() { ending_ = true; }
    // The host may destroy what the wakes refer to after this.
    void silence();
    // The last thing: the exit code, and the end of all its handles.
    void leave(std::uint32_t code);

    // ---- Other processes ----
    struct Ref { unsigned index{none}; std::uint32_t generation{}; explicit operator bool() const { return index != none; } };
    // The entry of a child about to start. It joins this process's jobs
    // unless their limits or `breakaway` keep it out, and the jobs listed by
    // index and generation. Throws FileError as CreateProcess fails.
    using JobList = std::vector<std::pair<unsigned,std::uint32_t>>;
    Ref reserve(std::uint32_t id, std::uint32_t parent, std::u16string_view path,
                bool breakaway = false, const JobList& jobs = {});
    void launched(Ref child, int host);
    void cancel(Ref child);
    void ended(Ref process, std::optional<std::uint32_t> code = {});
    Ref find_process(std::uint32_t id);
    struct Status {
        std::uint32_t id{}, parent{}, host{};
        bool running{};
        std::optional<std::uint32_t> code, primary;
        std::u16string path;
    };
    std::optional<Status> status(Ref process);
    std::vector<Status> list();
    bool terminate(Ref process, std::uint32_t code);
    // Notes the exit code of a process that the caller is about to end.
    void condemn(Ref process, std::uint32_t code);
    // Notices the end of a process, however it ends.
    void watch(unsigned index);
    void on_end(Ref process, std::function<void()> ended);
    // A connection to the station of a process, which answers requests; -1
    // when it has ended. A process opens its station once another wants it.
    int connect(Ref process);
    bool station_wanted() const { return process(self_).station_wanted.load(); }
    int open_station(); // the listening socket

    // ---- Objects ----
    // A process's share of an object: it lives while some process has one.
    class Share {
    public:
        Share(std::shared_ptr<Shared> shared, unsigned index) : shared_(std::move(shared)), index_(index) {}
        ~Share();
        Share(const Share&) = delete;
        Share& operator=(const Share&) = delete;
        Object& object() const { return shared_->object(index_); }
        Shared& arena() const { return *shared_; }
        unsigned index() const { return index_; }
        std::uint32_t generation() const { return object().generation; }
    private:
        std::shared_ptr<Shared> shared_;
        unsigned index_;
    };
    struct Made { std::shared_ptr<Share> share; std::uint8_t type{}; bool existed{}; };
    // Creates an object, or finds the one with this name whatever its type.
    // Empty when the arena cannot hold it.
    Made create(std::u16string_view name, std::uint8_t type, const SyncState& state);
    Made find(std::u16string_view name, bool insensitive);
    // An object that another process refers to by number.
    Made adopt(unsigned index, std::uint32_t generation);
    // Keeps the object alive for a process that has yet to adopt it.
    void lend(unsigned index, std::uint32_t generation, unsigned process);
    std::uint8_t type(unsigned index) const { return map_->types[index]; }
    // Abandons the mutexes of a thread of this process that ends.
    void abandon(std::uint64_t owner);
    // Calls `body` for every job this process (or another) belongs to.
    void each_job(Hold& hold, unsigned process, const std::function<void(unsigned index, Object&)>& body);

    Process& process(unsigned index) const { return map_->processes[index]; }
    Object& object(unsigned index) const { return map_->objects[index]; }
    bool contains(const Ref& ref) const {
        return ref.index < process_count && process(ref.index).generation == ref.generation;
    }
    // ---- Jobs, by index of a job that this process holds ----
    void assign(unsigned job, Ref process); // throws FileError
    void limit_job(unsigned job, const std::array<std::byte,144>& limits);
    std::vector<std::uint32_t> members(unsigned job); // IDs of the running ones
    // Sends the job's messages here, first for its present members. False
    // when they already go somewhere.
    bool announce_job(unsigned job);
    // The next message for this process, if `settled` accepts its process.
    // One without a message code tells that no more will come.
    std::optional<JobMessage> next_message(unsigned job, std::uint32_t generation,
                                           const std::function<bool(std::uint32_t)>& settled);
    // Ends the members. With `spare` this process only learns that it is one.
    bool terminate_job(Hold& hold, Object& job, std::uint32_t code, bool spare = false);

private:
    struct Map {
        std::uint32_t magic, version;
        std::atomic<std::uint32_t> owner, passes; // the lock: the holder's host process, and a count
        std::uint32_t high, process_high;         // entries past these were never used
        std::uint64_t endings;
        Process processes[process_count];
        std::uint8_t types[object_count];         // ObjectType; 0: free
        std::uint32_t hashes[object_count];
        Object objects[object_count];
    };
    struct Watch;
    Shared() = default;
    void lock();
    void unlock();
    static bool alive(const Process& process);
    unsigned free_process(Hold& hold);
    void reap(Hold& hold, unsigned index);
    void drop(Hold& hold, unsigned object, unsigned process);
    void job_message(Hold& hold, Object& job, std::uint32_t message, std::uint32_t process);
    void admit(Hold& hold, Object& job);
    void join(Hold& hold, Object& job, unsigned process);
    bool populated(const Object& job) const;
    void settle(unsigned object);
    void notice(Hold& hold, unsigned process);
    void notice_members(Hold& hold, const Object& job);
    void guard_jobs();
    void ring(unsigned index);
    void fire(Ref ref);
    std::shared_ptr<Share> share(Hold& hold, unsigned index); // with the lock held
    std::string station(Ref process);
    void listen();
    int search(Hold& hold, std::u16string_view name, bool insensitive, std::uint32_t* out_hash = nullptr);

    Map* map_{};
    int file_{-1}, directory_{-1};
    unsigned self_{none};
    std::uint32_t host_{};
    std::weak_ptr<Shared> weak_;
    alignas(128) os_unfair_lock local_lock_ = OS_UNFAIR_LOCK_INIT;
    std::unordered_map<unsigned,unsigned> shares_; // of this process, by object; under the arena's lock
    std::mutex mutex_; // wakes_, watches_
    std::vector<std::function<void()>> wakes_;
    std::unordered_map<std::uint64_t,std::shared_ptr<Watch>> watches_;
    std::thread bell_thread_;
    std::atomic_bool stopping_{}, ending_{};
};

} // namespace darwin
} // namespace transmute::win64
