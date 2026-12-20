#pragma once

#include "win64/abi/guest.hpp"

#include <cstring>
#include <string>

namespace transmute::win64 {

// Service-facing view of a Win64 call. The native implementation receives
// ordinary C++ arguments through AAPCS64 and sees guest pointers only as VAs.
class Call {
    GuestThread* thread_{};
    std::span<const Va> arguments_;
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
    explicit Call(GuestThread& thread) : thread_(&thread), memory(thread.memory) {}
    Call(Memory& m, std::span<const Va> args) : arguments_(args), memory(m) {}

    // Native tests without a guest thread use a single synthetic caller.
    unsigned process_id() const {
        return thread_ ? memory.read<unsigned>(thread_->cpu.gs_base + 0x40) : 1;
    }
    unsigned thread_id() const {
        return thread_ ? memory.read<unsigned>(thread_->cpu.gs_base + 0x48) : 1;
    }

    Va arg(unsigned index) const {
        if (thread_) return thread_->argument(index);
        if (index >= arguments_.size()) throw std::out_of_range("missing service argument");
        return arguments_[index];
    }

    template<class T> T fp(unsigned index) const {
        static_assert(std::is_same_v<T, float> || std::is_same_v<T, double>);
        if (thread_ && index < 4) {
            T value;
            std::memcpy(&value, thread_->cpu.xmm[index], sizeof(T));
            return value;
        }
        auto bits = arg(index);
        T value;
        std::memcpy(&value, &bits, sizeof(T));
        return value;
    }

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
        return thread_->call(target, args);
    }
    Va callback_fp(Va target, std::span<const Va> args, const CallbackFp& layout) {
        if (!thread_) throw std::runtime_error("callback outside guest execution");
        return thread_->call_fp(target, args, layout);
    }
};

} // namespace transmute::win64
