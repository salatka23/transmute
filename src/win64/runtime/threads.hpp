#pragma once

#include "win64/cpu.hpp"
#include "win64/memory.hpp"
#include "win64/runtime/wait_source.hpp"

#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace transmute::win64 {

class Call;
class VirtualMemory;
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
    static bool supports(std::string_view name);
    std::optional<Va> dispatch(std::string_view name, Call& call);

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
    void attend(GuestThread& thread);
    struct Impl;
    std::shared_ptr<Impl> impl_;
};

} // namespace transmute::win64
