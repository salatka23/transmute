#pragma once

#include "win64/abi/guest.hpp"

#include <cstring>
#include <string>

namespace transmute::win64 {

// A native subsystem that serializes shared state (the USER lock) must not
// hold it while guest code runs on this thread: another guest thread may
// need it to answer the very request that guest code is waiting for. The
// owner installs itself for the thread while it holds the state; every
// guest callback releases it first and restores it afterwards.
class Callout {
public:
    virtual unsigned leave() = 0;            // release; the result restores it
    virtual void enter(unsigned token) = 0;  // reacquire on the same thread
protected:
    ~Callout() = default;
};
inline thread_local Callout* active_callout{};

// Service-facing view of a Win64 call. The native implementation receives
// ordinary C++ arguments through AAPCS64 and sees guest pointers only as VAs.
class Call {
    GuestThread* thread_{};
    std::span<const Va> arguments_;
    bool own_arguments_{};                    // arguments_ replace the thread's
    unsigned last_error_{}, native_status_{};

    template<class T>
    std::basic_string<T> string(Va address, std::size_t limit) const {
        std::basic_string<T> text;
        for (std::size_t i = 0; i < limit; ++i) {
            const T value = memory.read<T>(address + i * sizeof(T));
            if (!value) return text;
            text.push_back(value);
        }
        throw std::runtime_error("unterminated guest string");
    }

public:
    Memory& memory;
    // The caller imports this service from msvcrt.dll or msvcr120.dll, whose
    // number formats and error rules predate the Universal C Runtime.
    bool legacy_crt{};
    // Only msvcrt.dll also keeps the loose format grammar of the 1990s: no hh
    // size, %n enabled, and unknown conversions that print themselves.
    bool msvcrt{};
    explicit Call(GuestThread& thread) : thread_(&thread), memory(thread.memory) {}
    Call(Memory& m, std::span<const Va> args) : arguments_(args), memory(m) {}
    // Another service on behalf of the same guest thread, with its own
    // arguments. Errors and callbacks belong to that thread.
    Call(const Call& caller, std::span<const Va> args)
        : thread_(caller.thread_), arguments_(args), own_arguments_(true), memory(caller.memory) {}

    // A guest thread issued this call (not a native nested request).
    bool has_thread() const { return thread_ != nullptr; }
    // Native tests without a guest thread use a single synthetic caller.
    unsigned process_id() const {
        return thread_ ? memory.read<unsigned>(thread_->cpu.gs_base + 0x40) : 1;
    }
    unsigned thread_id() const {
        return thread_ ? memory.read<unsigned>(thread_->cpu.gs_base + 0x48) : 1;
    }

    Va image_base() const { // PEB.ImageBaseAddress
        return thread_ ? memory.read<Va>(memory.read<Va>(thread_->cpu.gs_base + 0x60) + 0x10) : 0;
    }

    Va arg(unsigned index) const {
        if (thread_ && !own_arguments_) return thread_->argument(index);
        if (index >= arguments_.size()) throw std::out_of_range("missing service argument");
        return arguments_[index];
    }

    template<class T> T fp(unsigned index) const {
        static_assert(std::is_same_v<T, float> || std::is_same_v<T, double>);
        if (thread_ && !own_arguments_ && index < 4) {
            T value;
            std::memcpy(&value, thread_->cpu.xmm[index], sizeof(T));
            return value;
        }
        auto bits = arg(index);
        T value;
        std::memcpy(&value, &bits, sizeof(T));
        return value;
    }

    // The calling thread's TEB, or 0 without a guest thread.
    Va teb() const { return thread_ ? thread_->cpu.gs_base : 0; }

    // Win64 scalar FP results use XMM0, independent of the integer return
    // slot filled by GuestThread::complete. Copy bits to preserve NaN payloads.
    template<class T> void return_float(T value) {
        static_assert(std::is_same_v<T, float> || std::is_same_v<T, double>);
        if (!thread_) throw std::logic_error("floating-point return outside guest execution");
        std::memcpy(thread_->cpu.xmm[0], &value, sizeof(value));
    }

    // A native caller may need a more specific status than the equivalent
    // Win32 last-error code. Keep that information local to the dispatch.
    unsigned native_status() const { return native_status_; }
    Va protected_close() {
        native_status_ = 0xc0000235u; // STATUS_HANDLE_NOT_CLOSABLE
        error(6);
        return 0;
    }
    void error(unsigned value) {
        if (thread_) memory.write(thread_->cpu.gs_base + 0x68, value);
        else last_error_ = value;
    }
    unsigned error() const {
        return thread_ ? memory.read<unsigned>(thread_->cpu.gs_base + 0x68) : last_error_;
    }
    std::u16string wide(Va address, std::size_t limit = 32768) const {
        return string<char16_t>(address, limit);
    }
    std::string narrow(Va address, std::size_t limit = 32768) const {
        return string<char>(address, limit);
    }
    Va callback(Va target, std::span<const Va> args) {
        if (!thread_) throw std::runtime_error("callback outside guest execution");
        Outside outside;
        return thread_->call(target, args);
    }
    // An exception the callback does not handle ends it with the result zero.
    Va callback_guarded(Va target, std::span<const Va> args) {
        if (!thread_) throw std::runtime_error("callback outside guest execution");
        Outside outside;
        return thread_->call_guarded(target, args);
    }
    Va callback_fp(Va target, std::span<const Va> args, const CallbackFp& layout) {
        if (!thread_) throw std::runtime_error("callback outside guest execution");
        Outside outside;
        return thread_->call_fp(target, args, layout);
    }
    // Process teardown asks every guest thread to stop. A service that
    // blocks for input must return once this is set.
    bool stopping() const {
        return thread_ && thread_->stop && thread_->stop->load(std::memory_order_relaxed);
    }
    // The thread ended inside a callback: no further guest code runs on it.
    bool exited() const { return thread_ && thread_->exited; }

private:
    struct Outside {
        Callout* owner;
        unsigned token{};
        Outside() : owner(active_callout) {
            if (owner) {
                active_callout = nullptr;
                token = owner->leave();
            }
        }
        ~Outside() {
            if (!owner) return;
            owner->enter(token);
            active_callout = owner;
        }
        Outside(const Outside&) = delete;
        Outside& operator=(const Outside&) = delete;
    };
};

} // namespace transmute::win64
