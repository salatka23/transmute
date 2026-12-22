#pragma once

// Helpers for native (Nt and Rtl) services: status codes, failure
// translation, UNICODE_STRING and OBJECT_ATTRIBUTES arguments and timeouts.
#include "win64/runtime/service_util.hpp"
#include "win64/runtime/thread_pool.hpp"

#include <algorithm>
#include <chrono>

namespace transmute::win64::nt_service {

using Dword = std::uint32_t;
using Word = std::uint16_t;
using Context = CoreOps::Context;
inline constexpr std::string_view T = "ntdll.dll", K = "kernel32.dll";
inline constexpr Va process_self = ~Va{}, thread_self = ~Va{1};

inline constexpr Dword buffer_overflow = 0x80000005, misaligned = 0x80000002, more_entries = 0x105, no_more_entries = 0x8000001a,
    timed_out = 0x102, user_apc = 0xc0, not_implemented = 0xc0000002, invalid_class = 0xc0000003,
    length_mismatch = 0xc0000004, invalid_cid = 0xc000000b, too_small = 0xc0000023, not_locked = 0xc0000046,
    semaphore_limit = 0xc0000047, bad_protection = 0xc0000045, no_memory = 0xc000009a,
    not_same = 0xc00001ac, no_privilege = 0xc0000061, invalid_parameter_1 = 0xc00000ef, invalid_view = 0xc000001f;

struct Status { Dword value; };

inline Dword status_of(unsigned error) {
    switch (error) {
    case 0: return 0;
    case 2: return nt::name_missing;
    case 3: return nt::path_missing;
    case 5: return nt::denied;
    case 6: return nt::invalid_handle;
    case 4: case 8: return no_memory;
    case 87: return nt::invalid_parameter;
    case 109: return 0xc000014b;  // STATUS_PIPE_BROKEN
    case 123: return nt::name_invalid;
    case 183: return nt::collision;
    case 193: return 0xc000007b;  // STATUS_INVALID_IMAGE_FORMAT
    case 230: return 0xc00000ad;  // STATUS_INVALID_PIPE_STATE
    case 231: return 0xc00000ae;  // STATUS_PIPE_BUSY
    case 232: return 0xc00000b1;  // STATUS_PIPE_CLOSING
    case 233: return 0xc00000b0;  // STATUS_PIPE_DISCONNECTED
    case 234: return buffer_overflow;
    case 288: return not_locked;  // ERROR_NOT_OWNER
    case 298: return semaphore_limit;
    case 487: return 0xc0000018;  // STATUS_CONFLICTING_ADDRESSES
    case 535: return 0xc00000b2;  // STATUS_PIPE_CONNECTED
    case 536: return 0xc00000b3;  // STATUS_PIPE_LISTENING
    case 735: return 0x80;
    case 995: return 0xc0000120;  // STATUS_CANCELLED
    case 998: return nt::access_violation;
    case 1006: return 0xc0000098; // STATUS_FILE_INVALID
    case 1132: return 0xc0000220; // STATUS_MAPPED_ALIGNMENT
    case 1314: return no_privilege;
    case 1338: return 0xc0000079; // STATUS_INVALID_SECURITY_DESCR
    default: return 0xc0000001;
    }
}

struct Attributes {
    Va root{};
    std::u16string name;
    Dword flags{};
    bool present{}, no_name{}; // no_name: a null ObjectName pointer
};
inline std::u16string unicode(Context& x, Va address) {
    if (address & 3) throw Status{misaligned};
    const auto length = x.m.read<Word>(address);
    const auto buffer = x.m.read<Va>(address+8);
    if (!length) return {};
    if (buffer & 1) throw Status{misaligned};
    std::u16string text(length/2,u'\0');
    x.m.read(buffer,text.data(),text.size()*2);
    if (length & 1 || length > 65532) throw Status{nt::name_invalid};
    return text;
}
inline Attributes attributes(Context& x, Va address) {
    Attributes result;
    if (!address) return result;
    result.present = true;
    if (address & 7) throw Status{misaligned};
    if (x.m.read<Dword>(address) != 48) throw Status{nt::invalid_parameter};
    result.flags = x.m.read<Dword>(address+24);
    result.root = x.m.read<Va>(address+8);
    if (const auto name = x.m.read<Va>(address+16)) result.name = unicode(x,name);
    else result.no_name = true;
    if (result.root && result.no_name) throw Status{nt::name_invalid};
    return result;
}

// Run an NT service: failures become its status, and the thread's Win32
// last error stays as it was, whatever Win32 services the body used.
template <class Body> Va native(Context& x, Body body) {
    const auto last = x.c.error();
    Dword status{};
    try { status = Dword(body()); }
    catch (const Status& e) { status = e.value; }
    catch (const ThreadFailure& e) { status = status_of(e.error); }
    catch (const FileError& e) { status = status_of(e.code); }
    catch (const MemoryFault&) { status = nt::access_violation; }
    x.c.error(last);
    return status;
}
// Call a Win32 service that reports failure through the last error.
inline Va win32(Context& x, std::string_view name, std::initializer_list<Va> args, Va failure = 0) {
    const auto result = CoreOps::invoke(x,K,name,args);
    if (result == failure || (failure == 0xffffffff && Dword(result) == failure)) throw Status{status_of(x.c.error())};
    return result;
}
template <class T> void put(Context& x, Va address, T value) { if (address) x.m.write(address,value); }

// A LARGE_INTEGER timeout in units of 100 ns: null waits forever, negative
// values are relative and others are absolute system times.
inline std::int64_t timeout_ticks(Context& x, Va address) {
    if (!address) return -1;
    const auto value = x.m.read<std::int64_t>(address);
    if (value <= 0) return value == INT64_MIN ? -1 : -value;
    const auto now = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count()/100+116444736000000000ll;
    return std::max<std::int64_t>(0,value-now);
}
inline Dword milliseconds(std::int64_t ticks) {
    return ticks < 0 ? 0xffffffffu : Dword(std::min<std::int64_t>((ticks+9999)/10000,0xfffffffe));
}

} // namespace transmute::win64::nt_service
