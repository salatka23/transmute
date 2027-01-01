#pragma once

#include "win64/cpu.hpp"
#include "win64/memory.hpp"
#include "win64/host/darwin/shared.hpp"
#include "win64/runtime/object_names.hpp"
#include "win64/runtime/user_sync.hpp"
#include "win64/runtime/wait_source.hpp"

#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace transmute::win64 {

class Call;
struct ThreadFailure;
class VirtualMemory;
struct Transfer;
struct GuestThread;

// TerminateThread: unwinds the target's host frames at its next attention
// point without running guest cleanup or DLL_THREAD_DETACH.
struct ThreadTerminated { unsigned code; };

// Process-local synchronization namespace. Each live guest worker has a
// native thread; its TEB, TLS and guest entry/exit run entirely in RunThread.
class ThreadApi {
public:
    using RunThread = std::function<unsigned(unsigned id, Va entry, std::span<const Va> arguments)>;
    explicit ThreadApi(RunThread run, VirtualMemory* vm = nullptr);
    unsigned virtual_processor(unsigned current);
    struct ThreadInfo { unsigned id; int priority; };
    std::vector<ThreadInfo> live_threads() const;
    bool has_live_thread(unsigned id) const;
    ~ThreadApi();
    ThreadApi(const ThreadApi&) = delete;
    ThreadApi& operator=(const ThreadApi&) = delete;

    using ExternalWait = std::function<WaitSource(Va, std::function<void()>)>;
    void bind_waits(ExternalWait source);
    void bind_ids(unsigned primary, std::function<unsigned()> allocate);
    // Signal an event object from any host thread. Overlapped I/O resets
    // the event when it starts; WSAEventSelect does not.
    std::function<void()> io_event(Va handle, bool reset = true);
    // Capture the issuing thread while submitting overlapped I/O.
    std::function<void(unsigned,unsigned)> io_apc(Va callback, Va overlap);
    // The same for a native routine: (context, status block, 0).
    std::function<void(unsigned,unsigned)> native_apc(Va callback, Va context, Va block);
    static bool supports(std::string_view name);
    std::optional<Va> dispatch(std::string_view name, Call& call);
    // Locks and waits on guest memory, already identified by UserSync::find.
    Va user_sync(UserSync::Op op, Call& call);

    // The NT view of the same objects (nt_objects.cpp). Failures are
    // ThreadFailure with a Win32 error. An unnamed object has no path.
    ObjectNames& object_names();
    // Named objects are shared through the arena from now on.
    void bind_shared(std::shared_ptr<darwin::Shared> arena);
    // This process's object for one that another process has made.
    std::shared_ptr<void> wrap(const darwin::Shared::Made& made);
    // Handles for another process; empty for a handle of another table.
    // Both throw ThreadFailure. `exact` 0: any free handle.
    std::optional<Transfer> export_handle(Va handle);
    Va import_handle(const Transfer& from, unsigned access, unsigned flags, Va exact = 0);
    std::vector<Va> inheritable() const;
    // What another process asks of a thread here. Suspend and Resume return
    // the previous count and take thread 0 for all; Status returns the exit
    // code. The context goes through `cpu`. Throws ThreadFailure.
    enum class Remote : std::uint8_t { Suspend, Resume, Terminate, Get, Set, Status };
    unsigned remote(unsigned thread, Remote operation, unsigned value = 0, Cpu* cpu = nullptr);
    struct ObjectRequest {
        ObjectType type{};
        std::u16string path;
        unsigned access{UINT32_MAX}, flags{};
        bool manual{};
        unsigned count{}, maximum{}; // initial state or owner; semaphore limit
        std::u16string target;       // of a symbolic link
    };
    Va create_object(const ObjectRequest& request);
    // A handle to an existing object that find() returned.
    Va open_object(ObjectType type, std::shared_ptr<void> object, unsigned access, unsigned flags);
    // Objects of other kinds (directories, links and so on) that only need
    // handles: `payload` is the owner's data and lives with the object.
    Va insert_payload(const ObjectRequest& request, std::shared_ptr<void> payload);
    struct ObjectInfo {
        ObjectType type{};
        std::u16string path;
        std::shared_ptr<void> object, payload;
        unsigned access{}, flags{}, handles{};
        bool manual{}, abandoned{}, owned{};
        int count{}; // signal state; a mutex counts down from 1
        unsigned maximum{}, thread{}; // semaphore limit; thread or owner ID
        std::int64_t remaining{};     // until a set timer is due, in 100 ns
    };
    std::optional<ObjectInfo> object_info(Va handle);
    // Rendezvous on a key: a waiter and a releaser leave together. Returns
    // false on timeout.
    bool keyed_event(const std::shared_ptr<void>& event, Va key, bool release, unsigned milliseconds);
    // NtAlertThreadByThreadId: a one-shot flag of the thread.
    bool alert(unsigned thread);
    bool known_thread(unsigned thread); // running, or ended with a handle open
    bool wait_alert(unsigned milliseconds);
    // An APC with three arguments; false when the thread has ended.
    bool queue_apc(Va thread, Va callback, std::span<const Va> arguments);
    bool apc_pending() const;
    // Call `wake` whenever an APC is queued to this thread, for a wait outside
    // the monitor. It runs under the monitor lock. Empty ends the wait.
    void interrupt_with(std::function<void()> wake);
    // Run the calling thread's queued APCs; false when there were none.
    bool test_alert(Call& call);
    unsigned thread_id();

    // SuspendThread, GetThreadContext and SetThreadContext. A guest thread
    // attaches before its first instruction. begin() parks a thread created
    // suspended, then returns its (possibly edited) entry context.
    void attach(GuestThread& thread);
    void detach(GuestThread& thread);
    Cpu begin(const Cpu& entry);

    // QueueUserAPC may target a suspended thread before its first entry.
    void deliver_apcs(GuestThread& thread);
    bool queue_io_apc(Va callback, Va first, Va second, Va third);

    // ExitThread may retire the initial guest thread while the host
    // main thread remains responsible for final process teardown.
    bool begin_exit();
    void retire_primary(unsigned code);
    void wait_for_stop();

    // Interrupted waits leave through the worker wrapper. An ordinary
    // join_all waits for active callbacks and propagates worker errors.
    void request_stop();
    void join_all();

private:
    std::function<void(unsigned,unsigned)> completion_apc(Va callback, Va overlap,
                                                          std::function<std::array<Va,3>(unsigned,unsigned)> arguments);
    void attend(GuestThread& thread);
    struct Impl;
    std::shared_ptr<Impl> impl_;
};

} // namespace transmute::win64
