// The Rtl runtime library of ntdll that needs no kernel object: critical
// sections and their relatives, time fields, bitmaps, random numbers, IP
// address text, DOS path names, environment blocks, atoms and resources.
// Sources: the WDK and winternl.h pages on Microsoft Learn. Services that
// only rename a Win32 function forward to it.
#include "win64/runtime/nt_util.hpp"
#include "win64/runtime/vm.hpp"

#include <array>
#include <bit>
#include <map>

namespace transmute::win64 {
namespace {

using namespace nt_service;
constexpr std::string_view A = "advapi32.dll", B = "kernelbase.dll";
constexpr Dword none = 0xffffffff;

// ---- Forwarded services ------------------------------------------------

enum class Result { Same, Zero, Status }; // Status: a BOOL becomes an NTSTATUS
struct Forward {
    std::string_view name, library, target;
    Result result;
    std::optional<UserSync::Op> sync{};
};
constexpr Forward forwards[]{
    {"RtlInitializeCriticalSection",K,"InitializeCriticalSection",Result::Zero},
    {"RtlInitializeCriticalSectionAndSpinCount",K,"InitializeCriticalSectionAndSpinCount",Result::Zero},
    {"RtlDeleteCriticalSection",K,"DeleteCriticalSection",Result::Zero},
    {"RtlEnterCriticalSection",K,"EnterCriticalSection",Result::Zero},
    {"RtlLeaveCriticalSection",K,"LeaveCriticalSection",Result::Zero},
    {"RtlTryEnterCriticalSection",K,"TryEnterCriticalSection",Result::Same},
    {"RtlSetCriticalSectionSpinCount",K,"SetCriticalSectionSpinCount",Result::Same},
    {"RtlInitializeSRWLock",K,"InitializeSRWLock",Result::Zero},
    {"RtlAcquireSRWLockExclusive",K,"AcquireSRWLockExclusive",Result::Zero},
    {"RtlAcquireSRWLockShared",K,"AcquireSRWLockShared",Result::Zero},
    {"RtlReleaseSRWLockExclusive",K,"ReleaseSRWLockExclusive",Result::Zero},
    {"RtlReleaseSRWLockShared",K,"ReleaseSRWLockShared",Result::Zero},
    {"RtlTryAcquireSRWLockExclusive",K,"TryAcquireSRWLockExclusive",Result::Same},
    {"RtlTryAcquireSRWLockShared",K,"TryAcquireSRWLockShared",Result::Same},
    {"RtlInitializeConditionVariable",K,"InitializeConditionVariable",Result::Zero},
    {"RtlWakeConditionVariable",K,"WakeConditionVariable",Result::Zero},
    {"RtlWakeAllConditionVariable",K,"WakeAllConditionVariable",Result::Zero},
    {"RtlRunOnceInitialize",K,"InitOnceInitialize",Result::Zero},
    {"RtlWakeAddressAll",B,"WakeByAddressAll",Result::Zero},
    {"RtlWakeAddressSingle",B,"WakeByAddressSingle",Result::Zero},
    {"RtlEncodePointer",K,"EncodePointer",Result::Same},
    {"RtlDecodePointer",K,"DecodePointer",Result::Same},
    {"RtlEncodeSystemPointer",K,"EncodeSystemPointer",Result::Same},
    {"RtlDecodeSystemPointer",K,"DecodeSystemPointer",Result::Same},
    {"RtlGetLastWin32Error",K,"GetLastError",Result::Same},
    {"RtlGetCurrentProcessorNumber",K,"GetCurrentProcessorNumber",Result::Same},
    {"RtlGetCurrentProcessorNumberEx",K,"GetCurrentProcessorNumberEx",Result::Zero},
    {"RtlQueryPerformanceCounter",K,"QueryPerformanceCounter",Result::Same},
    {"RtlQueryPerformanceFrequency",K,"QueryPerformanceFrequency",Result::Same},
    {"RtlQueryUnbiasedInterruptTime",K,"QueryUnbiasedInterruptTime",Result::Same},
    {"RtlGetProductInfo",K,"GetProductInfo",Result::Same},
    {"RtlLockHeap",K,"HeapLock",Result::Same},
    {"RtlUnlockHeap",K,"HeapUnlock",Result::Same},
    {"RtlCompactHeap",K,"HeapCompact",Result::Same},
    {"RtlGetProcessHeaps",K,"GetProcessHeaps",Result::Same},
    {"RtlSetHeapInformation",K,"HeapSetInformation",Result::Status},
    {"RtlQueryHeapInformation",K,"HeapQueryInformation",Result::Status},
    {"RtlSetSearchPathMode",K,"SetSearchPathMode",Result::Status},
    {"RtlCreateSecurityDescriptor",A,"InitializeSecurityDescriptor",Result::Status},
    {"RtlValidSecurityDescriptor",A,"IsValidSecurityDescriptor",Result::Same},
    {"RtlLengthSecurityDescriptor",A,"GetSecurityDescriptorLength",Result::Same},
    {"RtlAbsoluteToSelfRelativeSD",A,"MakeSelfRelativeSD",Result::Status},
    {"RtlSelfRelativeToAbsoluteSD",A,"MakeAbsoluteSD",Result::Status},
    {"RtlGetControlSecurityDescriptor",A,"GetSecurityDescriptorControl",Result::Status},
    {"RtlSetControlSecurityDescriptor",A,"SetSecurityDescriptorControl",Result::Status},
    {"RtlGetDaclSecurityDescriptor",A,"GetSecurityDescriptorDacl",Result::Status},
    {"RtlGetSaclSecurityDescriptor",A,"GetSecurityDescriptorSacl",Result::Status},
    {"RtlGetOwnerSecurityDescriptor",A,"GetSecurityDescriptorOwner",Result::Status},
    {"RtlGetGroupSecurityDescriptor",A,"GetSecurityDescriptorGroup",Result::Status},
    {"RtlSetDaclSecurityDescriptor",A,"SetSecurityDescriptorDacl",Result::Status},
    {"RtlSetSaclSecurityDescriptor",A,"SetSecurityDescriptorSacl",Result::Status},
    {"RtlSetOwnerSecurityDescriptor",A,"SetSecurityDescriptorOwner",Result::Status},
    {"RtlSetGroupSecurityDescriptor",A,"SetSecurityDescriptorGroup",Result::Status},
    {"RtlCreateAcl",A,"InitializeAcl",Result::Status},
    {"RtlValidAcl",A,"IsValidAcl",Result::Same},
    {"RtlAddAce",A,"AddAce",Result::Status},
    {"RtlDeleteAce",A,"DeleteAce",Result::Status},
    {"RtlGetAce",A,"GetAce",Result::Status},
    {"RtlFirstFreeAce",A,"FindFirstFreeAce",Result::Same},
    {"RtlAddAccessAllowedAce",A,"AddAccessAllowedAce",Result::Status},
    {"RtlAddAccessAllowedAceEx",A,"AddAccessAllowedAceEx",Result::Status},
    {"RtlAddAccessDeniedAce",A,"AddAccessDeniedAce",Result::Status},
    {"RtlAddAccessDeniedAceEx",A,"AddAccessDeniedAceEx",Result::Status},
    {"RtlAddAuditAccessAce",A,"AddAuditAccessAce",Result::Status},
    {"RtlAddMandatoryAce",A,"AddMandatoryAce",Result::Status},
    {"RtlQueryInformationAcl",A,"GetAclInformation",Result::Status},
    {"RtlSetInformationAcl",A,"SetAclInformation",Result::Status},
    {"RtlMapGenericMask",A,"MapGenericMask",Result::Zero},
    {"RtlImpersonateSelf",A,"ImpersonateSelf",Result::Status},
};
const Forward& forward_of(std::string_view name) {
    static const auto map = [] {
        std::map<std::string_view,Forward> result;
        for (auto f : forwards) {
            f.sync = UserSync::find(f.target);
            result.emplace(f.name,f);
        }
        return result;
    }();
    return map.at(name);
}

// ---- Time ----------------------------------------------------------------

constexpr std::int64_t second = 10000000, day = 86400*second;
constexpr std::int64_t seconds_to_1970 = 11644473600ll, seconds_to_1980 = 11960006400ll;

// Days since 1601-01-01, a Monday, and back, in the proleptic Gregorian
// calendar. March-based years put the leap day last.
std::int64_t days_from_civil(std::int64_t y, unsigned m, unsigned d) {
    y -= m <= 2;
    const auto era = y/400;
    const auto yoe = y-era*400;
    const auto doy = (153*(m+(m > 2 ? -3 : 9))+2)/5+d-1;
    return era*146097+yoe*365+yoe/4-yoe/100+doy-584694;
}
std::array<int,3> civil_from_days(std::int64_t z) {
    z += 584694;
    const auto era = z/146097;
    const auto doe = z-era*146097;
    const auto yoe = (doe-doe/1460+doe/36524-doe/146096)/365;
    const auto doy = doe-(365*yoe+yoe/4-yoe/100);
    const auto mp = (5*doy+2)/153;
    const int d = int(doy-(153*mp+2)/5+1), m = int(mp < 10 ? mp+3 : mp-9);
    return {int(yoe+era*400+(m <= 2)),m,d};
}

// ---- Bitmaps ---------------------------------------------------------------

// RTL_BITMAP { ULONG SizeOfBitMap; PULONG Buffer; }
struct Bitmap {
    Context& x;
    Dword size;
    Va buffer;
    std::vector<Dword> words;

