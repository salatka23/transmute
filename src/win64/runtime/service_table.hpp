#pragma once

// A keyed table of native services. Each source file contributes one span of
// entries. An entry is both the export declaration and the implementation.
// Duplicate exports are a programming error detected on first use of a DLL.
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
        // Set by a handler that leaves the call to the other stages.
        bool declined{};

        Va arg(unsigned index) const { return c.arg(index); }
        std::uint32_t arg32(unsigned index) const { return static_cast<std::uint32_t>(c.arg(index)); }
        Va fail(unsigned error, Va result = 0) { c.error(error); return result; }
        bool wide() const { return !name.ends_with('A'); }
    };
    using Handler = Va (*)(Context&);
    // `library` "crt" stands for ucrtbase, msvcrt and msvcr120;
    // "kernel32.dll" also covers kernelbase.dll. For ntdll.dll an
    // "Nt" entry also provides the identical "Zw" export.
    struct Entry {
        std::string_view library, name;
        Handler handler;
    };

    static const Entry* find(std::string_view library, std::string_view name);
    // False when the table has no such service; otherwise the call is complete.
    static bool dispatch(Runtime& runtime, std::string_view library, std::string_view name, Call& call,
                         GuestThread& thread);
    // Dispatch an already-resolved entry without repeating the index lookup.
    static bool dispatch_entry(Runtime& runtime, std::string_view library, std::string_view name,
                               const Entry& entry, Call& call, GuestThread& thread);

    // Call another built-in export as guest code would, with all of its
    // semantics, including the last error.
    static Va invoke(Context& x, std::string_view library, std::string_view name, std::initializer_list<Va> args);
    // Temporary guest memory, unmapped when the result goes away.
    static Runtime::ScratchMapping scratch(Context& x, Va bytes) { return x.r.scratch(bytes); }

    // State one source file keeps for the process, under the lock its other
    // users take: with_state<State>(x, "name", [](State&) {...}).
    template <class State, class Body>
    static auto with_state(Context& x, const std::string& name, Body body) {
        std::lock_guard lock(x.r.core_mutex_);
        auto& state = x.r.core_state_[name];
        if (!state) state = std::make_shared<State>();
        return body(*static_cast<State*>(state.get()));
    }
    static VirtualMemory& memory(Context& x) { return x.r.vm_; }
    static bool cancel_request(Context& x, unsigned thread) { return x.r.process_.cancel_wait(thread); }
    // The path of the file or module image mapped at an address, else empty.
    static std::u16string mapped_file(Context& x, Va address) {
        for (const auto& module : x.r.module_list())
            if (address-module.base < module.size) return module.path;
        return x.r.file_api_.mapped_file(address);
    }
    static HttpSessions& http(Context& x) { return x.r.system_services_.http(); }
    static bool is_token(Context& x, Va handle) { return bool(x.r.platform_.token_handle(handle)); }
    // The access a service manager handle was opened with; zero when it is none.
    static std::uint32_t service_access(Context& x, Va handle) {
        std::lock_guard lock(x.r.crt_mutex_);
        const auto it = x.r.crt_data_.find("compat.service."+std::to_string(handle));
        return it == x.r.crt_data_.end() ? 0 : std::uint32_t(it->second);
    }

    // One call of the virtual memory service, which owns the heaps.
    static Va virtual_memory(Context& x, std::string_view name, std::initializer_list<Va> args) {
        Call call(x.m,std::span<const Va>(args.begin(),args.size()));
        return x.r.vm_.dispatch(name,call).value_or(0);
    }

    static std::optional<bool> heap_serialized(Context& x, Va heap) { return x.r.vm_.serialized(heap); }
    // Counts the HeapLock calls in force. While there are any, other threads
    // wait in their heap calls; see HeapTurn.
    static void heap_locks(Context& x, int change) { x.r.heap_locks_ += change; }

    // The guest address that runs an entry of this table, for callbacks and
    // interfaces.
    static Va service_address(Context& x, std::string_view library, std::string_view name) {
        return x.r.register_service(library,name,false);
    }

    // The address of a variable that the C runtime exports.
    static Va crt_data(Context& x, std::string_view name) { return x.r.crt_data(name); }

    // Open FILE pointers, or only those from tmpfile.
    static std::vector<Va> open_files(Context& x, bool temporary);

    // State a service file keeps for one runtime, created on first use.
    template<class T> static T& state(Context& x, const char* key) {
        std::lock_guard lock(x.r.core_mutex_);
        auto& slot = x.r.core_state_[key];
        if (!slot) slot = std::make_shared<T>();
        return *std::static_pointer_cast<T>(slot);
    }

    // Run what a finished pool callback asked for on its return.
    static void callback_returned(Runtime& runtime, GuestThread& thread, Va instance);

    // GetOverlappedResultEx waits for the event of a pending request with its
    // own timeout, alertably if asked.
    struct TimedResult {
        unsigned milliseconds{};
        bool signalled{};           // the event has come
        std::optional<Va> refused;  // the result that ends the call instead
    };
    static TimedResult await_event(Runtime& runtime, Call& call, GuestThread& thread);
    // GetOverlappedResult on a handle that is no file, or the Ex form.
    static Va overlapped_result(Runtime& runtime, Call& call, GuestThread& thread,
                                const std::optional<TimedResult>& timed);

    // One heap call of a thread while some heap is locked: waits for the lock
    // of its heap and holds it.
    class HeapTurn {
    public:
        HeapTurn(Runtime& runtime, std::string_view name, Call& call, GuestThread& thread);
        ~HeapTurn();
        HeapTurn(const HeapTurn&) = delete;
        HeapTurn& operator=(const HeapTurn&) = delete;
    private:
        Runtime& runtime_;
        Call& call_;
        GuestThread& thread_;
        Va section_{};
    };

    static std::span<const Entry> pmr();        // msvcp_memory.cpp
    static std::span<const Entry> system_tools(); // system_tools.cpp
    static std::span<const Entry> kernel();     // kernel_apps.cpp
    static std::span<const Entry> dns();        // dnsapi.cpp
    static std::span<const Entry> accounts();   // accounts.cpp
    static std::span<const Entry> desktop();    // desktop_apps.cpp
    static std::span<const Entry> winrt();      // winrt_classes.cpp
    static std::span<const Entry> pool();       // pool_apps.cpp
    static std::span<const Entry> nt_objects(); // nt_objects.cpp
    static std::span<const Entry> nt_rtl();     // nt_rtl.cpp
    static std::span<const Entry> nt_registry(); // nt_registry.cpp
    static std::span<const Entry> security();   // security_apps.cpp
    static std::span<const Entry> icons();      // icon_files.cpp
    static std::span<const Entry> logons();     // advapi_apps.cpp
    static std::span<const Entry> nt_files();   // nt_files.cpp
    static std::span<const Entry> address_space(); // memory_apps.cpp
    static std::span<const Entry> child_control(); // child_control.cpp
    static std::span<const Entry> handles();
    static std::span<const Entry> crt();        // crt_services.cpp
    static std::span<const Entry> crt_multibyte(); // crt_multibyte.cpp
    static std::span<const Entry> libraries();  // library_apps.cpp
    static std::span<const Entry> resource_update(); // resource_update.cpp
    static std::span<const Entry> base_apps();  // base_apps.cpp
    static std::span<const Entry> survey();     // survey_apps.cpp
    static std::span<const Entry> pictures();   // ole_pictures.cpp
    static std::span<const Entry> monikers();   // ole_monikers.cpp
    static std::span<const Entry> ole();        // ole_apps.cpp
    static std::span<const Entry> http_requests(); // http_apps.cpp
    static std::span<const Entry> ole_objects(); // ole_objects.cpp
    static std::span<const Entry> cng();        // cng.cpp
    static std::span<const Entry> capi();       // capi.cpp
    static std::span<const Entry> crypt_text(); // crypt_text.cpp
    static std::span<const Entry> cert_keys();  // cert_keys.cpp
    // A guest IImageList for the system image list of one icon size.
    static Va shell_image_list(Runtime& runtime, int side);
    static std::span<const Entry> icu();        // icu.cpp
    static std::span<const Entry> crt_apps();   // crt_apps.cpp
    static std::span<const Entry> complex_math(); // crt_complex.cpp
    static std::span<const Entry> platform_apps(); // platform_apps.cpp
    static std::span<const Entry> dbghelp();    // dbghelp.cpp
};

} // namespace transmute::win64
