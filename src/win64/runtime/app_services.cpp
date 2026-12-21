// Entry points that unmodified desktop programs reach during startup and
// that no other service owns, following the Microsoft Learn reference:
//  - rpcrt4: UUID generation and the string form of [RFC 9562] UUIDs.
//    Strings are allocated with the RPC allocator and freed by
//    RpcStringFree.
//  - dbghelp: MiniDumpWriteDump cannot capture a guest process, so crash
//    reporters (Breakpad, Crashpad) see the documented failure.
//  - wtsapi32: session notifications register, but the offscreen session
//    never changes state.
//  - ntdll: NtQueryObject answers the basic and (empty) name classes; git
//    and GHC programs probe pipe names to detect MSYS terminals.
//  - netapi32: a standalone workstation in WORKGROUP without local
//    account details (Go's os/user falls back to the account name).
//  - crypt32: CryptQueryObject finds no signed content (Notepad++'s
//    plugin signature check), since no Authenticode store is modelled.
//  - advapi32: IsTextUnicode's statistical tests over a byte buffer.
//  - shell32: SHAppBarMessage reports no taskbar or app bars.
//  - kernel32: CancelSynchronousIo finds nothing to cancel; host file and
//    pipe calls complete without a cancellable wait. CreateSymbolicLink
//    fails as for an unelevated user without Developer Mode.
//  - ktmw32: the Kernel Transaction Manager is deprecated and not
//    modelled. A transaction is a manual-reset event that commit signals;
//    transacted registry calls apply at once, as their plain forms, so a
//    commit always succeeds and a rollback reports ERROR_NOT_SUPPORTED
//    (Discord's game SDK registers its URL handler this way).
//  - ole32: CoLockObjectExternal holds a strong reference, since in-process
//    objects have no stub manager. CoRegisterMessageFilter keeps the filter of a single-threaded
//    apartment. No cross-apartment calls are ever pending here, so the
//    filter is never consulted.
#include "win64/runtime/runtime.hpp"
#include "win64/runtime/vm.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <mutex>
#include <random>
#include <utility>
#include <vector>