    Bitmap(Context& context, Va header, bool contents = true)
        : x(context), size(x.m.read<Dword>(header)), buffer(x.m.read<Va>(header+8)) {
        if (!contents) return;
        words.resize((Va(size)+31)/32);
        if (!words.empty()) x.m.read(buffer,words.data(),words.size()*4);
    }
    bool bit(Dword i) const { return words[i/32] >> (i%32) & 1; }
    // The first bit at or after `from` with the given value, or `size`.
    Dword next(Dword from, bool value) const {
        while (from < size) {
            const auto word = (value ? words[from/32] : ~words[from/32]) >> (from%32);
            if (word) return std::min<Dword>(size,from+Dword(std::countr_zero(word)));
            from = (from/32+1)*32;
        }
        return size;
    }
    void change(Dword start, Dword count, bool value) {
        if (!count) return;
        const auto end = std::min<Va>(size,Va(start)+count);
        for (Va i = start; i < end;) {
            const auto low = Dword(i%32), n = Dword(std::min<Va>(32-low,end-i));
            const Dword mask = (n == 32 ? none : (1u << n)-1) << low;
            auto word = x.m.read<Dword>(buffer+i/32*4);
            word = value ? word | mask : word & ~mask;
            x.m.write(buffer+i/32*4,word);
            i += n;
        }
    }
    struct Run { Dword start, length; };
    Run run(Dword from, bool value) const {
        const auto start = next(from,value);
        return {start,start < size ? next(start,!value)-start : 0};
    }
    Dword find(Dword count, Dword hint, bool value) const {
        if (hint >= size) hint = 0;
        if (!count) return hint & ~7u;
        if (count > size) return none;
        for (const auto [from,to] : {std::pair{hint,size},std::pair{0u,hint}})
            for (auto r = run(from,value); r.length && r.start < std::max(to,1u); r = run(r.start+r.length,value))
                if (r.length >= count) return r.start;
        return none;
    }
};

// ---- IP address text -------------------------------------------------------

struct Parsed4 { bool ok; std::size_t end; std::array<std::uint8_t,4> ip; };

// "a.b.c.d", or without `strict` also the inet_addr forms with one to four
// numbers in decimal, octal or hexadecimal.
Parsed4 parse_ipv4(std::u16string_view s, bool strict) {
    Parsed4 out{};
    std::array<std::uint64_t,4> part{};
    std::size_t i = 0, n = 0;
    const auto stop = [&](std::size_t end) { out.end = end; return out; };
    for (;;) {
        unsigned base = 10;
        if (i < s.size() && s[i] == u'0') {
            const bool hex = i+1 < s.size() && (s[i+1] | 32) == u'x';
            const bool more = i+1 < s.size() && s[i+1] >= u'0' && s[i+1] <= u'9';
            if (strict && hex) return stop(i+2);
            if (strict && more) return stop(i+1);
            if (hex) { base = 16; i += 2; }
            else if (more) { base = 8; ++i; }
        }
        const auto first = i;
        std::uint64_t value = 0;
        for (; i < s.size(); ++i) {
            const auto c = s[i];
            unsigned digit = 99;
            if (c >= u'0' && c <= u'9') digit = c-u'0';
            else if ((c | 32) >= u'a' && (c | 32) <= u'f') digit = (c | 32)-u'a'+10;
            if (digit >= base) break;
            if (value*base+digit > 0xffffffff && strict) return stop(i);
            value = value*base+digit;
            if (base == 10 && value > 0xffffffff) return stop(i);
            value &= 0xffffffff;
        }
        if (i == first) return stop(i);
        part[n++] = value;
        if (i >= s.size() || s[i] != u'.') break;
        if (n == 4) return stop(i);
        ++i;
    }
    if (strict && n != 4) return stop(i);
    for (std::size_t k = 0; k+1 < n; ++k) if (part[k] > 255) return stop(i);
    if (part[n-1] > (0xffffffffull >> (8*(n-1)))) return stop(i);
    std::uint64_t value = part[n-1];
    for (std::size_t k = 0; k+1 < n; ++k) value |= part[k] << (24-8*k);
    for (unsigned k = 0; k < 4; ++k) out.ip[k] = std::uint8_t(value >> (24-8*k));
    out.ok = true;
    out.end = i;
    return out;
}

struct Parsed6 { bool ok; std::size_t end; std::array<std::uint8_t,16> ip; std::size_t written; };

// RFC 4291 text. `written` counts the leading bytes the caller stores, also
// for text that turns out to be bad.
Parsed6 parse_ipv6(std::u16string_view s) {
    Parsed6 out{};
    std::size_t i = 0, count = 0;
    std::ptrdiff_t gap = -1;
    const auto put = [&](unsigned word) {
        out.ip[count*2] = std::uint8_t(word >> 8);
        out.ip[count*2+1] = std::uint8_t(word);
        ++count;
    };
    const auto stop = [&] { out.end = i; out.written = count*2; return out; };
    if (s.starts_with(u"::")) { gap = 0; i = 2; }
    else if (s.starts_with(u":")) return stop();
    while (count < 8) {
        const auto first = i;
        unsigned word = 0;
        bool decimal = true;
        for (; i < s.size() && i < first+4; ++i) {
            const auto c = char16_t(s[i] | 32);
            if (s[i] >= u'0' && s[i] <= u'9') word = word*16+(s[i]-u'0');
            else if (c >= u'a' && c <= u'f') { word = word*16+(c-u'a'+10); decimal = false; }
            else break;
        }
        if (i == first) {
            if (gap == std::ptrdiff_t(count)) break; // text ends after "::"
            return stop();
        }
        if (i < s.size() && s[i] == u'.' && decimal && count <= 6) {
            const auto four = parse_ipv4(s.substr(first),true);
            if (!four.ok) { i = first+four.end; return stop(); }
            put(unsigned(four.ip[0] << 8 | four.ip[1]));
            put(unsigned(four.ip[2] << 8 | four.ip[3]));
            i = first+four.end;
            break;
        }
        if (i < s.size() && ((s[i] >= u'0' && s[i] <= u'9') || ((s[i] | 32) >= u'a' && (s[i] | 32) <= u'f'))) return stop();
        put(word);
        if (count == 8 || i >= s.size() || s[i] != u':') break;
        if (i+1 < s.size() && s[i+1] == u':') {
            if (gap >= 0) break;
            gap = std::ptrdiff_t(count);
            i += 2;
            continue;
        }
        if (i+1 >= s.size() && gap < 0) { ++i; return stop(); }
        if (gap >= 0 && i+1 < s.size()) {
            const auto c = char16_t(s[i+1] | 32);
            if (!((s[i+1] >= u'0' && s[i+1] <= u'9') || (c >= u'a' && c <= u'f'))) break;
        }
        ++i;
    }
    if (count < 8 && gap < 0) return stop();
    if (gap >= 0) {
        const auto tail = count*2-std::size_t(gap)*2;
        std::memmove(out.ip.data()+16-tail,out.ip.data()+gap*2,tail);
        std::memset(out.ip.data()+gap*2,0,16-tail-std::size_t(gap)*2);
    }
    out.ok = true;
    out.end = i;
    out.written = 16;
    return out;
}

std::string ipv4_text(const std::uint8_t* ip) {
    std::string out;
    for (unsigned i = 0; i < 4; ++i) out += (i ? "." : "")+std::to_string(ip[i]);
    return out;
}
// The longest run of at least two zero words becomes "::"; IPv4-compatible,
// mapped, translated and ISATAP addresses end in dotted form.
std::string ipv6_text(const std::array<std::uint8_t,16>& ip) {
    std::array<unsigned,8> w{};
    for (unsigned i = 0; i < 8; ++i) w[i] = unsigned(ip[2*i] << 8 | ip[2*i+1]);
    const bool low = !w[0] && !w[1] && !w[2] && !w[3];
    const bool four = (low && !w[4] && ((!w[5] && w[6]) || w[5] == 0xffff)) || (low && w[4] == 0xffff && !w[5]) ||
        (w[5] == 0x5efe && !(w[4] & ~0x200u));
    const unsigned words = four ? 6 : 8;
    unsigned best = words, length = 1;
    for (unsigned i = 0; i < words;) {
        unsigned n = 0;
        while (i+n < words && !w[i+n]) ++n;
        if (n > length) { best = i; length = n; }
        i += std::max(n,1u);
    }
    std::string out;
    char digits[8];
    for (unsigned i = 0; i < words;) {
        if (i == best) { out += "::"; i += length; continue; }
        if (!out.empty() && out.back() != ':') out += ':';
        std::snprintf(digits,sizeof digits,"%x",w[i++]);
        out += digits;
    }
    if (four) {
        if (out.back() != ':') out += ':';
        out += ipv4_text(ip.data()+12);
    }
    return out;
}

std::u16string c_string(Context& x, Va address) { return service::text(x,address,x.wide()); }
Dword character(Context& x) { return x.wide() ? 2 : 1; }

// The ":port" of the Ex functions, in network order; 0 is not a port.
std::optional<Word> parse_port(std::u16string_view s) {
    unsigned base = 10;
    if (s.size() > 2 && s[0] == u'0' && (s[1] | 32) == u'x') { base = 16; s.remove_prefix(2); }
    else if (s.size() > 1 && s[0] == u'0') { base = 8; s.remove_prefix(1); }
    std::uint64_t value = 0;
    if (s.empty()) return std::nullopt;
    for (const auto c : s) {
        unsigned digit = 99;
        if (c >= u'0' && c <= u'9') digit = c-u'0';
        else if ((c | 32) >= u'a' && (c | 32) <= u'f') digit = (c | 32)-u'a'+10;
        if (digit >= base) return std::nullopt;
        value = value*base+digit;
        if (value > 65535) return std::nullopt;
    }
    if (!value) return std::nullopt;
    return Word(value >> 8 | value << 8);
}
// (…, buffer, ULONG* characters): the size includes the terminator.
Va text_result(Context& x, const std::string& text, Va buffer, Va size) {
    const auto room = x.m.read<Dword>(size);
    x.m.write(size,Dword(text.size()+1));
    if (room < text.size()+1) return nt::invalid_parameter;
    const auto bytes = service::encoded(service::widen(text),x.wide());
    x.m.write(buffer,bytes.data(),bytes.size());
    return 0;
}

// ---- Paths -----------------------------------------------------------------

bool slash(char16_t c) { return c == u'\\' || c == u'/'; }

// RTL_PATH_TYPE: UNC, drive absolute, drive relative, rooted, relative,
// local device and root local device.
Dword path_type(std::u16string_view p) {
    const auto at = [&](std::size_t i) { return i < p.size() ? p[i] : u'\0'; };
    if (slash(at(0))) {
        if (!slash(at(1))) return 4;
        if (at(2) != u'.' && at(2) != u'?') return 1;
        return slash(at(3)) ? 6 : at(3) ? 1 : 7;
    }
    if (!at(0) || at(1) != u':') return 5;
    return slash(at(2)) ? 2 : 3;
}

// The DOS device a path names: byte offset << 16 | byte length, or 0.
Dword dos_device(std::u16string_view p) {
    std::size_t start = 0;
    const auto type = path_type(p);
    if (type == 1) return 0;
    if (type == 6) {
        // Only \\.\CON is the console; other device paths are what they say.
        if (p.size() == 7 && p[2] == u'.' && service::same(p.substr(4),u"CON")) return 8u << 16 | 6;
        return 0;
    }
    if (type == 7) return 0;
    if (type == 2 || type == 3) start = 2;
    for (auto i = start; i < p.size(); ++i) if (slash(p[i])) start = i+1;
    auto name = p.substr(start);
    if (const auto colon = name.find(u':'); colon != name.npos) name = name.substr(0,colon);
    if (const auto dot = name.find(u'.'); dot != name.npos) name = name.substr(0,dot);
    while (!name.empty() && name.back() == u' ') name.remove_suffix(1);
    bool device = false;
    for (const auto n : {u"CON",u"PRN",u"AUX",u"NUL",u"CONIN$",u"CONOUT$"}) device |= service::same(name,n);
    if (name.size() == 4 && name[3] >= u'1' && name[3] <= u'9')
        device |= service::same(name.substr(0,3),u"COM") || service::same(name.substr(0,3),u"LPT");
    return device ? Dword(start*2) << 16 | Dword(name.size()*2) : 0;
}

struct NtPath { std::u16string text; std::size_t file; }; // file: offset of the last part, or npos

NtPath nt_path(Context& x, std::u16string_view dos) {
    NtPath out;
    if (dos.starts_with(u"\\\\?\\")) out.text = u"\\??\\"+std::u16string(dos.substr(4));
    else if (dos.starts_with(u"\\??\\")) out.text = dos;
    else {
        std::u16string text(dos);
        if (path_type(dos) == 7) text += u'\\';
        const auto space = CoreOps::scratch(x,Va(text.size()+1)*2+65536);
        x.m.write(space.address,text.c_str(),(text.size()+1)*2);
        const auto full = space.address+(text.size()+1)*2;
        const auto length = win32(x,"GetFullPathNameW",{space.address,32767,full,0});
        if (length >= 32767) throw Status{0xc0000106}; // STATUS_NAME_TOO_LONG
        const auto path = x.c.wide(full,32768);
        const auto type = path_type(path);
        const bool device = type == 6 || type == 7;
        out.text = u"\\??\\"+(device ? path.substr(4) : type == 1 ? u"UNC\\"+path.substr(2) : path);
        if (device && dos_device(dos) && path_type(dos) != 6) return out.file = out.text.npos, out;
        if (type == 1) {
            // \\server\share is a root, which has no file part.
            const auto server = path.find(u'\\',2);
            if (server == path.npos || path.find(u'\\',server+1) == path.npos) return out.file = out.text.npos, out;
        }
    }
    const auto last = out.text.rfind(u'\\');
    out.file = last+1 < out.text.size() ? last+1 : out.text.npos;
    return out;
}

// Store an allocated, counted copy of `text` in a UNICODE_STRING.
Va store_unicode(Context& x, Va target, std::u16string_view text) {
    const auto block = win32(x,"HeapAlloc",{CoreOps::invoke(x,K,"GetProcessHeap",{}),0,text.size()*2+2});
    x.m.write(block,text.data(),text.size()*2);
    x.m.write<Word>(block+text.size()*2,0);
    x.m.write(target,Word(text.size()*2));
    x.m.write(target+2,Word(text.size()*2+2));
    x.m.write(target+8,block);
    return block;
}

// ---- Environment blocks ----------------------------------------------------

using Variables = std::vector<std::u16string>; // "name=value"

std::u16string_view variable_name(std::u16string_view entry) { return entry.substr(0,entry.find(u'=',1)); }
Variables variables(std::u16string_view block) {
    Variables out;
    while (!block.empty() && block[0]) {
        const auto end = block.find(u'\0');
        out.emplace_back(block.substr(0,end));
        if (end == block.npos) break;
        block.remove_prefix(end+1);
    }
    return out;
}
std::u16string block_text(const Variables& list) {
    std::u16string out;
    for (const auto& entry : list) { out += entry; out += u'\0'; }
    if (list.empty()) out += u'\0';
    out += u'\0';
    return out;
}
int order(std::u16string_view a, std::u16string_view b) {
    for (std::size_t i = 0; i < std::min(a.size(),b.size()); ++i) {
        const int d = int(Text::change_case(a[i],true))-int(Text::change_case(b[i],true));
        if (d) return d;
    }
    return a.size() < b.size() ? -1 : a.size() > b.size();
}
const std::u16string* lookup(const Variables& list, std::u16string_view name) {
    for (const auto& entry : list) if (service::same(variable_name(entry),name)) return &entry;
    return nullptr;
}

} // namespace

std::span<const CoreOps::Entry> CoreOps::nt_rtl() {
    static constexpr Handler forward = [](Context& x) -> Va {
        const auto& f = forward_of(x.name);
        // Enter the same sharded locks as the Win32 entry point without a
        // guest callback or fetching eleven arguments. A hook or a pending
        // callout still requires the ordinary callback protocol.
        if (f.sync && !active_callout && !x.r.stubs_open_.load(std::memory_order_acquire)) {
            if (f.result == Result::Same) return x.r.threads_.user_sync(*f.sync,x.c);
            // These NT wrappers preserve LastError, including on failure.
            const std::array args{x.arg(0),*f.sync == UserSync::Op::InitializeSectionSpin ? x.arg(1) : Va{}};
            Call request(x.m,args);
            x.r.threads_.user_sync(*f.sync,request);
            return 0;
        }
        const auto last = x.c.error();
        const auto result = invoke(x,f.library,f.target,{x.arg(0),x.arg(1),x.arg(2),x.arg(3),x.arg(4),x.arg(5),
                                                       x.arg(6),x.arg(7),x.arg(8),x.arg(9),x.arg(10)});
        if (f.result == Result::Same) return result;
        const auto status = f.result == Result::Zero || Dword(result) ? 0 : status_of(x.c.error());
        x.c.error(last);
        return status;
    };

    // ---- Locks ----
    static constexpr Handler section_ex = [](Context& x) -> Va { // (section, spin, flags)
        if (x.arg32(2) & 0xf8000000 || x.arg32(1) & 0xff000000) return x.arg32(1) & 0xff000000 ? 0xc00000f0 : 0xc00000f1;
        invoke(x,K,"InitializeCriticalSectionEx",{x.arg(0),x.arg(1),x.arg(2)});
        return 0;
    };
    // RTL_CRITICAL_SECTION: LockCount 8, RecursionCount 12, OwningThread 16
    static constexpr Handler section_locked = [](Context& x) -> Va { return x.m.read<Dword>(x.arg(0)+12) != 0; };
    static constexpr Handler section_mine = [](Context& x) -> Va {
        return x.m.read<Dword>(x.arg(0)+12) && x.m.read<Va>(x.arg(0)+16) == invoke(x,K,"GetCurrentThreadId",{});
    };
    static constexpr Handler sleep_condition = [](Context& x) -> Va { // (condition, lock, timeout*[, flags])
        return native(x,[&]() -> Va {
            const auto wait = milliseconds(timeout_ticks(x,x.arg(2)));
            const bool section = x.name.ends_with("CS");
            const auto done = section ? invoke(x,K,"SleepConditionVariableCS",{x.arg(0),x.arg(1),wait})
                                      : invoke(x,K,"SleepConditionVariableSRW",{x.arg(0),x.arg(1),wait,x.arg(3)});
            return Dword(done) ? 0 : timed_out;
        });
    };
    static constexpr Handler wait_address = [](Context& x) -> Va { // (address, compare, size, timeout*)
        return native(x,[&]() -> Va {
            const auto size = x.arg(2);
            if (size != 1 && size != 2 && size != 4 && size != 8) return nt::invalid_parameter;
            const auto wait = milliseconds(timeout_ticks(x,x.arg(3)));
            return Dword(invoke(x,B,"WaitOnAddress",{x.arg(0),x.arg(1),size,wait})) ? 0 : timed_out;
        });
    };
    // SYNCHRONIZATION_BARRIER (32 bytes) keeps its state in the caller's
    // memory: threads per phase, threads still missing, phase number and
    // waiting threads that a deletion waits for.
    static constexpr auto barrier_fill = [](Context& x) {
        const std::array<Dword,8> state{x.arg32(1),x.arg32(1),0,0,0,0,0,0};
        x.m.write(x.arg(0),state.data(),sizeof state);
    };
    static constexpr Handler barrier_create = [](Context& x) -> Va { // (barrier, threads, spins)
        if (!x.arg(0) || std::int32_t(x.arg32(1)) <= 0 || std::int32_t(x.arg32(2)) < -1) return x.fail(87);
        barrier_fill(x);
        return 1;
    };
    static constexpr Handler nt_barrier_create = [](Context& x) -> Va {
        return native(x,[&]() -> Va {
            if (!x.arg(0)) return nt::invalid_parameter;
            barrier_fill(x);
            return 0;
        });
    };
    static constexpr Handler barrier_enter = [](Context& x) -> Va { // (barrier, flags)
        const auto at = x.arg(0);
        if (!at) return 0;
        // The Win32 function opts out of safe deletion, the native one in.
        const bool counted = x.name.starts_with("Rtl") ? x.arg32(1) & 0x10000 : !(x.arg32(1) & 4);
        Dword phase{};
        bool last{};
        {
            std::lock_guard lock(x.r.core_mutex_);
            phase = x.m.read<Dword>(at+8);
            const auto missing = x.m.read<Dword>(at+4)-1;
            last = !missing;
            x.m.write(at+4,missing ? missing : x.m.read<Dword>(at));
            if (last) x.m.write(at+8,phase+1);
            else if (counted) x.m.write(at+12,x.m.read<Dword>(at+12)+1);
        }
        if (last) {
            invoke(x,B,"WakeByAddressAll",{at+8});
            return 1;
        }
        const auto expected = scratch(x,4);
        x.m.write(expected.address,phase);
        while (x.m.read<Dword>(at+8) == phase)
            if (!Dword(invoke(x,B,"WaitOnAddress",{at+8,expected.address,4,none}))) break;
        if (counted) {
            {
                std::lock_guard lock(x.r.core_mutex_);
                x.m.write(at+12,x.m.read<Dword>(at+12)-1);
            }
            invoke(x,B,"WakeByAddressAll",{at+12});
        }
        return 0;
    };
    static constexpr Handler barrier_delete = [](Context& x) -> Va {
        const auto at = x.arg(0);
        if (!at) return 1;
        const auto expected = scratch(x,4);
        while (const auto waiting = x.m.read<Dword>(at+12)) {
            x.m.write(expected.address,waiting);
            if (!Dword(invoke(x,B,"WaitOnAddress",{at+12,expected.address,4,none}))) break;
        }
        return 1;
    };

    // RTL_RESOURCE (0x60 bytes): a reader-writer lock whose owner may take
    // it again. ActiveCount is at 68 (-n: held exclusively n times) and the
    // owner's thread identifier at 72.
    static constexpr Handler resource_create = [](Context& x) -> Va {
        const std::array<std::uint8_t,0x60> zero{};
        x.m.write(x.arg(0),zero.data(),zero.size());
        return 0;
    };
    static constexpr Handler resource_acquire = [](Context& x) -> Va {
        const auto at = x.arg(0);
        const bool wait = x.arg32(1) & 0xff, exclusive = x.name.ends_with("Exclusive");
        const auto self = invoke(x,K,"GetCurrentThreadId",{});
        const auto expected = scratch(x,4);
        for (;;) {
            std::int32_t active{};
            {
                std::lock_guard lock(x.r.core_mutex_);
                active = x.m.read<std::int32_t>(at+68);
                const bool mine = active < 0 && x.m.read<Va>(at+72) == self;
                if (!active || mine || (active > 0 && !exclusive)) {
                    x.m.write<std::int32_t>(at+68,mine || (exclusive && !active) ? active-1 : active+1);
                    if (exclusive) x.m.write<Va>(at+72,self);
                    return 1;
                }
            }
            if (!wait) return 0;
            x.m.write(expected.address,active);
            if (!Dword(invoke(x,B,"WaitOnAddress",{at+68,expected.address,4,none}))) return 0;
        }
    };
    static constexpr Handler resource_release = [](Context& x) -> Va {
        const auto at = x.arg(0);
        {
            std::lock_guard lock(x.r.core_mutex_);
            auto active = x.m.read<std::int32_t>(at+68);
            if (!active) return 0;
            active += active < 0 ? 1 : -1;
            x.m.write(at+68,active);
            if (!active) x.m.write<Va>(at+72,0);
        }
        invoke(x,B,"WakeByAddressAll",{at+68});
        return 0;
    };
    static constexpr Handler nothing = [](Context&) -> Va { return 0; };

    // ---- Memory and arithmetic ----
    static constexpr Handler fill = [](Context& x) -> Va { // (address, length, value)
        const auto word = x.name == "RtlFillMemoryUlong";
        const Dword value = x.name == "RtlZeroMemory" ? 0 : word ? x.arg32(2) : (x.arg32(2) & 0xff)*0x01010101u;
        const auto length = word ? x.arg(1) & ~Va{3} : x.arg(1);
        const auto address = x.arg(0);
        if (!word) {
            if (auto* p = direct_span(x.m,address,length,fast_write)) {
                std::memset(p,static_cast<unsigned char>(value),length);
                return address;
            }
        }
        std::array<Dword,1024> page;
        std::fill_n(page.begin(),std::min<Va>(page.size(),length/4 + (length%4 != 0)),value);
        for (Va done = 0; done < length;) {
            const auto n = std::min<Va>(sizeof page,length-done);
            x.m.write(address+done,page.data(),n);
            done += n;
        }
        return address;
    };
    static constexpr Handler move = [](Context& x) -> Va {
        const auto dst = x.arg(0), src = x.arg(1), size = x.arg(2);
        if (const auto* in = direct_span(x.m,src,size,fast_read)) {
            if (auto* out = direct_span(x.m,dst,size,fast_write)) {
                std::memmove(out,in,size);
                return dst;
            }
        }
        // Preserve the full read before the checked write, even on overlap.
        std::array<std::byte,page_size> local;
        std::vector<std::byte> large;
        if (size > local.size()) large.resize(size);
        auto* bytes = large.empty() ? local.data() : large.data();
        x.m.read(src,bytes,size);
        x.m.write(dst,bytes,size);
        return dst;
    };
    // Lehmer's generator with the published multiplier and increment.
    static constexpr auto lehmer = [](Dword seed) { return Dword((Va(seed)*0x7fffffed+0x7fffffc3) % 0x7fffffff); };
    static constexpr Handler uniform = [](Context& x) -> Va {
        const auto value = lehmer(x.m.read<Dword>(x.arg(0)));
        x.m.write(x.arg(0),value);
        return value;
    };
    // Shuffles the uniform sequence through a table (Algorithm M).
    static constexpr Handler random = [](Context& x) -> Va {
        struct Table { std::array<Dword,128> value; };
        std::lock_guard lock(x.r.core_mutex_);
        auto& slot = x.r.core_state_["ntdll.random"];
        if (!slot) {
            auto table = std::make_shared<Table>();
            Dword seed = 0x4d595df4;
            for (auto& v : table->value) v = seed = lehmer(seed);
            slot = table;
        }
        auto& table = static_cast<Table*>(slot.get())->value;
        const auto first = lehmer(x.m.read<Dword>(x.arg(0)));
        const auto next = lehmer(first);
        x.m.write(x.arg(0),next);
        return std::exchange(table[next & 127],first);
    };
    static constexpr Handler all_access = [](Context& x) -> Va { return !(x.arg32(1) & ~x.arg32(0)); };
    static constexpr Handler any_access = [](Context& x) -> Va { return (x.arg32(1) & x.arg32(0)) != 0; };
    static constexpr Handler condition_mask = [](Context& x) -> Va { // (mask, type bits, condition)
        auto mask = x.arg(0);
        // Three bits per version field, in the order of the type bits.
        for (unsigned bit = 0; bit < 8; ++bit)
            if (x.arg32(1) >> bit & 1) { mask |= Va(x.arg32(2) & 7) << (3*bit); break; }
        return mask;
    };
    static constexpr Handler error_mode = [](Context& x) -> Va {
        if (x.name == "RtlGetThreadErrorMode") {
            const auto mode = Dword(invoke(x,K,"GetThreadErrorMode",{}));
            return (mode & 1 ? 0x10 : 0) | (mode & 2 ? 0x20 : 0) | (mode & 0x8000 ? 0x40 : 0);
        }
        const auto mode = x.arg32(0);
        if (mode & ~0x70u) return invalid_parameter_1;
        const auto space = scratch(x,4);
        invoke(x,K,"SetThreadErrorMode",{Va((mode & 0x10 ? 1 : 0) | (mode & 0x20 ? 2 : 0) | (mode & 0x40 ? 0x8000 : 0)),
                                         space.address});
        const auto old = x.m.read<Dword>(space.address);
        put<Dword>(x,x.arg(1),(old & 1 ? 0x10 : 0) | (old & 2 ? 0x20 : 0) | (old & 0x8000 ? 0x40 : 0));
        return 0;
    };
    static constexpr Handler set_error = [](Context& x) -> Va { x.c.error(x.arg32(0)); return 0; };
    static constexpr Handler set_status = [](Context& x) -> Va {
        const auto error = invoke(x,T,"RtlNtStatusToDosError",{x.arg(0)});
        x.c.error(Dword(error));
        return error;
    };
    static constexpr Handler status_error = [](Context& x) -> Va { return invoke(x,T,"RtlNtStatusToDosError",{x.arg(0)}); };
    static constexpr Handler heap_create = [](Context& x) -> Va { // (flags, base, reserve, commit, lock, parameters)
        if (x.arg(1) || x.arg(4)) return 0; // no heaps in caller memory
        return invoke(x,K,"HeapCreate",{x.arg32(0),x.arg(3),x.arg(2)});
    };
    static constexpr Handler heap_destroy = [](Context& x) -> Va {
        return Dword(invoke(x,K,"HeapDestroy",{x.arg(0)})) ? 0 : x.arg(0);
    };
    static constexpr Handler verify_version = [](Context& x) -> Va {
        const auto last = x.c.error();
        const auto result = invoke(x,K,"VerifyVersionInfoW",{x.arg(0),x.arg32(1),x.arg(2)});
        const auto error = x.c.error();
        x.c.error(last);
        return Dword(result) ? 0 : error == 1150 ? 0xc0000059 : nt::invalid_parameter; // STATUS_REVISION_MISMATCH
    };
    static constexpr Handler product_type = [](Context& x) -> Va { x.m.write<Dword>(x.arg(0),1); return 1; };

    // ---- Time ----
    static constexpr Handler time_fields = [](Context& x) -> Va { // (LARGE_INTEGER*, TIME_FIELDS*)
        const auto time = x.m.read<std::int64_t>(x.arg(0));
        const auto days = time/day;
        const auto rest = time%day;
        std::array<Word,8> f{};
        if (x.name == "RtlTimeToElapsedTimeFields") f[2] = Word(days);
        else {
            const auto date = civil_from_days(days);
            f[0] = Word(date[0]); f[1] = Word(date[1]); f[2] = Word(date[2]); f[7] = Word((days+1)%7);
        }
        f[3] = Word(rest/(3600*second)); f[4] = Word(rest/(60*second)%60); f[5] = Word(rest/second%60);
        f[6] = Word(rest/10000%1000);
        x.m.write(x.arg(1),f.data(),sizeof f);
        return 0;
    };
    static constexpr Handler fields_time = [](Context& x) -> Va { // (TIME_FIELDS*, LARGE_INTEGER*)
        std::array<std::int16_t,8> f;
        x.m.read(x.arg(0),f.data(),sizeof f);
        if (f[0] < 1601 || f[1] < 1 || f[1] > 12 || f[2] < 1 || f[3] < 0 || f[3] > 23 || f[4] < 0 || f[4] > 59 ||
            f[5] < 0 || f[5] > 59 || f[6] < 0 || f[6] > 999) return 0;
        const auto start = days_from_civil(f[0],unsigned(f[1]),1);
        const auto end = f[1] == 12 ? days_from_civil(f[0]+1,1,1) : days_from_civil(f[0],unsigned(f[1])+1,1);
        if (f[2] > end-start) return 0;
        x.m.write<std::int64_t>(x.arg(1),(start+f[2]-1)*day+((f[3]*60+f[4])*60+f[5])*second+f[6]*10000ll);
        return 1;
    };
    static constexpr Handler to_seconds = [](Context& x) -> Va { // (LARGE_INTEGER*, ULONG*)
        const auto base = x.name.ends_with("1970") ? seconds_to_1970 : seconds_to_1980;
        const auto value = x.m.read<std::int64_t>(x.arg(0))/second-base;
        if (value < 0 || value > 0xffffffffll) return 0;
        x.m.write(x.arg(1),Dword(value));
        return 1;
    };
    static constexpr Handler from_seconds = [](Context& x) -> Va { // (ULONG, LARGE_INTEGER*)
        const auto base = x.name == "RtlSecondsSince1970ToTime" ? seconds_to_1970 : seconds_to_1980;
        x.m.write<std::int64_t>(x.arg(1),(base+x.arg32(0))*second);
        return 0;
    };
    static constexpr Handler zone_time = [](Context& x) -> Va { // (from*, to*)
        return native(x,[&]() -> Va {
            const bool local = x.name == "RtlSystemTimeToLocalTime";
            const auto space = scratch(x,48);
            // The bias in force now, as both functions document.
            win32(x,"GetSystemTimeAsFileTime",{space.address},~Va{0});
            win32(x,"FileTimeToLocalFileTime",{space.address,space.address+8});
            const auto bias = x.m.read<std::int64_t>(space.address+8)-x.m.read<std::int64_t>(space.address);
            const auto time = x.m.read<std::int64_t>(x.arg(0));
            x.m.write<std::int64_t>(x.arg(1),local ? time+bias : time-bias);
            return 0;
        });
    };
    static constexpr Handler zone_information = [](Context& x) -> Va {
        return native(x,[&]() -> Va {
            const auto name = x.name == "RtlQueryTimeZoneInformation" ? "GetTimeZoneInformation" : "GetDynamicTimeZoneInformation";
            win32(x,name,{x.arg(0)},none);
            return 0;
        });
    };
    static constexpr Handler performance_counter = [](Context& x) -> Va { // (counter*, frequency*)
        return native(x,[&]() -> Va {
            if (!x.arg(0)) return nt::access_violation;
            if ((x.arg(0) | x.arg(1)) & 7) return misaligned;
            win32(x,"QueryPerformanceCounter",{x.arg(0)});
            if (x.arg(1)) win32(x,"QueryPerformanceFrequency",{x.arg(1)});
            return 0;
        });
    };
    static constexpr Handler precise_time = [](Context& x) -> Va {
        const auto space = scratch(x,8);
        invoke(x,K,"GetSystemTimePreciseAsFileTime",{space.address});
        return x.m.read<Va>(space.address);
    };

    // ---- Bitmaps ----
    static constexpr Handler bitmap_create = [](Context& x) -> Va { // (header, buffer, size)
        x.m.write(x.arg(0),x.arg32(2));
        x.m.write(x.arg(0)+8,x.arg(1));
        return 0;
    };
    static constexpr Handler bitmap_all = [](Context& x) -> Va {
        const Bitmap b(x,x.arg(0),false);
        const auto count = (Va(b.size)+31)/32;
        const bool set = x.name == "RtlSetAllBits";
        if (auto* out = direct_span(x.m,b.buffer,count*4,fast_write)) std::memset(out,set ? 0xff : 0,count*4);
        else {
            const std::vector<Dword> words(count,set ? none : 0);
            x.m.write(b.buffer,words.data(),words.size()*4);
        }
        return 0;
    };
    static constexpr Handler bitmap_change = [](Context& x) -> Va { // (header, start, count) or (header, bit)
        Bitmap b(x,x.arg(0),false);
        b.change(x.arg32(1),x.name.ends_with("Bits") ? x.arg32(2) : 1,x.name.starts_with("RtlSet"));
        return 0;
    };
    static constexpr Handler bitmap_test = [](Context& x) -> Va {
        const Bitmap b(x,x.arg(0),false);
        const auto i = x.arg32(1);
        return x.m.read<Dword>(b.buffer+i/32*4) >> (i%32) & 1;
    };
    static constexpr Handler bitmap_are = [](Context& x) -> Va { // (header, start, count)
        const Bitmap b(x,x.arg(0));
        const auto start = x.arg32(1), count = x.arg32(2);
        if (!count || start >= b.size || count > b.size-start) return 0;
        return b.next(start,x.name == "RtlAreBitsClear") >= start+count;
    };
    static constexpr Handler bitmap_find = [](Context& x) -> Va { // (header, count, hint)
        Bitmap b(x,x.arg(0));
        const bool set = x.name.starts_with("RtlFindSet");
        const auto at = b.find(x.arg32(1),x.arg32(2),set);
        if (at != none && x.name.find("And") != x.name.npos) b.change(at,x.arg32(1),!set);
        return at;
    };
    static constexpr Handler bitmap_run = [](Context& x) -> Va { // (header[, from], start*)
        const Bitmap b(x,x.arg(0));
        const bool set = x.name.ends_with("Set"), forward_run = x.name.find("Forward") != x.name.npos;
        const auto from = forward_run ? x.arg32(1) : 0;
        const auto out = x.arg(forward_run ? 2 : 1);
        const auto r = b.run(from,set);
        x.m.write(out,r.length ? r.start : forward_run ? from : 0);
        return r.length;
    };
    static constexpr Handler bitmap_backward = [](Context& x) -> Va { // (header, from, start*)
        const Bitmap b(x,x.arg(0));
        const bool set = x.name.ends_with("Set");
        auto i = std::int64_t(std::min(x.arg32(1),b.size-1));
        if (!b.size) i = -1;
        while (i >= 0 && b.bit(Dword(i)) != set) --i;
        if (i < 0) { x.m.write(x.arg(2),x.arg32(1)); return 0; }
        const auto end = i;
        while (i > 0 && b.bit(Dword(i-1)) == set) --i;
        x.m.write(x.arg(2),Dword(i));
        return Va(end-i+1);
    };
    static constexpr Handler bitmap_longest = [](Context& x) -> Va { // (header, start*)
        const Bitmap b(x,x.arg(0));
        const bool set = x.name.ends_with("Set");
        Bitmap::Run best{0,0};
        for (auto r = b.run(0,set); r.length; r = b.run(r.start+r.length,set)) if (r.length > best.length) best = r;
        x.m.write(x.arg(1),best.start);
        return best.length;
    };
    static constexpr Handler bitmap_runs = [](Context& x) -> Va { // (header, runs, count, longest)
        const Bitmap b(x,x.arg(0));
        const bool set = x.name == "RtlFindSetRuns";
        std::vector<Bitmap::Run> runs;
        for (auto r = b.run(0,set); r.length; r = b.run(r.start+r.length,set)) {
            if (!(x.arg32(3) & 0xff) && runs.size() == x.arg32(2)) break;
            runs.push_back(r);
        }
        std::ranges::stable_sort(runs,std::ranges::greater{},&Bitmap::Run::length);
        if (runs.size() > x.arg32(2)) runs.resize(x.arg32(2));
        x.m.write(x.arg(1),runs.data(),runs.size()*8);
        return runs.size();
    };
    static constexpr Handler bitmap_count = [](Context& x) -> Va {
        const Bitmap b(x,x.arg(0));
        Dword set = 0;
        for (Dword i = 0; i < b.size; i += 32) {
            const auto n = b.size-i;
            set += Dword(std::popcount(b.words[i/32] & (n >= 32 ? none : (1u << n)-1)));
        }
        return x.name == "RtlNumberOfSetBits" ? set : b.size-set;
    };
    static constexpr Handler significant = [](Context& x) -> Va {
        if (!x.arg(0)) return Va(0xff);
        return Va(x.name == "RtlFindLeastSignificantBit" ? std::countr_zero(x.arg(0)) : 63-std::countl_zero(x.arg(0)));
    };

    // ---- IP addresses ----
    static constexpr Handler ipv4_string = [](Context& x) -> Va { // (address, buffer): the end of the text
        std::array<std::uint8_t,4> ip;
        x.m.read(x.arg(0),ip.data(),4);
        const auto text = ipv4_text(ip.data());
        if (!x.arg(1)) return ~Va{0};
        const auto bytes = service::encoded(service::widen(text),x.wide());
        x.m.write(x.arg(1),bytes.data(),bytes.size());
        return x.arg(1)+text.size()*character(x);
    };
    static constexpr Handler ipv4_string_ex = [](Context& x) -> Va { // (address, port, buffer, size*)
        if (!x.arg(0) || !x.arg(2) || !x.arg(3)) return nt::invalid_parameter;
        std::array<std::uint8_t,4> ip;
        x.m.read(x.arg(0),ip.data(),4);
        auto text = ipv4_text(ip.data());
        if (const auto port = Word(x.arg(1))) text += ":"+std::to_string(__builtin_bswap16(port));
        return text_result(x,text,x.arg(2),x.arg(3));
    };
    static constexpr Handler ipv6_string = [](Context& x) -> Va {
        std::array<std::uint8_t,16> ip;
        x.m.read(x.arg(0),ip.data(),16);
        const auto text = ipv6_text(ip);
        if (!x.arg(1)) return ~Va{0};
        auto bytes = service::encoded(service::widen(text),x.wide());
        x.m.write(x.arg(1),bytes.data(),bytes.size());
        // The last character of the 46 the buffer must have ends the text.
        if (x.wide()) x.m.write<Word>(x.arg(1)+90,0);
        else x.m.write<std::uint8_t>(x.arg(1)+45,0);
        return x.arg(1)+text.size()*character(x);
    };
    static constexpr Handler ipv6_string_ex = [](Context& x) -> Va { // (address, scope, port, buffer, size*)
        if (!x.arg(0) || !x.arg(3) || !x.arg(4)) return nt::invalid_parameter;
        std::array<std::uint8_t,16> ip;
        x.m.read(x.arg(0),ip.data(),16);
        auto text = ipv6_text(ip);
        if (x.arg32(1)) text += "%"+std::to_string(x.arg32(1));
        if (const auto port = Word(x.arg(2))) text = "["+text+"]:"+std::to_string(__builtin_bswap16(port));
        return text_result(x,text,x.arg(3),x.arg(4));
    };
    static constexpr Handler string_ipv4 = [](Context& x) -> Va { // (string, strict, terminator*, address*)
        const auto parsed = parse_ipv4(c_string(x,x.arg(0)),x.arg32(1) & 0xff);
        x.m.write(x.arg(2),x.arg(0)+parsed.end*character(x));
        if (!parsed.ok) return nt::invalid_parameter;
        x.m.write(x.arg(3),parsed.ip.data(),4);
        return 0;
    };
    static constexpr Handler string_ipv4_ex = [](Context& x) -> Va { // (string, strict, address*, port*)
        if (!x.arg(0) || !x.arg(2) || !x.arg(3)) return nt::invalid_parameter;
        const auto text = c_string(x,x.arg(0));
        const auto parsed = parse_ipv4(text,x.arg32(1) & 0xff);
        if (!parsed.ok) return nt::invalid_parameter;
        x.m.write(x.arg(2),parsed.ip.data(),4);
        Word port = 0;
        if (parsed.end < text.size()) {
            if (text[parsed.end] != u':') return nt::invalid_parameter;
            const auto value = parse_port(std::u16string_view(text).substr(parsed.end+1));
            if (!value) return nt::invalid_parameter;
            port = *value;
        }
        x.m.write(x.arg(3),port);
        return 0;
    };
    static constexpr Handler string_ipv6 = [](Context& x) -> Va { // (string, terminator*, address*)
        const auto parsed = parse_ipv6(c_string(x,x.arg(0)));
        if (parsed.written) x.m.write(x.arg(2),parsed.ip.data(),parsed.written);
        x.m.write(x.arg(1),x.arg(0)+parsed.end*character(x));
        return parsed.ok ? 0 : nt::invalid_parameter;
    };
    static constexpr Handler string_ipv6_ex = [](Context& x) -> Va { // (string, address*, scope*, port*)
        if (!x.arg(0) || !x.arg(1) || !x.arg(2) || !x.arg(3)) return nt::invalid_parameter;
        const auto whole = c_string(x,x.arg(0));
        std::u16string_view text = whole;
        const bool bracket = text.starts_with(u"[");
        if (bracket) text.remove_prefix(1);
        const auto parsed = parse_ipv6(text);
        if (parsed.written) x.m.write(x.arg(1),parsed.ip.data(),parsed.written);
        if (!parsed.ok) return nt::invalid_parameter;
        text.remove_prefix(parsed.end);
        std::uint64_t scope = 0;
        Word port = 0;
        if (text.starts_with(u"%")) {
            text.remove_prefix(1);
            if (text.empty() || text[0] < u'0' || text[0] > u'9') return nt::invalid_parameter;
            for (; !text.empty() && text[0] >= u'0' && text[0] <= u'9'; text.remove_prefix(1)) {
                scope = scope*10+(text[0]-u'0');
                if (scope > 0xffffffff) return nt::invalid_parameter;
            }
        }
        if (bracket) {
            if (!text.starts_with(u"]")) return nt::invalid_parameter;
            text.remove_prefix(1);
            if (text.starts_with(u":")) {
                const auto value = parse_port(text.substr(1));
                if (!value) return nt::invalid_parameter;
                port = *value;
                text = {};
            }
        }
        if (!text.empty()) return nt::invalid_parameter;
        x.m.write(x.arg(2),Dword(scope));
        x.m.write(x.arg(3),port);
        return 0;
    };
    static constexpr Handler ethernet_string = [](Context& x) -> Va { // (address, buffer)
        std::array<std::uint8_t,6> mac;
        x.m.read(x.arg(0),mac.data(),6);
        char text[18];
        std::snprintf(text,sizeof text,"%02X-%02X-%02X-%02X-%02X-%02X",mac[0],mac[1],mac[2],mac[3],mac[4],mac[5]);
        const auto bytes = service::encoded(service::widen(text),x.wide());
        x.m.write(x.arg(1),bytes.data(),bytes.size());
        return x.arg(1)+17*character(x);
    };

    // ---- Paths ----
    static constexpr Handler dos_type = [](Context& x) -> Va { return path_type(x.c.wide(x.arg(0),1u << 16)); };
    static constexpr Handler device_name = [](Context& x) -> Va { return dos_device(x.c.wide(x.arg(0),1u << 16)); };
    // At most eight characters, and at most three after the only period.
    static constexpr Handler legal_name = [](Context& x) -> Va { // (name, OEM_STRING*, spaces*)
        const auto name = unicode(x,x.arg(0));
        if (name.empty() || name.size() > 12) return 0;
        std::u16string upper;
        bool spaces = false;
        for (const auto c : name) upper += Text::change_case(c,true);
        const auto oem = service::narrow(upper);
        if (name != u"." && name != u"..") {
            const auto dot = name.find(u'.');
            const auto base = name.substr(0,dot);
            if (base.empty() || base.size() > 8 || base.back() == u' ') return 0;
            if (dot != name.npos) {
                const auto extension = name.substr(dot+1);
                if (extension.empty() || extension.size() > 3 || extension.find(u'.') != extension.npos ||
                    extension.back() == u' ') return 0;
            }
            for (const auto c : name) {
                if (c < 32 || std::u16string_view(u"\"*+,/:;<=>?[\\]|").find(c) != std::u16string_view::npos) return 0;
                spaces |= c == u' ';
            }
        }
        if (x.arg(1)) {
            if (x.m.read<Word>(x.arg(1)+2) < oem.size()) return 0;
            x.m.write(x.arg(1),Word(oem.size()));
            x.m.write(x.m.read<Va>(x.arg(1)+8),oem.data(),oem.size());
        }
        put<std::uint8_t>(x,x.arg(2),spaces);
        return 1;
    };
    static constexpr Handler full_path = [](Context& x) -> Va { // (name, bytes, buffer, file part*)
        if (!x.arg(0) || !x.m.read<Word>(x.arg(0))) return 0;
        const auto name = x.c.wide(x.arg(0),1u << 16);
        if (name.find_first_not_of(u' ') == name.npos) return 0;
        const auto length = Dword(invoke(x,K,"GetFullPathNameW",{x.arg(0),x.arg32(1)/2,x.arg(2),x.arg(3)}));
        return Va(length)*2;
    };
    static constexpr auto to_nt_path = [](Context& x) -> Va { // (dos, UNICODE_STRING*, file part**, relative*)
        if (x.arg(3)) { // RTL_RELATIVE_NAME_U: nothing is relative to a handle
            const std::array<std::uint8_t,32> zero{};
            x.m.write(x.arg(3),zero.data(),x.name.find("Relative") != x.name.npos ? 32 : 24);
        }
        if (!x.arg(0)) return nt::name_invalid;
        const auto dos = x.c.wide(x.arg(0),1u << 16);
        if (dos.empty()) return nt::name_invalid;
        const auto path = nt_path(x,dos);
        if (path.text.size() > 32766) return 0xc0000106;
        const auto block = store_unicode(x,x.arg(1),path.text);
        put<Va>(x,x.arg(2),path.file == path.text.npos ? 0 : block+path.file*2);
        return 0;
    };
    static constexpr Handler nt_path_status = [](Context& x) -> Va { return native(x,[&] { return to_nt_path(x); }); };
    static constexpr Handler nt_path_bool = [](Context& x) -> Va { return !native(x,[&] { return to_nt_path(x); }); };
    static constexpr Handler current_directory = [](Context& x) -> Va { // (bytes, buffer): bytes
        return Va(Dword(invoke(x,K,"GetCurrentDirectoryW",{x.arg32(0)/2,x.arg(1)})))*2;
    };
    static constexpr Handler set_directory = [](Context& x) -> Va { // (UNICODE_STRING*)
        return native(x,[&]() -> Va {
            const auto name = unicode(x,x.arg(0));
            const auto space = scratch(x,name.size()*2+2);
            x.m.write(space.address,name.c_str(),name.size()*2+2);
            win32(x,"SetCurrentDirectoryW",{space.address});
            return 0;
        });
    };
    static constexpr Handler file_exists = [](Context& x) -> Va {
        const auto last = x.c.error();
        const auto found = Dword(invoke(x,K,"GetFileAttributesW",{x.arg(0)})) != none;
        x.c.error(last);
        return found;
    };

    // ---- Environment ----
    // The block that `address` points at, or the process environment.
    static constexpr auto environment_text = [](Context& x, Va address) {
        return address ? Environment::read_block(x.m,address,true) : x.r.env_.snapshot();
    };
    static constexpr auto heap_text = [](Context& x, std::u16string_view text) -> Va {
        const auto block = win32(x,"HeapAlloc",{invoke(x,K,"GetProcessHeap",{}),0,text.size()*2});
        x.m.write(block,text.data(),text.size()*2);
        return block;
    };
    static constexpr Handler environment_create = [](Context& x) -> Va { // (inherit, block**)
        return native(x,[&]() -> Va {
            const auto text = x.arg32(0) & 0xff ? block_text(variables(environment_text(x,0))) : std::u16string(2,u'\0');
            x.m.write(x.arg(1),heap_text(x,text));
            return 0;
        });
    };
    static constexpr Handler environment_destroy = [](Context& x) -> Va {
        invoke(x,K,"HeapFree",{invoke(x,K,"GetProcessHeap",{}),0,x.arg(0)});
        return 0;
    };
    static constexpr Handler environment_set = [](Context& x) -> Va { // (block**, name, value)
        return native(x,[&]() -> Va {
            const auto name = unicode(x,x.arg(1));
            if (name.empty() || name.find(u'=',1) != name.npos) return nt::invalid_parameter;
            std::optional<std::u16string> value;
            if (x.arg(2)) value = unicode(x,x.arg(2));
            if (!x.arg(0)) {
                const auto space = scratch(x,name.size()*2+(value ? value->size()*2 : 0)+4);
                x.m.write(space.address,name.c_str(),name.size()*2+2);
                const auto text = space.address+name.size()*2+2;
                if (value) x.m.write(text,value->c_str(),value->size()*2+2);
                if (!Dword(invoke(x,K,"SetEnvironmentVariableW",{space.address,value ? text : 0})) && value)
                    return status_of(x.c.error());
                return 0;
            }
            const auto old = x.m.read<Va>(x.arg(0));
            auto list = variables(environment_text(x,old));
            std::erase_if(list,[&](const auto& entry) { return service::same(variable_name(entry),name); });
            if (value) {
                const auto at = std::ranges::find_if(list,[&](const auto& entry) { return order(variable_name(entry),name) > 0; });
                list.insert(at,name+u"="+*value);
            }
            x.m.write(x.arg(0),heap_text(x,block_text(list)));
            invoke(x,K,"HeapFree",{invoke(x,K,"GetProcessHeap",{}),0,old});
            return 0;
        });
    };
    static constexpr Handler environment_query = [](Context& x) -> Va {
        return native(x,[&]() -> Va {
            const bool counted = x.name.ends_with("_U"); // (block, name, value)
            std::u16string name;
            if (counted) name = unicode(x,x.arg(1));
            else {                                       // (block, name, length, value, length, needed*)
                name.resize(x.arg(2));
                x.m.read(x.arg(1),name.data(),name.size()*2);
            }
            const auto list = variables(environment_text(x,x.arg(0)));
            const auto* entry = lookup(list,name);
            if (!entry) {
                if (counted) x.m.write<Word>(x.arg(2),0);
                else put<Va>(x,x.arg(5),0);
                return 0xc0000100; // STATUS_VARIABLE_NOT_FOUND
            }
            const auto value = entry->substr(std::min(entry->size(),name.size()+1));
            if (counted) {
                const auto room = x.m.read<Word>(x.arg(2)+2);
                x.m.write(x.arg(2),Word(value.size()*2));
                if (room < value.size()*2) return too_small;
                const auto buffer = x.m.read<Va>(x.arg(2)+8);
                x.m.write(buffer,value.data(),value.size()*2);
                if (room >= value.size()*2+2) x.m.write<Word>(buffer+value.size()*2,0);
                return 0;
            }
            const auto room = x.arg(4);
            if (room < value.size()) {
                x.m.write<Va>(x.arg(5),value.size()+1);
                return too_small;
            }
            x.m.write<Va>(x.arg(5),value.size());
            x.m.write(x.arg(3),value.data(),value.size()*2);
            if (room > value.size()) x.m.write<Word>(x.arg(3)+value.size()*2,0);
            return 0;
        });
    };
    static constexpr auto expand = [](Context& x, Va block, std::u16string_view source) {
        const auto list = variables(environment_text(x,block));
        std::u16string out;
        while (!source.empty()) {
            const auto start = source.find(u'%');
            out += source.substr(0,start);
            if (start == source.npos) break;
            source.remove_prefix(start);
            const auto end = source.find(u'%',1);
            const auto* entry = end == source.npos || end == 1 ? nullptr : lookup(list,source.substr(1,end-1));
            if (entry) {
                out += entry->substr(end);
                source.remove_prefix(end+1);
            } else { // left as it is; its second % may start another name
                const auto keep = end == source.npos ? source.size() : end;
                out += source.substr(0,keep);
                source.remove_prefix(keep);
            }
        }
        return out;
    };
    static constexpr Handler environment_expand = [](Context& x) -> Va {
        return native(x,[&]() -> Va {
            if (x.name.ends_with("_U")) { // (block, source, target, needed*)
                const auto text = expand(x,x.arg(0),unicode(x,x.arg(1)));
                put<Dword>(x,x.arg(3),Dword(text.size()*2+2));
                const auto room = x.m.read<Word>(x.arg(2)+2);
                if (room < text.size()*2+2) return too_small;
                x.m.write(x.arg(2),Word(text.size()*2));
                x.m.write(x.m.read<Va>(x.arg(2)+8),text.c_str(),text.size()*2+2);
                return 0;
            }
            std::u16string source(x.arg(2),u'\0'); // (block, source, length, target, length, needed*)
            x.m.read(x.arg(1),source.data(),source.size()*2);
            const auto text = expand(x,x.arg(0),source);
            put<Va>(x,x.arg(5),text.size()+1);
            if (x.arg(4) < text.size()+1) {
                if (x.arg(4)) x.m.write(x.arg(3),text.data(),x.arg(4)*2);
                return too_small;
            }
            x.m.write(x.arg(3),text.c_str(),text.size()*2+2);
            return 0;
        });
    };

    // ---- Atoms ----
    static constexpr auto atom_buffer = [](Context& x, Va text, Dword bytes) -> std::u16string {
        if (!text) return {};
        std::u16string name(bytes/2,u'\0');
        x.m.read(text,name.data(),name.size()*2);
        return name;
    };
    static constexpr Handler nt_atom = [](Context& x) -> Va { // (name, bytes, atom*)
        return native(x,[&]() -> Va {
            const auto name = atom_buffer(x,x.arg(0),x.arg32(1));
            if (name.empty() || name.size() > 255) return nt::invalid_parameter;
            const auto space = scratch(x,name.size()*2+2);
            x.m.write(space.address,name.c_str(),name.size()*2+2);
            const auto atom = win32(x,x.name == "NtAddAtom" ? "GlobalAddAtomW" : "GlobalFindAtomW",{space.address});
            put<Word>(x,x.arg(2),Word(atom));
            return 0;
        });
    };
    static constexpr Handler nt_delete_atom = [](Context& x) -> Va {
        return native(x,[&]() -> Va {
            const auto last = x.c.error();
            x.c.error(0);
            invoke(x,K,"GlobalDeleteAtom",{x.arg32(0) & 0xffff});
            const auto error = x.c.error();
            x.c.error(last);
            return error ? Dword(nt::invalid_handle) : 0;
        });
    };

    static constexpr Entry entries[]{
        {T,"RtlInitializeCriticalSection",forward},{T,"RtlInitializeCriticalSectionAndSpinCount",forward},
        {T,"RtlDeleteCriticalSection",forward},{T,"RtlEnterCriticalSection",forward},{T,"RtlLeaveCriticalSection",forward},
        {T,"RtlTryEnterCriticalSection",forward},{T,"RtlSetCriticalSectionSpinCount",forward},
        {T,"RtlInitializeSRWLock",forward},{T,"RtlAcquireSRWLockExclusive",forward},{T,"RtlAcquireSRWLockShared",forward},
        {T,"RtlReleaseSRWLockExclusive",forward},{T,"RtlReleaseSRWLockShared",forward},
        {T,"RtlTryAcquireSRWLockExclusive",forward},{T,"RtlTryAcquireSRWLockShared",forward},
        {T,"RtlInitializeConditionVariable",forward},{T,"RtlWakeConditionVariable",forward},
        {T,"RtlWakeAllConditionVariable",forward},{T,"RtlRunOnceInitialize",forward},
        {T,"RtlWakeAddressAll",forward},{T,"RtlWakeAddressSingle",forward},
        {T,"RtlEncodePointer",forward},{T,"RtlDecodePointer",forward},{T,"RtlEncodeSystemPointer",forward},
        {T,"RtlDecodeSystemPointer",forward},{T,"RtlGetLastWin32Error",forward},{T,"RtlGetCurrentProcessorNumber",forward},
        {T,"RtlGetCurrentProcessorNumberEx",forward},{T,"RtlQueryPerformanceCounter",forward},
        {T,"RtlQueryPerformanceFrequency",forward},{T,"RtlQueryUnbiasedInterruptTime",forward},
        {T,"RtlGetProductInfo",forward},{T,"RtlLockHeap",forward},{T,"RtlUnlockHeap",forward},{T,"RtlCompactHeap",forward},
        {T,"RtlGetProcessHeaps",forward},{T,"RtlSetHeapInformation",forward},{T,"RtlQueryHeapInformation",forward},
        {T,"RtlSetSearchPathMode",forward},{T,"RtlInitBarrier",nt_barrier_create},{T,"RtlDeleteBarrier",barrier_delete},
        {T,"RtlCreateSecurityDescriptor",forward},{T,"RtlValidSecurityDescriptor",forward},
        {T,"RtlLengthSecurityDescriptor",forward},{T,"RtlAbsoluteToSelfRelativeSD",forward},
        {T,"RtlSelfRelativeToAbsoluteSD",forward},{T,"RtlGetControlSecurityDescriptor",forward},
        {T,"RtlSetControlSecurityDescriptor",forward},{T,"RtlGetDaclSecurityDescriptor",forward},
        {T,"RtlGetSaclSecurityDescriptor",forward},{T,"RtlGetOwnerSecurityDescriptor",forward},
        {T,"RtlGetGroupSecurityDescriptor",forward},{T,"RtlSetDaclSecurityDescriptor",forward},
        {T,"RtlSetSaclSecurityDescriptor",forward},{T,"RtlSetOwnerSecurityDescriptor",forward},
        {T,"RtlSetGroupSecurityDescriptor",forward},{T,"RtlCreateAcl",forward},{T,"RtlValidAcl",forward},
        {T,"RtlAddAce",forward},{T,"RtlDeleteAce",forward},{T,"RtlGetAce",forward},{T,"RtlFirstFreeAce",forward},
        {T,"RtlAddAccessAllowedAce",forward},{T,"RtlAddAccessAllowedAceEx",forward},{T,"RtlAddAccessDeniedAce",forward},
        {T,"RtlAddAccessDeniedAceEx",forward},{T,"RtlAddAuditAccessAce",forward},{T,"RtlAddMandatoryAce",forward},
        {T,"RtlQueryInformationAcl",forward},{T,"RtlSetInformationAcl",forward},{T,"RtlMapGenericMask",forward},
        {T,"RtlImpersonateSelf",forward},

        {T,"RtlInitializeCriticalSectionEx",section_ex},{T,"RtlIsCriticalSectionLocked",section_locked},
        {T,"RtlIsCriticalSectionLockedByThread",section_mine},{T,"RtlSleepConditionVariableCS",sleep_condition},
        {T,"RtlSleepConditionVariableSRW",sleep_condition},{T,"RtlWaitOnAddress",wait_address},
        {T,"RtlBarrier",barrier_enter},{T,"RtlBarrierForDelete",barrier_enter},
        {K,"InitializeSynchronizationBarrier",barrier_create},{K,"EnterSynchronizationBarrier",barrier_enter},
        {K,"DeleteSynchronizationBarrier",barrier_delete},
        {T,"RtlInitializeResource",resource_create},{T,"RtlAcquireResourceExclusive",resource_acquire},
        {T,"RtlAcquireResourceShared",resource_acquire},{T,"RtlReleaseResource",resource_release},
        {T,"RtlDeleteResource",nothing},

        {T,"RtlFillMemory",fill},{T,"RtlFillMemoryUlong",fill},{T,"RtlZeroMemory",fill},{T,"RtlMoveMemory",move},
        {T,"RtlUniform",uniform},{T,"RtlRandom",random},{T,"RtlRandomEx",random},
        {T,"RtlAreAllAccessesGranted",all_access},{T,"RtlAreAnyAccessesGranted",any_access},
        {T,"VerSetConditionMask",condition_mask},{T,"RtlGetThreadErrorMode",error_mode},
        {T,"RtlSetThreadErrorMode",error_mode},{T,"RtlSetLastWin32Error",set_error},{T,"RtlRestoreLastWin32Error",set_error},
        {T,"RtlSetLastWin32ErrorAndNtStatusFromNtStatus",set_status},{T,"RtlNtStatusToDosErrorNoTeb",status_error},
        {T,"RtlCreateHeap",heap_create},{T,"RtlDestroyHeap",heap_destroy},{T,"RtlVerifyVersionInfo",verify_version},
        {T,"RtlGetNtProductType",product_type},{T,"RtlGetNtGlobalFlags",nothing},

        {T,"RtlTimeToTimeFields",time_fields},{T,"RtlTimeToElapsedTimeFields",time_fields},
        {T,"RtlTimeFieldsToTime",fields_time},{T,"RtlTimeToSecondsSince1970",to_seconds},
        {T,"RtlTimeToSecondsSince1980",to_seconds},{T,"RtlSecondsSince1970ToTime",from_seconds},
        {T,"RtlSecondsSince1980ToTime",from_seconds},{T,"RtlSystemTimeToLocalTime",zone_time},
        {T,"RtlLocalTimeToSystemTime",zone_time},{T,"RtlQueryTimeZoneInformation",zone_information},
        {T,"RtlQueryDynamicTimeZoneInformation",zone_information},{T,"NtQueryPerformanceCounter",performance_counter},
        {T,"RtlGetSystemTimePrecise",precise_time},

        {T,"RtlInitializeBitMap",bitmap_create},{T,"RtlSetAllBits",bitmap_all},{T,"RtlClearAllBits",bitmap_all},
        {T,"RtlSetBits",bitmap_change},{T,"RtlClearBits",bitmap_change},{T,"RtlSetBit",bitmap_change},
        {T,"RtlClearBit",bitmap_change},{T,"RtlTestBit",bitmap_test},{T,"RtlAreBitsSet",bitmap_are},
        {T,"RtlAreBitsClear",bitmap_are},{T,"RtlFindSetBits",bitmap_find},{T,"RtlFindClearBits",bitmap_find},
        {T,"RtlFindSetBitsAndClear",bitmap_find},{T,"RtlFindClearBitsAndSet",bitmap_find},
        {T,"RtlFindNextForwardRunSet",bitmap_run},{T,"RtlFindNextForwardRunClear",bitmap_run},
        {T,"RtlFindFirstRunSet",bitmap_run},{T,"RtlFindFirstRunClear",bitmap_run},
        {T,"RtlFindLastBackwardRunSet",bitmap_backward},{T,"RtlFindLastBackwardRunClear",bitmap_backward},
        {T,"RtlFindLongestRunSet",bitmap_longest},{T,"RtlFindLongestRunClear",bitmap_longest},
        {T,"RtlFindSetRuns",bitmap_runs},{T,"RtlFindClearRuns",bitmap_runs},{T,"RtlNumberOfSetBits",bitmap_count},
        {T,"RtlNumberOfClearBits",bitmap_count},{T,"RtlFindLeastSignificantBit",significant},
        {T,"RtlFindMostSignificantBit",significant},

        {T,"RtlIpv4AddressToStringA",ipv4_string},{T,"RtlIpv4AddressToStringW",ipv4_string},
        {T,"RtlIpv4AddressToStringExA",ipv4_string_ex},{T,"RtlIpv4AddressToStringExW",ipv4_string_ex},
        {T,"RtlIpv6AddressToStringA",ipv6_string},{T,"RtlIpv6AddressToStringW",ipv6_string},
        {T,"RtlIpv6AddressToStringExA",ipv6_string_ex},{T,"RtlIpv6AddressToStringExW",ipv6_string_ex},
        {T,"RtlIpv4StringToAddressA",string_ipv4},{T,"RtlIpv4StringToAddressW",string_ipv4},
        {T,"RtlIpv4StringToAddressExA",string_ipv4_ex},{T,"RtlIpv4StringToAddressExW",string_ipv4_ex},
        {T,"RtlIpv6StringToAddressA",string_ipv6},{T,"RtlIpv6StringToAddressW",string_ipv6},
        {T,"RtlIpv6StringToAddressExA",string_ipv6_ex},{T,"RtlIpv6StringToAddressExW",string_ipv6_ex},
        {T,"RtlEthernetAddressToStringA",ethernet_string},{T,"RtlEthernetAddressToStringW",ethernet_string},

        {T,"RtlDetermineDosPathNameType_U",dos_type},{T,"RtlIsDosDeviceName_U",device_name},
        {T,"RtlIsNameLegalDOS8Dot3",legal_name},{T,"RtlGetFullPathName_U",full_path},
        {T,"RtlDosPathNameToNtPathName_U",nt_path_bool},{T,"RtlDosPathNameToNtPathName_U_WithStatus",nt_path_status},
        {T,"RtlDosPathNameToRelativeNtPathName_U",nt_path_bool},
        {T,"RtlDosPathNameToRelativeNtPathName_U_WithStatus",nt_path_status},{T,"RtlReleaseRelativeName",nothing},
        {T,"RtlGetCurrentDirectory_U",current_directory},{T,"RtlSetCurrentDirectory_U",set_directory},
        {T,"RtlDoesFileExists_U",file_exists},

        {T,"RtlCreateEnvironment",environment_create},{T,"RtlDestroyEnvironment",environment_destroy},
        {T,"RtlSetEnvironmentVariable",environment_set},{T,"RtlQueryEnvironmentVariable",environment_query},
        {T,"RtlQueryEnvironmentVariable_U",environment_query},{T,"RtlExpandEnvironmentStrings",environment_expand},
        {T,"RtlExpandEnvironmentStrings_U",environment_expand},

        {T,"NtAddAtom",nt_atom},{T,"NtFindAtom",nt_atom},{T,"NtDeleteAtom",nt_delete_atom},
    };
    return entries;
}

} // namespace transmute::win64
