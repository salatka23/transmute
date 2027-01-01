#include "win64/runtime/service_table.hpp"

#include <algorithm>
#include <utility>

namespace transmute::win64 {
namespace {

void add(Counters& total, const Counters& c) {
    total.interpreted += c.interpreted;
    total.jit_instructions += c.jit_instructions;
    total.jit_blocks += c.jit_blocks;
    total.guest_jit_instructions += c.guest_jit_instructions;
    total.guest_jit_blocks += c.guest_jit_blocks;
    total.fallback += c.fallback;
    total.translations += c.translations;
    total.cache_hits += c.cache_hits;
    total.invalidations += c.invalidations;
    total.translation_retries += c.translation_retries;
    total.code_bytes += c.code_bytes;
    total.persistent_stores += c.persistent_stores;
    total.persistent_hits += c.persistent_hits;
    total.indexed_blocks += c.indexed_blocks;
    total.indexed_misses += c.indexed_misses;
    total.fp_loops += c.fp_loops;
    total.fp_misses += c.fp_misses;
    total.call_regions += c.call_regions;
    total.call_misses += c.call_misses;
    total.native_links += c.native_links;
    total.decode_lower_ns += c.decode_lower_ns;
    total.publish_ns += c.publish_ns;
    total.arena_publishes += c.arena_publishes;
    total.slab_recycles += c.slab_recycles;
    total.guest_code_bytes += c.guest_code_bytes;
    total.exit_untranslated += c.exit_untranslated;
    total.exit_slot_conflict += c.exit_slot_conflict;
    total.exit_unlinked += c.exit_unlinked;
    total.exit_guest_code += c.exit_guest_code;
    total.exit_straddling += c.exit_straddling;
    total.exit_loop += c.exit_loop;
    total.exit_stale_rev += c.exit_stale_rev;
    total.exit_budget += c.exit_budget;
    total.exit_hops += c.exit_hops;
    total.exit_service += c.exit_service;
    total.exit_trap_or_fault += c.exit_trap_or_fault;
    total.vector_io_calls += c.vector_io_calls;
    total.commit_fp_calls += c.commit_fp_calls;
    total.flag_helper_calls += c.flag_helper_calls;
    total.slow_mem_calls += c.slow_mem_calls;
}

} // namespace

Va Runtime::tls_slot(Va teb, bool fiber, unsigned index) {
    if (fiber) return teb + 0x15000 + 8ull * index;
    if (index < 64) return teb + 0x1480 + 8ull * index;
    return teb + 0x12000 + 8ull * (index - 64);
}

Counters Runtime::counters() const {
    // All workers have joined before statistics are read.
    auto result = main_.engine.counters();
    add(result, worker_counters_);
    return result;
}

std::optional<Va> Runtime::tls_api(std::string_view name, Call& c, GuestThread& t) {
    if (name == "ExitThread" || name == "_endthreadex") {
        t.exited = true;
        t.exit_code = static_cast<unsigned>(c.arg(0));
        return 0;
    }
    const bool fiber = name.starts_with("Fls");
    if (!fiber && !name.starts_with("Tls")) return std::nullopt;
    const auto op = name.substr(3);
    auto& live = fiber ? fls_live_ : tls_live_;

    // Lock-free fast path for GetValue/GetValue2/SetValue using the atomic
    // allocation bitmap maintained by Alloc/Free.
    if (op == "GetValue" || op == "GetValue2") {
        const auto index = static_cast<unsigned>(c.arg(0));
        if (index >= live.size() || !live[index].load(std::memory_order_acquire)) {
            c.error(87);
            return 0;
        }
        if (op == "GetValue" && !fiber) c.error(0);
        return memory_.read<Va>(tls_slot(t.cpu.gs_base, fiber, index));
    }
    if (op == "SetValue") {
        const auto index = static_cast<unsigned>(c.arg(0));
        if (index >= live.size() || !live[index].load(std::memory_order_acquire)) {
            c.error(87);
            return 0;
        }
        memory_.write(tls_slot(t.cpu.gs_base, fiber, index), c.arg(1));
        return 1;
    }

    auto& entries = fiber ? fls_ : tls_;
    std::unique_lock lock(tls_mutex_);
    if (op == "Alloc") {
        auto it = std::find(entries.begin(), entries.end(), std::nullopt);
        if (it == entries.end()) { c.error(8); return 0xffffffffu; }
        *it = fiber ? c.arg(0) : 0;
        const auto index = static_cast<std::size_t>(it - entries.begin());
        live[index].store(true, std::memory_order_release);
        return index;
    }
    if (op == "Free") {
        const auto index = static_cast<unsigned>(c.arg(0));
        if (index >= entries.size() || !entries[index]) { c.error(87); return 0; }
        const auto destructor = *entries[index];
        std::vector<Va> pending;
        for (auto teb : tebs_) {
            const auto p = tls_slot(teb, fiber, index);
            if (destructor) {
                if (const auto value = memory_.read<Va>(p)) pending.push_back(value);
            }
            memory_.write<Va>(p, 0);
        }
        live[index].store(false, std::memory_order_release);
        entries[index].reset();
        lock.unlock();
        for (auto value : pending) t.call(destructor, std::array<Va, 1>{value});
        return 1;
    }
    return std::nullopt;
}

void Runtime::destroy_fls(GuestThread& t) {
    const Va teb = t.cpu.gs_base;
    for (unsigned index = 0; index < fls_.size(); ++index) {
        if (!fls_live_[index].load(std::memory_order_acquire)) continue;
        const auto p = tls_slot(teb, true, index);
        if (!memory_.read<Va>(p)) continue;
        std::unique_lock lock(tls_mutex_);
        const auto fn = fls_[index].value_or(0);
        if (!fn) continue;
        const auto value = memory_.read<Va>(p);
        if (!value) continue;
        memory_.write<Va>(p, 0);
        lock.unlock();
        t.call(fn, std::array<Va, 1>{value});
    }
}

void Runtime::leave_thread(GuestThread& t, unsigned id, unsigned code) {
    // ExitThread and a normal thread procedure return use the same path.
    // Keep the last thread's stack, TLS and loader state alive for
    // DLL_PROCESS_DETACH instead of also sending DLL_THREAD_DETACH.
    t.exited = false;
    destroy_fls(t);
    if (stopping_) return;
    // Apartment-owned factories must be released while their originating
    // guest TEB and stack can still run IUnknown callbacks.
    Call cleanup(t);
    if (com_ready_.load(std::memory_order_acquire)) com_.thread_exit(t.cpu.gs_base, &cleanup);
    if (automation_ready_.load(std::memory_order_acquire)) automation_.thread_exit(t.cpu.gs_base, &cleanup);
    if (stopping_) return;
    // Windows owned by the thread are destroyed while it can still run
    // their procedures.
    gui_.thread_exit(cleanup);
    if (stopping_) return;
    stl_sync_.thread_exit(threads_, id);
    std::lock_guard lock(modules_mutex_);
    if (stopping_) return;
    if (threads_.begin_exit()) {
        exit_process(t, code, false);
        return;
    }
    const auto order = order_;
    for (auto it = order.rbegin(); it != order.rend(); ++it)
        if (auto found = modules_.find(*it); found != modules_.end()) notify(t, found->second, 3);
}

void Runtime::release_thread(unsigned id, Va teb, Va allocation, Va size) {
    // A thread that ends on another fiber's stack (TEB DeallocationStack)
    // leaves its own stack to the converted fiber that still runs on it,
    // which another thread may switch to later.
    bool own_stack = true;
    try { own_stack = memory_.read<Va>(teb + 0x1478) == allocation; }
    catch (const MemoryFault&) {}
    stl_sync_.discard(id);
    gui_.thread_released(id);
    if (com_ready_.load(std::memory_order_acquire)) com_.thread_exit(teb);
    if (automation_ready_.load(std::memory_order_acquire)) automation_.thread_exit(teb);
    platform_.thread_exit(teb);
    signals_.thread_exit(teb);
    registry_.thread_exit(teb);
    crt_time_.thread_exit(teb);
    crt_locale_.thread_exit(teb);
    streams_.thread_exit(teb);
    crt_extra_thread_exit(teb);
    {
        std::lock_guard lock(crt_mutex_);
        crt_random_.erase(teb);
    }
    std::vector<Va> tls_blocks;
    {
        std::lock_guard modules_lock(modules_mutex_);
        {
            std::lock_guard lock(tls_mutex_);
            std::erase(tebs_, teb);
        }
        for (auto& [base, module] : modules_) {
            if (auto slot = module.tls_storage.extract(teb)) tls_blocks.push_back(slot.mapped());
        }
    }
    for (const Va block : tls_blocks) vm_.release(block);
    memory_.unmap(teb, 0x20000);
    if (own_stack) memory_.unmap(allocation, size);
}

void Runtime::release_worker(Worker& worker) {
    auto& [t, id, teb, allocation, size] = worker;
    release_thread(id, teb, allocation, size);
    std::lock_guard lock(tls_mutex_);
    add(worker_counters_, t.engine.counters());
    ++stats_.workers;
    stats_.worker_services += t.service_count;
    stats_.worker_callbacks += t.callbacks;
}

unsigned Runtime::worker(unsigned id, Va entry, std::span<const Va> arguments) {
    // Creation sites already switched to TSO order. This only covers a
    // future path that starts a guest worker without doing so.
    memory_.order_accesses();
    auto owner = std::make_unique<Worker>(memory_, options_, id);
    auto& t = owner->thread;
    // The cache owns this view through join and process detach, even if
    // this worker becomes the thread which executes DLL_PROCESS_DETACH.
    if (cache_) t.engine.attach(cache_->new_view());
    t.stop = &stopping_;
    setup_thread(t, id);
    const auto teb = owner->teb = t.cpu.gs_base;
    owner->allocation = t.stack.bottom;
    owner->size = t.stack.top - t.stack.bottom;
    unsigned result;
    threads_.attach(t);
    struct Detach {
        ThreadApi& threads;
        GuestThread& thread;
        ~Detach() { threads.detach(thread); }
    } detach{threads_, t};
    try {
        // A thread created suspended stops here, before loader notifications.
        const auto initial = t.entry_context(entry, arguments);
        const auto start = threads_.begin(initial);
        {
            std::lock_guard lock(modules_mutex_);
            const auto order = order_;
            for (auto module : order) setup_tls(teb, modules_.at(module));
            for (auto module : order)
                if (auto found = modules_.find(module); found != modules_.end()) notify(t, found->second, 2);
        }
        threads_.deliver_apcs(t);
        // Notifications and APCs reuse the stack below the entry frame, so
        // the return token is stored only now. An edited stack keeps its own.
        if (start.gpr[Rsp] == initial.gpr[Rsp]) memory_.write(start.gpr[Rsp], return_pc);
        auto rc = t.enter(start);
        if (!t.exited && !stopping_ && !arguments.empty()) CoreOps::callback_returned(*this, t, arguments[0]);
        result = t.exited ? t.exit_code : static_cast<unsigned>(rc);
        if (!stopping_) leave_thread(t, id, result);
    } catch (const ThreadTerminated& terminated) {
        // No FLS callbacks or DLL_THREAD_DETACH, but the last thread to
        // go still ends the process.
        result = terminated.code;
        t.exited = false;
        if (!stopping_) {
            stl_sync_.thread_exit(threads_, id);
            std::lock_guard lock(modules_mutex_);
            if (!stopping_ && threads_.begin_exit()) exit_process(t, result, true);
        }
    } catch (...) {
        // A failed worker may have a main thread blocked in a native pipe,
        // lock or completion port, outside the instruction dispatch loop.
        request_stop();
        release_worker(*owner);
        throw;
    }
    if (exit_owner_.load() == &t) exiting_worker_ = std::move(owner);
    else release_worker(*owner);
    return result;
}

} // namespace transmute::win64
