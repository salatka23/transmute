#pragma once

// A keyed table of native services. Each source file contributes one span of
// entries; a service is found by one hash lookup on its library and name, and
// an entry is both the export declaration and the implementation. Two entries
// for the same export are a programming error and stop the runtime at start.
#include "win64/runtime/runtime.hpp"

#include <span>

namespace transmute::win64 {

struct CoreOps {
    // One service call. Handlers return the RAX value.
    struct Context {
        Runtime& r;
        Call& c;
        GuestThread& t;
        std::string_view library, name;
        Memory& m;
        // Set by a handler that has already completed the call, for example
        // by raising a C++ exception in the guest.
        bool completed{};

        Va arg(unsigned index) const { return c.arg(index); }
        std::uint32_t arg32(unsigned index) const { return static_cast<std::uint32_t>(c.arg(index)); }
        Va fail(unsigned error, Va result = 0) { c.error(error); return result; }
        bool wide() const { return !name.ends_with('A'); }
    };
    using Handler = Va (*)(Context&);
    // `library` "kernel32.dll" also covers kernelbase.dll. For ntdll.dll an
    // "Nt" entry also provides the identical "Zw" export.
    struct Entry {
        std::string_view library, name;
        Handler handler;
    };

    static const Entry* find(std::string_view library, std::string_view name);
    // False when the table has no such service; otherwise the call is complete.
    static bool dispatch(Runtime& runtime, std::string_view library, std::string_view name, Call& call,
                         GuestThread& thread);

    // Call another built-in export as guest code would, with all of its
    // semantics, including the last error.
    static Va invoke(Context& x, std::string_view library, std::string_view name, std::initializer_list<Va> args);
    // Temporary guest memory, unmapped when the result goes away.
    static Runtime::ScratchMapping scratch(Context& x, Va bytes) { return x.r.scratch(bytes); }

    // State a service file keeps for one runtime, created on first use.
    template<class T> static T& state(Context& x, const char* key) {
        std::lock_guard lock(x.r.core_mutex_);
        auto& slot = x.r.core_state_[key];
        if (!slot) slot = std::make_shared<T>();
        return *std::static_pointer_cast<T>(slot);
    }

    // Run what a finished pool callback asked for on its return.
    static void callback_returned(Runtime& runtime, GuestThread& thread, Va instance);

    static std::span<const Entry> pmr();        // msvcp_memory.cpp
    static std::span<const Entry> kernel();     // kernel_apps.cpp
    static std::span<const Entry> dns();        // dnsapi.cpp
    static std::span<const Entry> accounts();   // accounts.cpp
    static std::span<const Entry> desktop();    // desktop_apps.cpp
    static std::span<const Entry> winrt();      // winrt_classes.cpp
    static std::span<const Entry> pool();       // pool_apps.cpp
    static std::span<const Entry> nt_objects(); // nt_objects.cpp
    static std::span<const Entry> nt_rtl();     // nt_rtl.cpp
    static std::span<const Entry> icu();        // icu.cpp
    static std::span<const Entry> crt_apps();   // crt_apps.cpp
    static std::span<const Entry> complex_math(); // crt_complex.cpp
    static std::span<const Entry> platform_apps(); // platform_apps.cpp
    static std::span<const Entry> dbghelp();    // dbghelp.cpp
};

} // namespace transmute::win64