namespace transmute::win64 {
namespace {

using Name = std::string_view;
struct Entry { Name library, name; };

constexpr Entry app_entries[]{
    {"rpcrt4.dll","UuidCreate"},{"rpcrt4.dll","UuidCreateSequential"},{"rpcrt4.dll","UuidCreateNil"},
    {"rpcrt4.dll","UuidToStringA"},{"rpcrt4.dll","UuidToStringW"},
    {"rpcrt4.dll","UuidFromStringA"},{"rpcrt4.dll","UuidFromStringW"},
    {"rpcrt4.dll","RpcStringFreeA"},{"rpcrt4.dll","RpcStringFreeW"},
    {"rpcrt4.dll","UuidIsNil"},{"rpcrt4.dll","UuidEqual"},{"rpcrt4.dll","UuidCompare"},
    {"rpcrt4.dll","UuidHash"},
    {"dbghelp.dll","MiniDumpWriteDump"},
    {"ole32.dll","CoRegisterMessageFilter"},{"ole32.dll","CoLockObjectExternal"},
    {"wtsapi32.dll","WTSRegisterSessionNotification"},{"wtsapi32.dll","WTSUnRegisterSessionNotification"},
    {"wtsapi32.dll","WTSRegisterSessionNotificationEx"},{"wtsapi32.dll","WTSUnRegisterSessionNotificationEx"},
    {"ntdll.dll","NtQueryObject"},
    {"netapi32.dll","NetGetJoinInformation"},{"netapi32.dll","NetUserGetInfo"},
    {"netapi32.dll","NetApiBufferAllocate"},{"netapi32.dll","NetApiBufferFree"},
    {"crypt32.dll","CryptQueryObject"},
    {"advapi32.dll","IsTextUnicode"},
    {"shell32.dll","SHAppBarMessage"},
    {"kernel32.dll","CancelSynchronousIo"},{"kernelbase.dll","CancelSynchronousIo"},
    {"kernel32.dll","CreateSymbolicLinkW"},{"kernel32.dll","CreateSymbolicLinkA"},
    {"kernelbase.dll","CreateSymbolicLinkW"},
    {"ktmw32.dll","CreateTransaction"},{"ktmw32.dll","CommitTransaction"},
    {"ktmw32.dll","RollbackTransaction"},
    {"advapi32.dll","RegCreateKeyTransactedW"},{"advapi32.dll","RegCreateKeyTransactedA"},
    {"advapi32.dll","RegOpenKeyTransactedW"},{"advapi32.dll","RegOpenKeyTransactedA"},
    {"advapi32.dll","RegDeleteKeyTransactedW"},{"advapi32.dll","RegDeleteKeyTransactedA"},
};

constexpr unsigned rpc_ok = 0, rpc_invalid_string_uuid = 1705, rpc_out_of_memory = 14;

std::mutex app_mutex;
std::mt19937_64& generator() {
    static std::mt19937_64 engine{std::random_device{}()};
    return engine;
}

using Uuid = std::array<std::uint8_t,16>;

// GUID layout: Data1 (LE u32), Data2 (LE u16), Data3 (LE u16), Data4[8].
std::string uuid_text(const Uuid& u) {
    auto u32 = [&](int at) { return std::uint32_t(u[at]) | std::uint32_t(u[at+1])<<8 |
                                    std::uint32_t(u[at+2])<<16 | std::uint32_t(u[at+3])<<24; };
    auto u16 = [&](int at) { return unsigned(u[at]) | unsigned(u[at+1])<<8; };
    char text[40];
    std::snprintf(text,sizeof text,"%08x-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x",
                  u32(0),u16(4),u16(6),u[8],u[9],u[10],u[11],u[12],u[13],u[14],u[15]);
    return text;
}

bool parse_uuid(const std::string& s, Uuid& out) {
    if (s.size() != 36 || s[8] != '-' || s[13] != '-' || s[18] != '-' || s[23] != '-') return false;
    auto hex = [&](std::size_t at, int digits, std::uint64_t& value) {
        value = 0;
        for (int i = 0; i < digits; ++i) {
            const char ch = s[at+i];
            int v = ch >= '0' && ch <= '9' ? ch-'0' : ch >= 'a' && ch <= 'f' ? ch-'a'+10 :
                    ch >= 'A' && ch <= 'F' ? ch-'A'+10 : -1;
            if (v < 0) return false;
            value = value << 4 | unsigned(v);
        }
        return true;
    };
    std::uint64_t a, b, c, d, e;
    if (!hex(0,8,a) || !hex(9,4,b) || !hex(14,4,c) || !hex(19,4,d) || !hex(24,12,e)) return false;
    for (int i = 0; i < 4; ++i) out[i] = std::uint8_t(a >> (8*i));
    for (int i = 0; i < 2; ++i) out[4+i] = std::uint8_t(b >> (8*i));
    for (int i = 0; i < 2; ++i) out[6+i] = std::uint8_t(c >> (8*i));
    out[8] = std::uint8_t(d >> 8); out[9] = std::uint8_t(d);
    for (int i = 0; i < 6; ++i) out[10+i] = std::uint8_t(e >> (8*(5-i)));
    return true;
}

} // namespace

bool Runtime::app_export(std::string_view library, std::string_view name) {
    return std::ranges::any_of(app_entries,[&](const Entry& e) { return e.library == library && e.name == name; });
}

std::optional<Va> Runtime::app_api(std::string_view library, std::string_view name, Call& c, GuestThread& t) {
    if (!app_export(library,name)) return std::nullopt;
    auto& m = c.memory;
    auto read_uuid = [&](Va p) { Uuid u{}; if (p) m.read(p,u.data(),u.size()); return u; };
    auto local = [&](std::size_t size) -> Va {
        const std::array<Va,2> args{0x40,std::max<Va>(size,1)}; // LMEM_ZEROINIT
        Call proxy(memory_,args);
        return vm_.dispatch("LocalAlloc",proxy).value_or(0);
    };
    auto forward = [&](auto&& dispatch, std::string op, std::initializer_list<Va> values) -> Va {
        std::vector<Va> args(values);
        Call proxy(memory_,args);
        const Va result = dispatch(op,proxy);
        if (proxy.error()) c.error(proxy.error());
        return result;
    };
    auto sync = [&](std::string op, Call& proxy) { return threads_.dispatch(op,proxy).value_or(0); };
    auto reg = [&](std::string op, Call& proxy) {
        op.push_back(name.back());
        return registry_.dispatch(op,proxy,t.cpu.gs_base).value_or(1);
    };
    if (name == "CreateTransaction") // (attributes, uow, options, isolation, flags, timeout, description)
        return forward(sync,"CreateEventW",{c.arg(0),1,0,0});
    if (name == "CommitTransaction") return forward(sync,"SetEvent",{c.arg(0)});
    if (name == "RollbackTransaction") { c.error(50); return 0; }
    if (name.starts_with("RegCreateKeyTransacted"))
        return forward(reg,"RegCreateKeyEx",{c.arg(0),c.arg(1),c.arg(2),c.arg(3),c.arg(4),c.arg(5),c.arg(6),c.arg(7),c.arg(8)});
    if (name.starts_with("RegOpenKeyTransacted"))
        return forward(reg,"RegOpenKeyEx",{c.arg(0),c.arg(1),c.arg(2),c.arg(3),c.arg(4)});
    if (name.starts_with("RegDeleteKeyTransacted"))
        return forward(reg,"RegDeleteKeyEx",{c.arg(0),c.arg(1),c.arg(2),c.arg(3)});
    if (name == "UuidCreate" || name == "UuidCreateSequential") {
        if (!c.arg(0)) return 1783; // RPC_X_NULL_REF_POINTER
        Uuid u;
        {
            std::lock_guard lock(app_mutex);
            for (int i = 0; i < 16; i += 8) {
                const auto r = generator()();
                std::memcpy(u.data()+i,&r,8);
            }
        }
        u[7] = std::uint8_t((u[7] & 0x0f) | 0x40); // version 4 (Data3 high nibble)
        u[8] = std::uint8_t((u[8] & 0x3f) | 0x80); // RFC variant
        m.write(c.arg(0),u.data(),u.size());
        return rpc_ok;
    }
    if (name == "UuidCreateNil") {
        if (c.arg(0)) m.write(c.arg(0),Uuid{}.data(),16);
        return rpc_ok;
    }
    if (name.starts_with("UuidToString")) {
        if (!c.arg(1)) return 1783;
        const auto text = uuid_text(read_uuid(c.arg(0)));
        const bool wide = name.back() == 'W';
        const auto block = local((text.size()+1) * (wide ? 2 : 1));
        if (!block) return rpc_out_of_memory;
        if (wide) {
            std::u16string w(text.begin(),text.end());
            m.write(block,w.c_str(),2*(w.size()+1));
        } else m.write(block,text.c_str(),text.size()+1);
        m.write<Va>(c.arg(1),block);
        return rpc_ok;
    }
    if (name.starts_with("UuidFromString")) {
        Uuid u{};
        if (c.arg(0)) {
            std::string text;
            if (name.back() == 'W') { for (auto ch : c.wide(c.arg(0),64)) text.push_back(ch < 128 ? char(ch) : '?'); }
            else text = c.narrow(c.arg(0),64);
            if (!parse_uuid(text,u)) return rpc_invalid_string_uuid;
        }
        if (c.arg(1)) m.write(c.arg(1),u.data(),u.size());
        return rpc_ok;
    }
    if (name.starts_with("RpcStringFree")) {
        if (c.arg(0)) {
            if (const auto block = m.read<Va>(c.arg(0))) {
                const std::array<Va,1> args{block};
                Call proxy(memory_,args);
                vm_.dispatch("LocalFree",proxy);
            }
            m.write<Va>(c.arg(0),0);
        }
        return rpc_ok;
    }
    if (name == "UuidIsNil") {
        if (c.arg(1)) m.write<unsigned>(c.arg(1),rpc_ok);
        return read_uuid(c.arg(0)) == Uuid{};
    }
    if (name == "UuidEqual" || name == "UuidCompare") {
        if (c.arg(2)) m.write<unsigned>(c.arg(2),rpc_ok);
        const auto a = read_uuid(c.arg(0)), b = read_uuid(c.arg(1));
        if (name == "UuidEqual") return a == b;
        // Compared field by field as the integers they hold.
        auto key = [](const Uuid& u) {
            std::array<std::uint64_t,4> k{
                std::uint64_t(u[0]) | std::uint64_t(u[1])<<8 | std::uint64_t(u[2])<<16 | std::uint64_t(u[3])<<24,
                std::uint64_t(u[4]) | std::uint64_t(u[5])<<8, std::uint64_t(u[6]) | std::uint64_t(u[7])<<8, 0};
            for (int i = 8; i < 16; ++i) k[3] = k[3] << 8 | u[i];
            return k;
        };
        const auto ka = key(a), kb = key(b);
        return ka < kb ? Va(0xffffffff) : ka == kb ? 0 : 1;
    }
    if (name == "UuidHash") {
        if (c.arg(1)) m.write<unsigned>(c.arg(1),rpc_ok);
        const auto u = read_uuid(c.arg(0));
        unsigned hash = 0;
        for (auto b : u) hash = hash * 31 + b;
        return hash & 0xffff;
    }
    if (name.starts_with("WTSRegisterSessionNotification") ||
        name.starts_with("WTSUnRegisterSessionNotification")) {
        // The offscreen session never locks, switches or logs off, so a
        // registered window simply receives no WM_WTSSESSION_CHANGE.
        const auto window = c.arg(name.ends_with("Ex") ? 1 : 0);
        if (!window) { c.error(1400); return 0; } // ERROR_INVALID_WINDOW_HANDLE
        return 1;
    }
    if (name == "NtQueryObject") {
        // (handle, class, buffer, length, return length)
        constexpr Va length_mismatch = 0xc0000004u, invalid_class = 0xc0000003u;
        const unsigned kind = unsigned(c.arg(1));
        const Va buffer = c.arg(2), length = Va(std::uint32_t(c.arg(3)));
        const auto returned = c.arg(4);
        Va needed;
        if (kind == 0) needed = 56;      // OBJECT_BASIC_INFORMATION
        else if (kind == 1) needed = 18; // UNICODE_STRING and an empty name
        else return invalid_class;
        if (returned) m.write<std::uint32_t>(returned,std::uint32_t(needed));
        if (length < needed) return length_mismatch;
        std::array<std::uint8_t,56> zero{};
        m.write(buffer,zero.data(),needed);
        if (kind == 0) {
            m.write<std::uint32_t>(buffer+8,1);  // HandleCount
            m.write<std::uint32_t>(buffer+12,1); // PointerCount
        } else {
            m.write<std::uint16_t>(buffer+2,2);  // MaximumLength
            m.write<Va>(buffer+8,buffer+16);     // Buffer -> L""
        }
        return 0;
    }
    if (name == "NetGetJoinInformation") {
        // (server, LPWSTR* name, NETSETUP_JOIN_STATUS* status)
        if (c.arg(0)) return 53; // ERROR_BAD_NETPATH: no remote servers
        if (!c.arg(1) || !c.arg(2)) return 87;
        const std::u16string group = u"WORKGROUP";
        const auto text = local((group.size()+1)*2);
        if (!text) return 8;
        m.write(text,group.c_str(),(group.size()+1)*2);
        m.write<Va>(c.arg(1),text);
        m.write<std::uint32_t>(c.arg(2),2); // NetSetupWorkgroupName
        return 0;
    }
    if (name == "NetUserGetInfo") {
        if (c.arg(3)) m.write<Va>(c.arg(3),0);
        return 2221; // NERR_UserNotFound: no local account database
    }
    if (name == "NetApiBufferAllocate") {
        if (!c.arg(1)) return 87;
        const auto block = local(std::uint32_t(c.arg(0)));
        m.write<Va>(c.arg(1),block);
        return block ? 0 : 8;
    }
    if (name == "NetApiBufferFree") {
        if (c.arg(0)) {
            const std::array<Va,1> args{c.arg(0)};
            Call proxy(memory_,args);
            vm_.dispatch("LocalFree",proxy);
        }
        return 0;
    }
    if (name == "CryptQueryObject") {
        c.error(0x80092009u); // CRYPT_E_NO_MATCH
        return 0;
    }
    if (name == "SHAppBarMessage") return 0;
    if (name.starts_with("CreateSymbolicLink")) {
        c.error(1314); // ERROR_PRIVILEGE_NOT_HELD
        return 0;
    }
    if (name == "CancelSynchronousIo") {
        c.error(1168); // ERROR_NOT_FOUND: no synchronous I/O is pending
        return 0;
    }
    if (name == "IsTextUnicode") {
        // (buffer, byte length, in/out test flags)
        constexpr unsigned ascii16 = 1, statistics = 2, controls = 4, signature = 8, reverse_ascii16 = 0x10,
                           reverse_statistics = 0x20, reverse_controls = 0x40, reverse_signature = 0x80,
                           illegal = 0x100, odd = 0x200, nulls = 0x1000;
        const auto buffer = c.arg(0), size = Va(std::uint32_t(c.arg(1)));
        const auto flags = c.arg(2);
        const unsigned tests = flags ? m.read<unsigned>(flags) : 0xffffu;
        std::vector<std::uint8_t> bytes(std::min<Va>(size,1u<<20));
        if (!bytes.empty()) m.read(buffer,bytes.data(),bytes.size());
        unsigned result = 0;
        if (bytes.size() & 1) result |= odd;
        const auto words = bytes.size() / 2;
        std::size_t low_zero = 0, high_zero = 0;
        for (std::size_t i = 0; i < words; ++i) {
            const auto lo = bytes[2*i], hi = bytes[2*i+1];
            const unsigned w = lo | unsigned(hi) << 8;
            if (!i && w == 0xfeff) result |= signature;
            if (!i && w == 0xfffe) result |= reverse_signature;
            if (w == 0xffff || (i && w == 0xfffe) || w == 0x0a00 || w == 0x0d00) result |= illegal;
            if (w == 0x000d || w == 0x000a || w == 0x0009 || w == 0x0020) result |= controls;
            if (w == 0x0d00 || w == 0x0a00 || w == 0x0900 || w == 0x2000) result |= reverse_controls;
            if (!w) result |= nulls;
            if (!hi) ++high_zero;
            if (!lo) ++low_zero;
        }
        if (words && high_zero == words && low_zero == 0) result |= ascii16;
        if (words && low_zero == words && high_zero == 0) result |= reverse_ascii16;
        if (words && high_zero * 2 > words && low_zero * 4 < words) result |= statistics;
        if (words && low_zero * 2 > words && high_zero * 4 < words) result |= reverse_statistics;
        result &= tests;
        if (flags) m.write<unsigned>(flags,result);
        if (result & (illegal | odd | reverse_signature | nulls)) return 0;
        return (result & (ascii16 | statistics | controls | signature)) != 0;
    }
    if (name == "MiniDumpWriteDump") {
        c.error(0x8007000du); // HRESULT_FROM_WIN32(ERROR_INVALID_DATA): no dump is written
        return 0;
    }
    if (name == "CoLockObjectExternal") {
        // In-process objects have no stub manager; an external lock is an
        // ordinary strong reference held for the caller.
        const auto object = c.arg(0);
        if (!object) return 0x80070057u; // E_INVALIDARG
        const std::array<Va,1> self{object};
        c.callback(m.read<Va>(m.read<Va>(object) + (c.arg(1) & 0xffffffff ? 8 : 16)),self);
        return 0;
    }
    if (name == "CoRegisterMessageFilter") {
        static Va filter = 0;
        Va previous;
        {
            std::lock_guard lock(app_mutex);
            previous = std::exchange(filter,c.arg(0));
        }
        auto invoke = [&](Va object, unsigned slot) {
            const std::array<Va,1> self{object};
            c.callback(m.read<Va>(m.read<Va>(object) + 8 * slot),self);
        };
        // COM reference rules: the runtime holds the new filter, and the
        // previous one's reference passes to the caller (or is released).
        if (c.arg(0)) invoke(c.arg(0),1); // AddRef
        if (c.arg(1)) m.write<Va>(c.arg(1),previous);
        else if (previous) invoke(previous,2); // Release
        return 0; // S_OK
    }
    return std::nullopt;
}

} // namespace transmute::win64
