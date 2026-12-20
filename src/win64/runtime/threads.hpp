#pragma once

#include "win64/memory.hpp"

#include <optional>
#include <span>
#include <string_view>

namespace transmute::win64 {

class Call;
struct GuestThread;

// Process-local synchronization namespace. Each live guest worker has a
// native thread; its TEB, TLS and guest entry/exit run entirely in RunThread.
class ThreadApi {
public:
    using RunThread = std::function<unsigned(unsigned id, Va entry, std::span<const Va> arguments)>;
    explicit ThreadApi(RunThread run);
    ~ThreadApi();
    ThreadApi(const ThreadApi&) = delete;
    ThreadApi& operator=(const ThreadApi&) = delete;

    using ExternalWait = std::function<std::function<bool()>(Va, std::function<void()>)>;
    void bind_waits(ExternalWait source);
    std::function<void()> io_event(Va handle);
    static bool supports(std::string_view name);
    std::optional<Va> dispatch(std::string_view name, Call& call);

    // QueueUserAPC may target a suspended thread before its first entry.
    void deliver_apcs(GuestThread& thread);

    // Interrupted waits leave through the worker wrapper. An ordinary
    // join_all waits for active callbacks and propagates worker errors.
    void request_stop();
    void join_all();

private:
    struct Impl;
    std::shared_ptr<Impl> impl_;
    ExternalWait external_wait_;
};

} // namespace transmute::win64
