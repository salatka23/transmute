// The Rtl runtime library of ntdll that needs no kernel object: critical
// sections and their relatives, time fields, bitmaps, random numbers, IP
// address text, DOS path names, environment blocks, atoms and resources.
// Sources: the WDK and winternl.h pages on Microsoft Learn. Services that
// only rename a Win32 function forward to it.
#include "win64/runtime/nt_util.hpp"
#include "win64/runtime/time_zone.hpp"
#include "win64/runtime/vm.hpp"

#include <array>
#include <bit>
#include <charconv>
#include <chrono>
#include <cstring>
#include <unordered_map>

namespace transmute::win64 {
namespace {

using namespace nt_service;
constexpr std::string_view A = "advapi32.dll", B = "kernelbase.dll";
constexpr Dword none = 0xffffffff;

// ---- Forwarded services ------------------------------------------------

enum class Result : std::uint8_t { Same, Zero, Status }; // Status: a BOOL becomes an NTSTATUS
struct Forward {
    std::string_view name, library, target;
    Result result;
    std::uint8_t arity;
    std::optional<UserSync::Op> sync{};
};
constexpr Forward forwards[]{
    {"RtlInitializeCriticalSection", K, "InitializeCriticalSection", Result::Zero, 1},
    {"RtlInitializeCriticalSectionAndSpinCount", K, "InitializeCriticalSectionAndSpinCount", Result::Zero, 2},
    {"RtlDeleteCriticalSection", K, "DeleteCriticalSection", Result::Zero, 1},
    {"RtlEnterCriticalSection", K, "EnterCriticalSection", Result::Zero, 1},
    {"RtlLeaveCriticalSection", K, "LeaveCriticalSection", Result::Zero, 1},
    {"RtlTryEnterCriticalSection", K, "TryEnterCriticalSection", Result::Same, 1},
    {"RtlSetCriticalSectionSpinCount", K, "SetCriticalSectionSpinCount", Result::Same, 2},
    {"RtlInitializeSRWLock", K, "InitializeSRWLock", Result::Zero, 1},
    {"RtlAcquireSRWLockExclusive", K, "AcquireSRWLockExclusive", Result::Zero, 1},
    {"RtlAcquireSRWLockShared", K, "AcquireSRWLockShared", Result::Zero, 1},
    {"RtlReleaseSRWLockExclusive", K, "ReleaseSRWLockExclusive", Result::Zero, 1},
    {"RtlReleaseSRWLockShared", K, "ReleaseSRWLockShared", Result::Zero, 1},
    {"RtlTryAcquireSRWLockExclusive", K, "TryAcquireSRWLockExclusive", Result::Same, 1},
    {"RtlTryAcquireSRWLockShared", K, "TryAcquireSRWLockShared", Result::Same, 1},
    {"RtlInitializeConditionVariable", K, "InitializeConditionVariable", Result::Zero, 1},
    {"RtlWakeConditionVariable", K, "WakeConditionVariable", Result::Zero, 1},
    {"RtlWakeAllConditionVariable", K, "WakeAllConditionVariable", Result::Zero, 1},
    {"RtlRunOnceInitialize", K, "InitOnceInitialize", Result::Zero, 1},
    {"RtlWakeAddressAll", B, "WakeByAddressAll", Result::Zero, 1},
    {"RtlWakeAddressSingle", B, "WakeByAddressSingle", Result::Zero, 1},
    {"RtlEncodePointer", K, "EncodePointer", Result::Same, 1},
    {"RtlDecodePointer", K, "DecodePointer", Result::Same, 1},
    {"RtlEncodeSystemPointer", K, "EncodeSystemPointer", Result::Same, 1},
    {"RtlDecodeSystemPointer", K, "DecodeSystemPointer", Result::Same, 1},
    {"RtlGetLastWin32Error", K, "GetLastError", Result::Same, 0},
    {"RtlGetCurrentProcessorNumber", K, "GetCurrentProcessorNumber", Result::Same, 0},
    {"RtlGetCurrentProcessorNumberEx", K, "GetCurrentProcessorNumberEx", Result::Zero, 1},
    {"RtlQueryPerformanceCounter", K, "QueryPerformanceCounter", Result::Same, 1},
    {"RtlQueryPerformanceFrequency", K, "QueryPerformanceFrequency", Result::Same, 1},
    {"RtlQueryUnbiasedInterruptTime", K, "QueryUnbiasedInterruptTime", Result::Same, 1},
    {"RtlGetProductInfo", K, "GetProductInfo", Result::Same, 5},
    {"RtlLockHeap", K, "HeapLock", Result::Same, 1},
    {"RtlUnlockHeap", K, "HeapUnlock", Result::Same, 1},
    {"RtlCompactHeap", K, "HeapCompact", Result::Same, 2},
    {"RtlGetProcessHeaps", K, "GetProcessHeaps", Result::Same, 2},
    {"RtlSetHeapInformation", K, "HeapSetInformation", Result::Status, 4},
    {"RtlQueryHeapInformation", K, "HeapQueryInformation", Result::Status, 5},
    {"RtlSetSearchPathMode", K, "SetSearchPathMode", Result::Status, 1},
    {"RtlCreateSecurityDescriptor", A, "InitializeSecurityDescriptor", Result::Status, 2},
    {"RtlValidSecurityDescriptor", A, "IsValidSecurityDescriptor", Result::Same, 1},
    {"RtlLengthSecurityDescriptor", A, "GetSecurityDescriptorLength", Result::Same, 1},
    {"RtlAbsoluteToSelfRelativeSD", A, "MakeSelfRelativeSD", Result::Status, 3},
    {"RtlSelfRelativeToAbsoluteSD", A, "MakeAbsoluteSD", Result::Status, 11},
    {"RtlGetControlSecurityDescriptor", A, "GetSecurityDescriptorControl", Result::Status, 3},
    {"RtlSetControlSecurityDescriptor", A, "SetSecurityDescriptorControl", Result::Status, 3},
    {"RtlGetDaclSecurityDescriptor", A, "GetSecurityDescriptorDacl", Result::Status, 4},
    {"RtlGetSaclSecurityDescriptor", A, "GetSecurityDescriptorSacl", Result::Status, 4},
    {"RtlGetOwnerSecurityDescriptor", A, "GetSecurityDescriptorOwner", Result::Status, 3},
    {"RtlGetGroupSecurityDescriptor", A, "GetSecurityDescriptorGroup", Result::Status, 3},
    {"RtlSetDaclSecurityDescriptor", A, "SetSecurityDescriptorDacl", Result::Status, 4},
    {"RtlSetSaclSecurityDescriptor", A, "SetSecurityDescriptorSacl", Result::Status, 4},
    {"RtlSetOwnerSecurityDescriptor", A, "SetSecurityDescriptorOwner", Result::Status, 3},
    {"RtlSetGroupSecurityDescriptor", A, "SetSecurityDescriptorGroup", Result::Status, 3},
    {"RtlCreateAcl", A, "InitializeAcl", Result::Status, 3},
    {"RtlValidAcl", A, "IsValidAcl", Result::Same, 1},
    {"RtlAddAce", A, "AddAce", Result::Status, 5},
    {"RtlDeleteAce", A, "DeleteAce", Result::Status, 2},
    {"RtlGetAce", A, "GetAce", Result::Status, 3},
    {"RtlFirstFreeAce", A, "FindFirstFreeAce", Result::Same, 2},
    {"RtlAddAccessAllowedAce", A, "AddAccessAllowedAce", Result::Status, 4},
    {"RtlAddAccessAllowedAceEx", A, "AddAccessAllowedAceEx", Result::Status, 5},
    {"RtlAddAccessDeniedAce", A, "AddAccessDeniedAce", Result::Status, 4},
    {"RtlAddAccessDeniedAceEx", A, "AddAccessDeniedAceEx", Result::Status, 5},
    {"RtlAddAuditAccessAce", A, "AddAuditAccessAce", Result::Status, 6},
    {"RtlAddMandatoryAce", A, "AddMandatoryAce", Result::Status, 5},
    {"RtlQueryInformationAcl", A, "GetAclInformation", Result::Status, 4},
    {"RtlSetInformationAcl", A, "SetAclInformation", Result::Status, 4},
    {"RtlMapGenericMask", A, "MapGenericMask", Result::Zero, 2},
    {"RtlImpersonateSelf", A, "ImpersonateSelf", Result::Status, 1},
};

const Forward& forward_of(std::string_view name) {
    static const auto map = [] {
        std::unordered_map<std::string_view, Forward> result;
        result.reserve(128);
        for (auto f : forwards) {
            f.sync = UserSync::find(f.target);
            result.emplace(f.name, f);
        }
        return result;
    }();
    return map.at(name);
}

Va invoke_with_arity(Context& x, const Forward& f) {
    switch (f.arity) {
    case 0: return CoreOps::invoke(x, f.library, f.target, {});
    case 1: return CoreOps::invoke(x, f.library, f.target, {x.arg(0)});
    case 2: return CoreOps::invoke(x, f.library, f.target, {x.arg(0), x.arg(1)});
    case 3: return CoreOps::invoke(x, f.library, f.target, {x.arg(0), x.arg(1), x.arg(2)});
    case 4: return CoreOps::invoke(x, f.library, f.target, {x.arg(0), x.arg(1), x.arg(2), x.arg(3)});
    case 5: return CoreOps::invoke(x, f.library, f.target, {x.arg(0), x.arg(1), x.arg(2), x.arg(3), x.arg(4)});
    case 6: return CoreOps::invoke(x, f.library, f.target, {x.arg(0), x.arg(1), x.arg(2), x.arg(3), x.arg(4), x.arg(5)});
    default:
        return CoreOps::invoke(x, f.library, f.target, {x.arg(0), x.arg(1), x.arg(2), x.arg(3), x.arg(4), x.arg(5),
                                                        x.arg(6), x.arg(7), x.arg(8), x.arg(9), x.arg(10)});
    }
}

// ---- Time ----------------------------------------------------------------

constexpr std::int64_t second = 10000000, day = 86400 * second;
constexpr std::int64_t seconds_to_1970 = 11644473600ll, seconds_to_1980 = 11960006400ll;

// Days since 1601-01-01, a Monday, and back, in the proleptic Gregorian
// calendar. March-based years put the leap day last.
std::int64_t days_from_civil(std::int64_t y, unsigned m, unsigned d) {
    y -= m <= 2;
    const auto era = y / 400;
    const auto yoe = y - era * 400;
    const auto doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    return era * 146097 + yoe * 365 + yoe / 4 - yoe / 100 + doy - 584694;
}
std::array<int, 3> civil_from_days(std::int64_t z) {
    z += 584694;
    const auto era = z / 146097;
    const auto doe = z - era * 146097;
    const auto yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const auto doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const auto mp = (5 * doy + 2) / 153;
    const int d = int(doy - (153 * mp + 2) / 5 + 1), m = int(mp < 10 ? mp + 3 : mp - 9);
    return {int(yoe + era * 400 + (m <= 2)), m, d};
}

// ---- Bitmaps ---------------------------------------------------------------

// RTL_BITMAP { ULONG SizeOfBitMap; PULONG Buffer; }
// Uses zero-copy direct_span in plain flat mode and a 1 KiB stack buffer
// (up to 8192 bits) before falling back to heap allocation.
struct Bitmap {
    Context& x;
    Dword size;
    Va buffer;
    const std::byte* raw{};
    std::array<Dword, 256> local{};
    std::vector<Dword> heap;

    Bitmap(Context& context, Va header, bool contents = true)
        : x(context), size(x.m.read<Dword>(header)), buffer(x.m.read<Va>(header + 8)) {
        if (!contents) return;
        const Va count = (Va(size) + 31) / 32;
        if (!count) return;
        if (const auto* p = direct_span(x.m, buffer, count * 4, fast_read)) {
            raw = p;
            return;
        }
        if (count <= local.size()) {
            x.m.read(buffer, local.data(), count * 4);
            raw = reinterpret_cast<const std::byte*>(local.data());
        } else {
            heap.resize(static_cast<std::size_t>(count));
            x.m.read(buffer, heap.data(), count * 4);
            raw = reinterpret_cast<const std::byte*>(heap.data());
        }
    }

    inline Dword word(Dword index) const {
        Dword v;
        std::memcpy(&v, raw + std::size_t{index} * 4, 4);
        return v;
    }

    bool bit(Dword i) const { return (word(i / 32) >> (i % 32)) & 1u; }

    // The first bit at or after `from` with the given value, or `size`.
    Dword next(Dword from, bool value) const {
        while (from < size) {
            const auto w = (value ? word(from / 32) : ~word(from / 32)) >> (from % 32);
            if (w) return std::min<Dword>(size, from + Dword(std::countr_zero(w)));
            from = (from / 32 + 1) * 32;
        }
        return size;
    }

    // The last bit at or before `from` with the given value, or -1.
    std::int64_t prev(std::int64_t from, bool value) const {
        while (from >= 0) {
            const auto widx = static_cast<Dword>(from / 32);
            const unsigned bit_pos = static_cast<unsigned>(from % 32);
            const Dword mask = bit_pos == 31 ? none : ((1u << (bit_pos + 1)) - 1u);
            const Dword w = (value ? word(widx) : ~word(widx)) & mask;
            if (w) return std::int64_t(widx) * 32 + (31 - std::countl_zero(w));
            from = std::int64_t(widx) * 32 - 1;
        }
        return -1;
    }

    void change(Dword start, Dword count, bool value) {
        if (!count || start >= size) return;
        const auto end = std::min<Va>(size, Va(start) + count);
        const Va first_word = start / 32;
        const Va last_word = (end - 1) / 32;
        const Va total_words = last_word - first_word + 1;
        if (auto* dst = direct_span(x.m, buffer + first_word * 4, total_words * 4, fast_read | fast_write)) {
            for (Va i = start; i < end;) {
                const auto low = Dword(i % 32), n = Dword(std::min<Va>(32 - low, end - i));
                if (low == 0 && n == 32) {
                    const Va full_words = (end - i) / 32;
                    std::memset(dst + (i / 32 - first_word) * 4, value ? 0xff : 0, full_words * 4);
                    i += full_words * 32;
                    continue;
                }
                const Dword mask = (n == 32 ? none : (1u << n) - 1) << low;
                auto* slot = dst + (i / 32 - first_word) * 4;
                Dword w;
                std::memcpy(&w, slot, 4);
                w = value ? (w | mask) : (w & ~mask);
                std::memcpy(slot, &w, 4);
                i += n;
            }
            return;
        }
        for (Va i = start; i < end;) {
            const auto low = Dword(i % 32), n = Dword(std::min<Va>(32 - low, end - i));
            const Dword mask = (n == 32 ? none : (1u << n) - 1) << low;
            auto w = x.m.read<Dword>(buffer + i / 32 * 4);
            w = value ? (w | mask) : (w & ~mask);
            x.m.write(buffer + i / 32 * 4, w);
            i += n;
        }
    }

    struct Run { Dword start, length; };
    Run run(Dword from, bool value) const {
        const auto start = next(from, value);
        return {start, start < size ? next(start, !value) - start : 0};
    }
    Dword find(Dword count, Dword hint, bool value) const {
        if (hint >= size) hint = 0;
        if (!count) return hint & ~7u;
        if (count > size) return none;
        for (const auto [from, to] : {std::pair{hint, size}, std::pair{0u, hint}})
            for (auto r = run(from, value); r.length && r.start < std::max(to, 1u); r = run(r.start + r.length, value))
                if (r.length >= count) return r.start;
        return none;
    }
};

// ---- IP address text -------------------------------------------------------

struct Parsed4 { bool ok; std::size_t end; std::array<std::uint8_t, 4> ip; };

// "a.b.c.d", or without `strict` also the inet_addr forms with one to four
// numbers in decimal, octal or hexadecimal.
Parsed4 parse_ipv4(std::u16string_view s, bool strict) {
    Parsed4 out{};
    std::array<std::uint64_t, 4> part{};
    std::size_t i = 0, n = 0;
    const auto stop = [&](std::size_t end) { out.end = end; return out; };
    for (;;) {
        unsigned base = 10;
        if (i < s.size() && s[i] == u'0') {
            const bool hex = i + 1 < s.size() && (s[i + 1] | 32) == u'x';
            const bool more = i + 1 < s.size() && s[i + 1] >= u'0' && s[i + 1] <= u'9';
            if (strict && hex) return stop(i + 2);
            if (strict && more) return stop(i + 1);
            if (hex) { base = 16; i += 2; }
            else if (more) { base = 8; ++i; }
        }
        const auto first = i;
        std::uint64_t value = 0;
        for (; i < s.size(); ++i) {
            const auto c = s[i];
            unsigned digit = 99;
            if (c >= u'0' && c <= u'9') digit = c - u'0';
            else if ((c | 32) >= u'a' && (c | 32) <= u'f') digit = (c | 32) - u'a' + 10;
            if (digit >= base) break;
            if (value * base + digit > 0xffffffff && strict) return stop(i);
            value = value * base + digit;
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
    for (std::size_t k = 0; k + 1 < n; ++k) if (part[k] > 255) return stop(i);
    if (part[n - 1] > (0xffffffffull >> (8 * (n - 1)))) return stop(i);
    std::uint64_t value = part[n - 1];
    for (std::size_t k = 0; k + 1 < n; ++k) value |= part[k] << (24 - 8 * k);
    for (unsigned k = 0; k < 4; ++k) out.ip[k] = std::uint8_t(value >> (24 - 8 * k));
    out.ok = true;
    out.end = i;
    return out;
}

struct Parsed6 { bool ok; std::size_t end; std::array<std::uint8_t, 16> ip; std::size_t written; };

// RFC 4291 text. `written` counts the leading bytes the caller stores, also
// for text that turns out to be bad.
Parsed6 parse_ipv6(std::u16string_view s) {
    Parsed6 out{};
    std::size_t i = 0, count = 0;
    std::ptrdiff_t gap = -1;
    const auto put = [&](unsigned word) {
        out.ip[count * 2] = std::uint8_t(word >> 8);
        out.ip[count * 2 + 1] = std::uint8_t(word);
        ++count;
    };
    const auto stop = [&] { out.end = i; out.written = count * 2; return out; };
    if (s.starts_with(u"::")) { gap = 0; i = 2; }
    else if (s.starts_with(u":")) return stop();
    while (count < 8) {
        const auto first = i;
        unsigned word = 0;
        bool decimal = true;
        for (; i < s.size() && i < first + 4; ++i) {
            const auto c = char16_t(s[i] | 32);
            if (s[i] >= u'0' && s[i] <= u'9') word = word * 16 + (s[i] - u'0');
            else if (c >= u'a' && c <= u'f') { word = word * 16 + (c - u'a' + 10); decimal = false; }
            else break;
        }
        if (i == first) {
            if (gap == std::ptrdiff_t(count)) break; // text ends after "::"
            return stop();
        }
        if (i < s.size() && s[i] == u'.' && decimal && count <= 6) {
            const auto four = parse_ipv4(s.substr(first), true);
            if (!four.ok) { i = first + four.end; return stop(); }
            put(unsigned(four.ip[0] << 8 | four.ip[1]));
            put(unsigned(four.ip[2] << 8 | four.ip[3]));
            i = first + four.end;
            break;
        }
        if (i < s.size() && ((s[i] >= u'0' && s[i] <= u'9') || ((s[i] | 32) >= u'a' && (s[i] | 32) <= u'f'))) return stop();
        put(word);
        if (count == 8 || i >= s.size() || s[i] != u':') break;
        if (i + 1 < s.size() && s[i + 1] == u':') {
            if (gap >= 0) break;
            gap = std::ptrdiff_t(count);
            i += 2;
            continue;
        }
        if (i + 1 >= s.size() && gap < 0) { ++i; return stop(); }
        if (gap >= 0 && i + 1 < s.size()) {
            const auto c = char16_t(s[i + 1] | 32);
            if (!((s[i + 1] >= u'0' && s[i + 1] <= u'9') || (c >= u'a' && c <= u'f'))) break;
        }
        ++i;
    }
    if (count < 8 && gap < 0) return stop();
    if (gap >= 0) {
        const auto tail = count * 2 - std::size_t(gap) * 2;
        std::memmove(out.ip.data() + 16 - tail, out.ip.data() + gap * 2, tail);
        std::memset(out.ip.data() + gap * 2, 0, 16 - tail - std::size_t(gap) * 2);
    }
    out.ok = true;
    out.end = i;
    out.written = 16;
    return out;
}

char* format_ipv4(char* p, const std::uint8_t* ip) {
    for (unsigned i = 0; i < 4; ++i) {
        if (i) *p++ = '.';
        p = std::to_chars(p, p + 4, ip[i]).ptr;
    }
    return p;
}

// The longest run of at least two zero words becomes "::"; IPv4-compatible,
// mapped, translated and ISATAP addresses end in dotted form.
char* format_ipv6(char* start, const std::array<std::uint8_t, 16>& ip) {
    std::array<unsigned, 8> w{};
    for (unsigned i = 0; i < 8; ++i) w[i] = unsigned(ip[2 * i] << 8 | ip[2 * i + 1]);
    const bool low = !w[0] && !w[1] && !w[2] && !w[3];
    const bool four = (low && !w[4] && ((!w[5] && w[6]) || w[5] == 0xffff)) || (low && w[4] == 0xffff && !w[5]) ||
        (w[5] == 0x5efe && !(w[4] & ~0x200u));
    const unsigned words = four ? 6 : 8;
    unsigned best = words, length = 1;
    for (unsigned i = 0; i < words;) {
        unsigned n = 0;
        while (i + n < words && !w[i + n]) ++n;
        if (n > length) { best = i; length = n; }
        i += std::max(n, 1u);
    }
    char* p = start;
    for (unsigned i = 0; i < words;) {
        if (i == best) { *p++ = ':'; *p++ = ':'; i += length; continue; }
        if (p != start && p[-1] != ':') *p++ = ':';
        p = std::to_chars(p, p + 6, w[i++], 16).ptr;
    }
    if (four) {
        if (p[-1] != ':') *p++ = ':';
        p = format_ipv4(p, ip.data() + 12);
    }
    return p;
}

void write_ascii_nt(Context& x, Va buffer, std::string_view text) {
    if (!x.wide()) {
        std::array<char, 80> local;
        if (text.size() < local.size()) {
            std::memcpy(local.data(), text.data(), text.size());
            local[text.size()] = '\0';
            x.m.write(buffer, local.data(), text.size() + 1);
            return;
        }
        std::string tmp(text);
        x.m.write(buffer, tmp.c_str(), tmp.size() + 1);
        return;
    }
    std::array<char16_t, 80> local;
    if (text.size() < local.size()) {
        for (std::size_t i = 0; i < text.size(); ++i) local[i] = static_cast<unsigned char>(text[i]);
        local[text.size()] = 0;
        x.m.write(buffer, local.data(), (text.size() + 1) * 2);
        return;
    }
    std::u16string tmp(text.size(), u'\0');
    for (std::size_t i = 0; i < text.size(); ++i) tmp[i] = static_cast<unsigned char>(text[i]);
    x.m.write(buffer, tmp.c_str(), (tmp.size() + 1) * 2);
}

std::u16string c_string(Context& x, Va address) { return service::text(x, address, x.wide()); }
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
        if (c >= u'0' && c <= u'9') digit = c - u'0';
        else if ((c | 32) >= u'a' && (c | 32) <= u'f') digit = (c | 32) - u'a' + 10;
        if (digit >= base) return std::nullopt;
        value = value * base + digit;
        if (value > 65535) return std::nullopt;
    }
    if (!value) return std::nullopt;
    return Word(value >> 8 | value << 8);
}
// (..., buffer, ULONG* characters): the size includes the terminator.
Va text_result(Context& x, std::string_view text, Va buffer, Va size) {
    const auto room = x.m.read<Dword>(size);
    x.m.write(size, Dword(text.size() + 1));
    if (room < text.size() + 1) return nt::invalid_parameter;
    write_ascii_nt(x, buffer, text);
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
        if (p.size() == 7 && p[2] == u'.' && service::same(p.substr(4), u"CON")) return 8u << 16 | 6;
        return 0;
    }
    if (type == 7) return 0;
    if (type == 2 || type == 3) start = 2;
    for (auto i = start; i < p.size(); ++i) if (slash(p[i])) start = i + 1;
    auto name = p.substr(start);
    if (const auto colon = name.find(u':'); colon != name.npos) name = name.substr(0, colon);
    if (const auto dot = name.find(u'.'); dot != name.npos) name = name.substr(0, dot);
    while (!name.empty() && name.back() == u' ') name.remove_suffix(1);
    bool device = false;
    for (const auto n : {u"CON", u"PRN", u"AUX", u"NUL", u"CONIN$", u"CONOUT$"}) device |= service::same(name, n);
    if (name.size() == 4 && name[3] >= u'1' && name[3] <= u'9')
        device |= service::same(name.substr(0, 3), u"COM") || service::same(name.substr(0, 3), u"LPT");
    return device ? Dword(start * 2) << 16 | Dword(name.size() * 2) : 0;
}

struct NtPath { std::u16string text; std::size_t file; }; // file: offset of the last part, or npos

NtPath nt_path(Context& x, std::u16string_view dos) {
    NtPath out;
    if (dos.starts_with(u"\\\\?\\")) out.text = u"\\??\\" + std::u16string(dos.substr(4));
    else if (dos.starts_with(u"\\??\\")) out.text = dos;
    else {
        std::u16string text(dos);
        if (path_type(dos) == 7) text += u'\\';
        const auto space = CoreOps::scratch(x, Va(text.size() + 1) * 2 + 65536);
        x.m.write(space.address, text.c_str(), (text.size() + 1) * 2);
        const auto full = space.address + (text.size() + 1) * 2;
        const auto length = win32(x, "GetFullPathNameW", {space.address, 32767, full, 0});
        if (length >= 32767) throw Status{0xc0000106}; // STATUS_NAME_TOO_LONG
        const auto path = x.c.wide(full, 32768);
        const auto type = path_type(path);
        const bool device = type == 6 || type == 7;
        out.text = u"\\??\\" + (device ? path.substr(4) : type == 1 ? u"UNC\\" + path.substr(2) : path);
        if (device && dos_device(dos) && path_type(dos) != 6) return out.file = out.text.npos, out;
        if (type == 1) {
            // \\server\share is a root, which has no file part.
            const auto server = path.find(u'\\', 2);
            if (server == path.npos || path.find(u'\\', server + 1) == path.npos) return out.file = out.text.npos, out;
        }
    }
    const auto last = out.text.rfind(u'\\');
    out.file = last + 1 < out.text.size() ? last + 1 : out.text.npos;
    return out;
}

// Store an allocated, counted copy of `text` in a UNICODE_STRING.
Va store_unicode(Context& x, Va target, std::u16string_view text) {
    const auto block = win32(x, "HeapAlloc", {CoreOps::invoke(x, K, "GetProcessHeap", {}), 0, text.size() * 2 + 2});
    x.m.write(block, text.data(), text.size() * 2);
    x.m.write<Word>(block + text.size() * 2, 0);
    x.m.write(target, Word(text.size() * 2));
    x.m.write(target + 2, Word(text.size() * 2 + 2));
    x.m.write(target + 8, block);
    return block;
}

// ---- Environment blocks ----------------------------------------------------

using Variables = std::vector<std::u16string>; // "name=value"

std::u16string_view variable_name(std::u16string_view entry) { return entry.substr(0, entry.find(u'=', 1)); }
Variables variables(std::u16string_view block) {
    Variables out;
    while (!block.empty() && block[0]) {
        const auto end = block.find(u'\0');
        out.emplace_back(block.substr(0, end));
        if (end == block.npos) break;
        block.remove_prefix(end + 1);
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
    for (std::size_t i = 0; i < std::min(a.size(), b.size()); ++i) {
        const int d = int(Text::change_case(a[i], true)) - int(Text::change_case(b[i], true));
        if (d) return d;
    }
    return a.size() < b.size() ? -1 : a.size() > b.size();
}
const std::u16string* lookup(const Variables& list, std::u16string_view name) {
    for (const auto& entry : list) if (service::same(variable_name(entry), name)) return &entry;
    return nullptr;
}

} // namespace

std::span<const CoreOps::Entry> CoreOps::nt_rtl() {
    static constexpr Handler forward = [](Context& x) -> Va {
        const auto& f = forward_of(x.name);
        const bool direct_ok = !active_callout && !x.r.stubs_open_.load(std::memory_order_acquire);
        // Enter the same sharded locks as the Win32 entry point without a
        // guest callback or fetching extra arguments. A hook or a pending
        // callout still requires the ordinary callback protocol.
        if (direct_ok) {
            if (f.sync) {
                if (f.result == Result::Same) return x.r.threads_.user_sync(*f.sync, x.c);
                // These NT wrappers preserve LastError, including on failure.
                const std::array args{x.arg(0), *f.sync == UserSync::Op::InitializeSectionSpin ? x.arg(1) : Va{}};
                Call request(x.m, args);
                x.r.threads_.user_sync(*f.sync, request);
                return 0;
            }
            if (x.name == "RtlGetLastWin32Error") return x.c.error();
        }
        const auto last = x.c.error();
        const auto result = invoke_with_arity(x, f);
        if (f.result == Result::Same) return result;
        const auto status = f.result == Result::Zero || Dword(result) ? 0 : status_of(x.c.error());
        x.c.error(last);
        return status;
    };

    // ---- Locks ----
    static constexpr Handler section_ex = [](Context& x) -> Va { // (section, spin, flags)
        if (x.arg32(2) & 0xf8000000 || x.arg32(1) & 0xff000000) return x.arg32(1) & 0xff000000 ? 0xc00000f0 : 0xc00000f1;
        invoke(x, K, "InitializeCriticalSectionEx", {x.arg(0), x.arg(1), x.arg(2)});
        return 0;
    };
    // RTL_CRITICAL_SECTION: LockCount 8, RecursionCount 12, OwningThread 16
    static constexpr Handler section_locked = [](Context& x) -> Va { return x.m.read<Dword>(x.arg(0) + 12) != 0; };
    static constexpr Handler section_mine = [](Context& x) -> Va {
        if (!x.m.read<Dword>(x.arg(0) + 12)) return 0;
        const auto tid = (!active_callout && !x.r.stubs_open_.load(std::memory_order_acquire))
            ? Va(x.c.thread_id())
            : invoke(x, K, "GetCurrentThreadId", {});
        return x.m.read<Va>(x.arg(0) + 16) == tid;
    };
    static constexpr Handler sleep_condition = [](Context& x) -> Va { // (condition, lock, timeout*[, flags])
        return native(x, [&]() -> Va {
            const auto wait = milliseconds(timeout_ticks(x, x.arg(2)));
            const bool section = x.name.ends_with("CS");
            const auto done = section ? invoke(x, K, "SleepConditionVariableCS", {x.arg(0), x.arg(1), wait})
                                      : invoke(x, K, "SleepConditionVariableSRW", {x.arg(0), x.arg(1), wait, x.arg(3)});
            return Dword(done) ? 0 : timed_out;
        });
    };
    static constexpr Handler wait_address = [](Context& x) -> Va { // (address, compare, size, timeout*)
        return native(x, [&]() -> Va {
            const auto size = x.arg(2);
            if (size != 1 && size != 2 && size != 4 && size != 8) return nt::invalid_parameter;
            const auto wait = milliseconds(timeout_ticks(x, x.arg(3)));
            return Dword(invoke(x, B, "WaitOnAddress", {x.arg(0), x.arg(1), size, wait})) ? 0 : timed_out;
        });
    };
    // SYNCHRONIZATION_BARRIER (32 bytes) keeps its state in the caller's
    // memory: threads per phase, threads still missing, phase number and
    // waiting threads that a deletion waits for.
    static constexpr auto barrier_fill = [](Context& x) {
        const std::array<Dword, 8> state{x.arg32(1), x.arg32(1), 0, 0, 0, 0, 0, 0};
        x.m.write(x.arg(0), state.data(), sizeof state);
    };
    static constexpr Handler barrier_create = [](Context& x) -> Va { // (barrier, threads, spins)
        if (!x.arg(0) || std::int32_t(x.arg32(1)) <= 0 || std::int32_t(x.arg32(2)) < -1) return x.fail(87);
        barrier_fill(x);
        return 1;
    };
    static constexpr Handler nt_barrier_create = [](Context& x) -> Va {
        return native(x, [&]() -> Va {
            if (!x.arg(0)) return nt::invalid_parameter;
            barrier_fill(x);
            return 0;
        });
    };
    static constexpr Handler barrier_enter = [](Context& x) -> Va { // (barrier, flags)
        const auto at = x.arg(0);
        if (!at) return 0;
        // The Win32 function opts out of safe deletion, the native one in.
        const bool counted = x.name.starts_with("Rtl") ? (x.arg32(1) & 0x10000) != 0 : !(x.arg32(1) & 4);
        Dword phase{};
        bool last{};
        {
            std::lock_guard lock(x.r.core_mutex_);
            phase = x.m.read<Dword>(at + 8);
            const auto missing = x.m.read<Dword>(at + 4) - 1;
            last = !missing;
            x.m.write(at + 4, missing ? missing : x.m.read<Dword>(at));
            if (last) x.m.write(at + 8, phase + 1);
            else if (counted) x.m.write(at + 12, x.m.read<Dword>(at + 12) + 1);
        }
        if (last) {
            invoke(x, B, "WakeByAddressAll", {at + 8});
            return 1;
        }
        const auto expected = scratch(x, 4);
        x.m.write(expected.address, phase);
        while (x.m.read<Dword>(at + 8) == phase)
            if (!Dword(invoke(x, B, "WaitOnAddress", {at + 8, expected.address, 4, none}))) break;
        if (counted) {
            {
                std::lock_guard lock(x.r.core_mutex_);
                x.m.write(at + 12, x.m.read<Dword>(at + 12) - 1);
            }
            invoke(x, B, "WakeByAddressAll", {at + 12});
        }
        return 0;
    };
    static constexpr Handler barrier_delete = [](Context& x) -> Va {
        const auto at = x.arg(0);
        if (!at) return 1;
        auto waiting = x.m.read<Dword>(at + 12);
        if (!waiting) return 1;
        const auto expected = scratch(x, 4);
        while (waiting) {
            x.m.write(expected.address, waiting);
            if (!Dword(invoke(x, B, "WaitOnAddress", {at + 12, expected.address, 4, none}))) break;
            waiting = x.m.read<Dword>(at + 12);
        }
        return 1;
    };

    // RTL_RESOURCE (0x60 bytes): a reader-writer lock whose owner may take
    // it again. ActiveCount is at 68 (-n: held exclusively n times) and the
    // owner's thread identifier at 72.
    static constexpr Handler resource_create = [](Context& x) -> Va {
        const std::array<std::uint8_t, 0x60> zero{};
        x.m.write(x.arg(0), zero.data(), zero.size());
        return 0;
    };
    static constexpr Handler resource_acquire = [](Context& x) -> Va {
        const auto at = x.arg(0);
        const bool wait = (x.arg32(1) & 0xff) != 0, exclusive = x.name.ends_with("Exclusive");
        const auto self = (!active_callout && !x.r.stubs_open_.load(std::memory_order_acquire))
            ? Va(x.c.thread_id())
            : invoke(x, K, "GetCurrentThreadId", {});
        std::optional<Runtime::ScratchMapping> expected;
        for (;;) {
            std::int32_t active{};
            {
                std::lock_guard lock(x.r.core_mutex_);
                active = x.m.read<std::int32_t>(at + 68);
                const bool mine = active < 0 && x.m.read<Va>(at + 72) == self;
                if (!active || mine || (active > 0 && !exclusive)) {
                    x.m.write<std::int32_t>(at + 68, mine || (exclusive && !active) ? active - 1 : active + 1);
                    if (exclusive) x.m.write<Va>(at + 72, self);
                    return 1;
                }
            }
            if (!wait) return 0;
            if (!expected) expected.emplace(scratch(x, 4));
            x.m.write(expected->address, active);
            if (!Dword(invoke(x, B, "WaitOnAddress", {at + 68, expected->address, 4, none}))) return 0;
        }
    };
    static constexpr Handler resource_release = [](Context& x) -> Va {
        const auto at = x.arg(0);
        {
            std::lock_guard lock(x.r.core_mutex_);
            auto active = x.m.read<std::int32_t>(at + 68);
            if (!active) return 0;
            active += active < 0 ? 1 : -1;
            x.m.write(at + 68, active);
            if (!active) x.m.write<Va>(at + 72, 0);
        }
        invoke(x, B, "WakeByAddressAll", {at + 68});
        return 0;
    };
    static constexpr Handler nothing = [](Context&) -> Va { return 0; };

    // ---- Memory and arithmetic ----
    static constexpr Handler fill = [](Context& x) -> Va { // (address, length, value)
        const auto word = x.name == "RtlFillMemoryUlong";
        const Dword value = x.name == "RtlZeroMemory" ? 0 : word ? x.arg32(2) : (x.arg32(2) & 0xff) * 0x01010101u;
        const auto length = word ? (x.arg(1) & ~Va{3}) : x.arg(1);
        const auto address = x.arg(0);
        if (!length) return address;
        if (auto* p = direct_span(x.m, address, length, fast_write)) {
            if (!word) {
                std::memset(p, static_cast<unsigned char>(value), length);
            } else {
                const auto count = length / 4;
                for (Va i = 0; i < count; ++i) std::memcpy(p + i * 4, &value, 4);
            }
            return address;
        }
        std::array<Dword, 1024> page;
        std::fill_n(page.begin(), std::min<Va>(page.size(), length / 4 + (length % 4 != 0)), value);
        for (Va done = 0; done < length;) {
            const auto n = std::min<Va>(sizeof page, length - done);
            x.m.write(address + done, page.data(), n);
            done += n;
        }
        return address;
    };
    static constexpr Handler move = [](Context& x) -> Va {
        const auto dst = x.arg(0), src = x.arg(1), size = x.arg(2);
        if (!size) return dst;
        if (const auto* in = direct_span(x.m, src, size, fast_read)) {
            if (auto* out = direct_span(x.m, dst, size, fast_write)) {
                std::memmove(out, in, size);
                return dst;
            }
        }
        // Preserve the full read before the checked write, even on overlap.
        std::array<std::byte, page_size> local;
        std::vector<std::byte> large;
        if (size > local.size()) large.resize(size);
        auto* bytes = large.empty() ? local.data() : large.data();
        x.m.read(src, bytes, size);
        x.m.write(dst, bytes, size);
        return dst;
    };
    // Lehmer's generator with the published multiplier and increment.
    static constexpr auto lehmer = [](Dword seed) { return Dword((Va(seed) * 0x7fffffed + 0x7fffffc3) % 0x7fffffff); };
    static constexpr Handler uniform = [](Context& x) -> Va {
        const auto value = lehmer(x.m.read<Dword>(x.arg(0)));
        x.m.write(x.arg(0), value);
        return value;
    };
    // Shuffles the uniform sequence through a table (Algorithm M).
    static constexpr Handler random = [](Context& x) -> Va {
        struct Table { std::array<Dword, 128> value; };
        std::lock_guard lock(x.r.core_mutex_);
        Table* table_ptr{};
        if (const auto it = x.r.core_state_.find(std::string_view("ntdll.random")); it != x.r.core_state_.end()) {
            table_ptr = static_cast<Table*>(it->second.get());
        } else {
            auto table = std::make_shared<Table>();
            Dword seed = 0x4d595df4;
            for (auto& v : table->value) v = seed = lehmer(seed);
            table_ptr = table.get();
            x.r.core_state_.emplace("ntdll.random", std::move(table));
        }
        auto& table = table_ptr->value;
        const auto first = lehmer(x.m.read<Dword>(x.arg(0)));
        const auto next = lehmer(first);
        x.m.write(x.arg(0), next);
        return std::exchange(table[next & 127], first);
    };
    static constexpr Handler all_access = [](Context& x) -> Va { return !(x.arg32(1) & ~x.arg32(0)); };
    static constexpr Handler any_access = [](Context& x) -> Va { return (x.arg32(1) & x.arg32(0)) != 0; };
    static constexpr Handler condition_mask = [](Context& x) -> Va { // (mask, type bits, condition)
        auto mask = x.arg(0);
        // Three bits per version field, in the order of the type bits.
        for (unsigned bit = 0; bit < 8; ++bit)
            if (x.arg32(1) >> bit & 1) { mask |= Va(x.arg32(2) & 7) << (3 * bit); break; }
        return mask;
    };
    static constexpr Handler error_mode = [](Context& x) -> Va {
        if (x.name == "RtlGetThreadErrorMode") {
            const auto mode = Dword(invoke(x, K, "GetThreadErrorMode", {}));
            return (mode & 1 ? 0x10 : 0) | (mode & 2 ? 0x20 : 0) | (mode & 0x8000 ? 0x40 : 0);
        }
        const auto mode = x.arg32(0);
        if (mode & ~0x70u) return invalid_parameter_1;
        const auto space = scratch(x, 4);
        invoke(x, K, "SetThreadErrorMode", {Va((mode & 0x10 ? 1 : 0) | (mode & 0x20 ? 2 : 0) | (mode & 0x40 ? 0x8000 : 0)),
                                            space.address});
        const auto old = x.m.read<Dword>(space.address);
        put<Dword>(x, x.arg(1), (old & 1 ? 0x10 : 0) | (old & 2 ? 0x20 : 0) | (old & 0x8000 ? 0x40 : 0));
        return 0;
    };
    static constexpr Handler set_error = [](Context& x) -> Va { x.c.error(x.arg32(0)); return 0; };
    static constexpr Handler set_status = [](Context& x) -> Va {
        const auto error = invoke(x, T, "RtlNtStatusToDosError", {x.arg(0)});
        x.c.error(Dword(error));
        return error;
    };
    static constexpr Handler status_error = [](Context& x) -> Va { return invoke(x, T, "RtlNtStatusToDosError", {x.arg(0)}); };
    static constexpr Handler heap_create = [](Context& x) -> Va { // (flags, base, reserve, commit, lock, parameters)
        if (x.arg(1) || x.arg(4)) return 0; // no heaps in caller memory
        return invoke(x, K, "HeapCreate", {x.arg32(0), x.arg(3), x.arg(2)});
    };
    static constexpr Handler heap_destroy = [](Context& x) -> Va {
        return Dword(invoke(x, K, "HeapDestroy", {x.arg(0)})) ? 0 : x.arg(0);
    };
    static constexpr Handler verify_version = [](Context& x) -> Va {
        const auto last = x.c.error();
        const auto result = invoke(x, K, "VerifyVersionInfoW", {x.arg(0), x.arg32(1), x.arg(2)});
        const auto error = x.c.error();
        x.c.error(last);
        return Dword(result) ? 0 : error == 1150 ? 0xc0000059 : nt::invalid_parameter; // STATUS_REVISION_MISMATCH
    };
    static constexpr Handler product_type = [](Context& x) -> Va { x.m.write<Dword>(x.arg(0), 1); return 1; };

    // ---- Time ----
    static constexpr Handler time_fields = [](Context& x) -> Va { // (LARGE_INTEGER*, TIME_FIELDS*)
        const auto time = x.m.read<std::int64_t>(x.arg(0));
        const auto days = time / day;
        const auto rest = time % day;
        std::array<Word, 8> f{};
        if (x.name == "RtlTimeToElapsedTimeFields") f[2] = Word(days);
        else {
            const auto date = civil_from_days(days);
            f[0] = Word(date[0]); f[1] = Word(date[1]); f[2] = Word(date[2]); f[7] = Word((days + 1) % 7);
        }
        f[3] = Word(rest / (3600 * second)); f[4] = Word(rest / (60 * second) % 60); f[5] = Word(rest / second % 60);
        f[6] = Word(rest / 10000 % 1000);
        x.m.write(x.arg(1), f.data(), sizeof f);
        return 0;
    };
    static constexpr Handler fields_time = [](Context& x) -> Va { // (TIME_FIELDS*, LARGE_INTEGER*)
        std::array<std::int16_t, 8> f;
        x.m.read(x.arg(0), f.data(), sizeof f);
        if (f[0] < 1601 || f[1] < 1 || f[1] > 12 || f[2] < 1 || f[3] < 0 || f[3] > 23 || f[4] < 0 || f[4] > 59 ||
            f[5] < 0 || f[5] > 59 || f[6] < 0 || f[6] > 999) return 0;
        const auto start = days_from_civil(f[0], unsigned(f[1]), 1);
        const auto end = f[1] == 12 ? days_from_civil(f[0] + 1, 1, 1) : days_from_civil(f[0], unsigned(f[1]) + 1, 1);
        if (f[2] > end - start) return 0;
        x.m.write<std::int64_t>(x.arg(1), (start + f[2] - 1) * day + ((f[3] * 60 + f[4]) * 60 + f[5]) * second + f[6] * 10000ll);
        return 1;
    };
    static constexpr Handler to_seconds = [](Context& x) -> Va { // (LARGE_INTEGER*, ULONG*)
        const auto base = x.name.ends_with("1970") ? seconds_to_1970 : seconds_to_1980;
        const auto value = x.m.read<std::int64_t>(x.arg(0)) / second - base;
        if (value < 0 || value > 0xffffffffll) return 0;
        x.m.write(x.arg(1), Dword(value));
        return 1;
    };
    static constexpr Handler from_seconds = [](Context& x) -> Va { // (ULONG, LARGE_INTEGER*)
        const auto base = x.name == "RtlSecondsSince1970ToTime" ? seconds_to_1970 : seconds_to_1980;
        x.m.write<std::int64_t>(x.arg(1), (base + x.arg32(0)) * second);
        return 0;
    };
    static constexpr Handler zone_time = [](Context& x) -> Va { // (from*, to*)
        return native(x, [&]() -> Va {
            const bool local = x.name == "RtlSystemTimeToLocalTime";
            if (!active_callout && !x.r.stubs_open_.load(std::memory_order_acquire)) {
                const auto now = file_time_now();
                const auto bias = -std::int64_t(zone_bias(TimeZone::local().current(), now, false).minutes) * 60ll * second;
                const auto time = x.m.read<std::int64_t>(x.arg(0));
                x.m.write<std::int64_t>(x.arg(1), local ? time + bias : time - bias);
                return 0;
            }
            const auto space = scratch(x, 48);
            // The bias in force now, as both functions document.
            win32(x, "GetSystemTimeAsFileTime", {space.address}, ~Va{0});
            win32(x, "FileTimeToLocalFileTime", {space.address, space.address + 8});
            const auto bias = x.m.read<std::int64_t>(space.address + 8) - x.m.read<std::int64_t>(space.address);
            const auto time = x.m.read<std::int64_t>(x.arg(0));
            x.m.write<std::int64_t>(x.arg(1), local ? time + bias : time - bias);
            return 0;
        });
    };
    static constexpr Handler zone_information = [](Context& x) -> Va {
        return native(x, [&]() -> Va {
            const auto name = x.name == "RtlQueryTimeZoneInformation" ? "GetTimeZoneInformation" : "GetDynamicTimeZoneInformation";
            win32(x, name, {x.arg(0)}, none);
            return 0;
        });
    };
    static constexpr Handler performance_counter = [](Context& x) -> Va { // (counter*, frequency*)
        return native(x, [&]() -> Va {
            if (!x.arg(0)) return nt::access_violation;
            if ((x.arg(0) | x.arg(1)) & 7) return misaligned;
            win32(x, "QueryPerformanceCounter", {x.arg(0)});
            if (x.arg(1)) win32(x, "QueryPerformanceFrequency", {x.arg(1)});
            return 0;
        });
    };
    static constexpr Handler precise_time = [](Context& x) -> Va {
        if (!active_callout && !x.r.stubs_open_.load(std::memory_order_acquire)) {
            using namespace std::chrono;
            const auto ticks = duration_cast<duration<Va, std::ratio<1, 10000000>>>(
                system_clock::now().time_since_epoch()).count();
            return 116444736000000000ull + ticks;
        }
        const auto space = scratch(x, 8);
        invoke(x, K, "GetSystemTimePreciseAsFileTime", {space.address});
        return x.m.read<Va>(space.address);
    };

    // ---- Bitmaps ----
    static constexpr Handler bitmap_create = [](Context& x) -> Va { // (header, buffer, size)
        x.m.write(x.arg(0), x.arg32(2));
        x.m.write(x.arg(0) + 8, x.arg(1));
        return 0;
    };
    static constexpr Handler bitmap_all = [](Context& x) -> Va {
        const Bitmap b(x, x.arg(0), false);
        const auto count = (Va(b.size) + 31) / 32;
        if (!count) return 0;
        const bool set = x.name == "RtlSetAllBits";
        if (auto* out = direct_span(x.m, b.buffer, count * 4, fast_write)) {
            std::memset(out, set ? 0xff : 0, count * 4);
        } else {
            std::array<Dword, 1024> chunk;
            const auto fill_n = std::min<Va>(chunk.size(), count);
            std::fill_n(chunk.begin(), fill_n, set ? none : 0);
            for (Va done = 0; done < count;) {
                const auto n = std::min<Va>(chunk.size(), count - done);
                x.m.write(b.buffer + done * 4, chunk.data(), n * 4);
                done += n;
            }
        }
        return 0;
    };
    static constexpr Handler bitmap_change = [](Context& x) -> Va { // (header, start, count) or (header, bit)
        Bitmap b(x, x.arg(0), false);
        b.change(x.arg32(1), x.name.ends_with("Bits") ? x.arg32(2) : 1, x.name.starts_with("RtlSet"));
        return 0;
    };
    static constexpr Handler bitmap_test = [](Context& x) -> Va {
        const Bitmap b(x, x.arg(0), false);
        const auto i = x.arg32(1);
        return x.m.read<Dword>(b.buffer + i / 32 * 4) >> (i % 32) & 1;
    };
    static constexpr Handler bitmap_are = [](Context& x) -> Va { // (header, start, count)
        const Bitmap b(x, x.arg(0));
        const auto start = x.arg32(1), count = x.arg32(2);
        if (!count || start >= b.size || count > b.size - start) return 0;
        return b.next(start, x.name == "RtlAreBitsClear") >= start + count;
    };
    static constexpr Handler bitmap_find = [](Context& x) -> Va { // (header, count, hint)
        Bitmap b(x, x.arg(0));
        const bool set = x.name.starts_with("RtlFindSet");
        const auto at = b.find(x.arg32(1), x.arg32(2), set);
        if (at != none && x.name.find("And") != x.name.npos) b.change(at, x.arg32(1), !set);
        return at;
    };
    static constexpr Handler bitmap_run = [](Context& x) -> Va { // (header[, from], start*)
        const Bitmap b(x, x.arg(0));
        const bool set = x.name.ends_with("Set"), forward_run = x.name.find("Forward") != x.name.npos;
        const auto from = forward_run ? x.arg32(1) : 0;
        const auto out = x.arg(forward_run ? 2 : 1);
        const auto r = b.run(from, set);
        x.m.write(out, r.length ? r.start : forward_run ? from : 0);
        return r.length;
    };
    static constexpr Handler bitmap_backward = [](Context& x) -> Va { // (header, from, start*)
        const Bitmap b(x, x.arg(0));
        const bool set = x.name.ends_with("Set");
        if (!b.size) { x.m.write(x.arg(2), x.arg32(1)); return 0; }
        const auto start_from = std::int64_t(std::min(x.arg32(1), b.size - 1));
        const auto end = b.prev(start_from, set);
        if (end < 0) { x.m.write(x.arg(2), x.arg32(1)); return 0; }
        const auto before = b.prev(end - 1, !set);
        const auto begin = before + 1;
        x.m.write(x.arg(2), Dword(begin));
        return Va(end - begin + 1);
    };
    static constexpr Handler bitmap_longest = [](Context& x) -> Va { // (header, start*)
        const Bitmap b(x, x.arg(0));
        const bool set = x.name.ends_with("Set");
        Bitmap::Run best{0, 0};
        for (auto r = b.run(0, set); r.length; r = b.run(r.start + r.length, set)) if (r.length > best.length) best = r;
        x.m.write(x.arg(1), best.start);
        return best.length;
    };
    static constexpr Handler bitmap_runs = [](Context& x) -> Va { // (header, runs, count, longest)
        const Bitmap b(x, x.arg(0));
        const bool set = x.name == "RtlFindSetRuns";
        const Dword limit = x.arg32(2);
        const bool want_longest = (x.arg32(3) & 0xff) != 0;
        if (!want_longest && limit <= 64) {
            std::array<Bitmap::Run, 64> local;
            std::size_t n = 0;
            for (auto r = b.run(0, set); r.length && n < limit; r = b.run(r.start + r.length, set))
                local[n++] = r;
            std::stable_sort(local.begin(), local.begin() + static_cast<std::ptrdiff_t>(n),
                             [](const Bitmap::Run& a, const Bitmap::Run& b_run) { return a.length > b_run.length; });
            if (n) x.m.write(x.arg(1), local.data(), n * 8);
            return n;
        }
        std::vector<Bitmap::Run> runs;
        for (auto r = b.run(0, set); r.length; r = b.run(r.start + r.length, set)) {
            if (!want_longest && runs.size() == limit) break;
            runs.push_back(r);
        }
        std::ranges::stable_sort(runs, std::ranges::greater{}, &Bitmap::Run::length);
        if (runs.size() > limit) runs.resize(limit);
        if (!runs.empty()) x.m.write(x.arg(1), runs.data(), runs.size() * 8);
        return runs.size();
    };
    static constexpr Handler bitmap_count = [](Context& x) -> Va {
        const Bitmap b(x, x.arg(0));
        Dword set = 0;
        for (Dword i = 0; i < b.size; i += 32) {
            const auto n = b.size - i;
            set += Dword(std::popcount(b.word(i / 32) & (n >= 32 ? none : (1u << n) - 1)));
        }
        return x.name == "RtlNumberOfSetBits" ? set : b.size - set;
    };
    static constexpr Handler significant = [](Context& x) -> Va {
        if (!x.arg(0)) return Va(0xff);
        return Va(x.name == "RtlFindLeastSignificantBit" ? std::countr_zero(x.arg(0)) : 63 - std::countl_zero(x.arg(0)));
    };

    // ---- IP addresses ----
    static constexpr Handler ipv4_string = [](Context& x) -> Va { // (address, buffer): the end of the text
        std::array<std::uint8_t, 4> ip;
        x.m.read(x.arg(0), ip.data(), 4);
        if (!x.arg(1)) return ~Va{0};
        char buf[20];
        const auto len = static_cast<std::size_t>(format_ipv4(buf, ip.data()) - buf);
        write_ascii_nt(x, x.arg(1), {buf, len});
        return x.arg(1) + len * character(x);
    };
    static constexpr Handler ipv4_string_ex = [](Context& x) -> Va { // (address, port, buffer, size*)
        if (!x.arg(0) || !x.arg(2) || !x.arg(3)) return nt::invalid_parameter;
        std::array<std::uint8_t, 4> ip;
        x.m.read(x.arg(0), ip.data(), 4);
        char buf[32];
        char* p = format_ipv4(buf, ip.data());
        if (const auto port = Word(x.arg(1))) {
            *p++ = ':';
            p = std::to_chars(p, p + 8, unsigned(__builtin_bswap16(port))).ptr;
        }
        return text_result(x, {buf, static_cast<std::size_t>(p - buf)}, x.arg(2), x.arg(3));
    };
    static constexpr Handler ipv6_string = [](Context& x) -> Va {
        std::array<std::uint8_t, 16> ip;
        x.m.read(x.arg(0), ip.data(), 16);
        if (!x.arg(1)) return ~Va{0};
        char buf[52];
        const auto len = static_cast<std::size_t>(format_ipv6(buf, ip) - buf);
        write_ascii_nt(x, x.arg(1), {buf, len});
        // The last character of the 46 the buffer must have ends the text.
        if (x.wide()) x.m.write<Word>(x.arg(1) + 90, 0);
        else x.m.write<std::uint8_t>(x.arg(1) + 45, 0);
        return x.arg(1) + len * character(x);
    };
    static constexpr Handler ipv6_string_ex = [](Context& x) -> Va { // (address, scope, port, buffer, size*)
        if (!x.arg(0) || !x.arg(3) || !x.arg(4)) return nt::invalid_parameter;
        std::array<std::uint8_t, 16> ip;
        x.m.read(x.arg(0), ip.data(), 16);
        char buf[80];
        char* p = buf;
        const auto port = Word(x.arg(2));
        if (port) *p++ = '[';
        p = format_ipv6(p, ip);
        if (const auto scope = x.arg32(1)) {
            *p++ = '%';
            p = std::to_chars(p, p + 12, scope).ptr;
        }
        if (port) {
            *p++ = ']';
            *p++ = ':';
            p = std::to_chars(p, p + 8, unsigned(__builtin_bswap16(port))).ptr;
        }
        return text_result(x, {buf, static_cast<std::size_t>(p - buf)}, x.arg(3), x.arg(4));
    };
    static constexpr Handler string_ipv4 = [](Context& x) -> Va { // (string, strict, terminator*, address*)
        const auto parsed = parse_ipv4(c_string(x, x.arg(0)), (x.arg32(1) & 0xff) != 0);
        x.m.write(x.arg(2), x.arg(0) + parsed.end * character(x));
        if (!parsed.ok) return nt::invalid_parameter;
        x.m.write(x.arg(3), parsed.ip.data(), 4);
        return 0;
    };
    static constexpr Handler string_ipv4_ex = [](Context& x) -> Va { // (string, strict, address*, port*)
        if (!x.arg(0) || !x.arg(2) || !x.arg(3)) return nt::invalid_parameter;
        const auto text = c_string(x, x.arg(0));
        const auto parsed = parse_ipv4(text, (x.arg32(1) & 0xff) != 0);
        if (!parsed.ok) return nt::invalid_parameter;
        x.m.write(x.arg(2), parsed.ip.data(), 4);
        Word port = 0;
        if (parsed.end < text.size()) {
            if (text[parsed.end] != u':') return nt::invalid_parameter;
            const auto value = parse_port(std::u16string_view(text).substr(parsed.end + 1));
            if (!value) return nt::invalid_parameter;
            port = *value;
        }
        x.m.write(x.arg(3), port);
        return 0;
    };
    static constexpr Handler string_ipv6 = [](Context& x) -> Va { // (string, terminator*, address*)
        const auto parsed = parse_ipv6(c_string(x, x.arg(0)));
        if (parsed.written) x.m.write(x.arg(2), parsed.ip.data(), parsed.written);
        x.m.write(x.arg(1), x.arg(0) + parsed.end * character(x));
        return parsed.ok ? 0 : nt::invalid_parameter;
    };
    static constexpr Handler string_ipv6_ex = [](Context& x) -> Va { // (string, address*, scope*, port*)
        if (!x.arg(0) || !x.arg(1) || !x.arg(2) || !x.arg(3)) return nt::invalid_parameter;
        const auto whole = c_string(x, x.arg(0));
        std::u16string_view text = whole;
        const bool bracket = text.starts_with(u"[");
        if (bracket) text.remove_prefix(1);
        const auto parsed = parse_ipv6(text);
        if (parsed.written) x.m.write(x.arg(1), parsed.ip.data(), parsed.written);
        if (!parsed.ok) return nt::invalid_parameter;
        text.remove_prefix(parsed.end);
        std::uint64_t scope = 0;
        Word port = 0;
        if (text.starts_with(u"%")) {
            text.remove_prefix(1);
            if (text.empty() || text[0] < u'0' || text[0] > u'9') return nt::invalid_parameter;
            for (; !text.empty() && text[0] >= u'0' && text[0] <= u'9'; text.remove_prefix(1)) {
                scope = scope * 10 + (text[0] - u'0');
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
        x.m.write(x.arg(2), Dword(scope));
        x.m.write(x.arg(3), port);
        return 0;
    };
    static constexpr Handler ethernet_string = [](Context& x) -> Va { // (address, buffer)
        static constexpr char hex[] = "0123456789ABCDEF";
        std::array<std::uint8_t, 6> mac;
        x.m.read(x.arg(0), mac.data(), 6);
        char text[17];
        for (unsigned i = 0; i < 6; ++i) {
            text[i * 3] = hex[mac[i] >> 4];
            text[i * 3 + 1] = hex[mac[i] & 15];
            if (i < 5) text[i * 3 + 2] = '-';
        }
        write_ascii_nt(x, x.arg(1), {text, 17});
        return x.arg(1) + 17 * character(x);
    };

    // ---- Paths ----
    static constexpr Handler dos_type = [](Context& x) -> Va { return path_type(x.c.wide(x.arg(0), 1u << 16)); };
    static constexpr Handler device_name = [](Context& x) -> Va { return dos_device(x.c.wide(x.arg(0), 1u << 16)); };
    // At most eight characters, and at most three after the only period.
    static constexpr Handler legal_name = [](Context& x) -> Va { // (name, OEM_STRING*, spaces*)
        const auto name = unicode(x, x.arg(0));
        if (name.empty() || name.size() > 12) return 0;
        std::u16string upper;
        bool spaces = false;
        for (const auto c : name) upper += Text::change_case(c, true);
        const auto oem = service::narrow(upper);
        if (name != u"." && name != u"..") {
            const auto dot = name.find(u'.');
            const auto base = name.substr(0, dot);
            if (base.empty() || base.size() > 8 || base.back() == u' ') return 0;
            if (dot != name.npos) {
                const auto extension = name.substr(dot + 1);
                if (extension.empty() || extension.size() > 3 || extension.find(u'.') != extension.npos ||
                    extension.back() == u' ') return 0;
            }
            for (const auto c : name) {
                if (c < 32 || std::u16string_view(u"\"*+,/:;<=>?[\\]|").find(c) != std::u16string_view::npos) return 0;
                spaces |= c == u' ';
            }
        }
        if (x.arg(1)) {
            if (x.m.read<Word>(x.arg(1) + 2) < oem.size()) return 0;
            x.m.write(x.arg(1), Word(oem.size()));
            x.m.write(x.m.read<Va>(x.arg(1) + 8), oem.data(), oem.size());
        }
        put<std::uint8_t>(x, x.arg(2), spaces);
        return 1;
    };
    static constexpr Handler full_path = [](Context& x) -> Va { // (name, bytes, buffer, file part*)
        if (!x.arg(0) || !x.m.read<Word>(x.arg(0))) return 0;
        const auto name = x.c.wide(x.arg(0), 1u << 16);
        if (name.find_first_not_of(u' ') == name.npos) return 0;
        const auto length = Dword(invoke(x, K, "GetFullPathNameW", {x.arg(0), x.arg32(1) / 2, x.arg(2), x.arg(3)}));
        return Va(length) * 2;
    };
    static constexpr auto to_nt_path = [](Context& x) -> Va { // (dos, UNICODE_STRING*, file part**, relative*)
        if (x.arg(3)) { // RTL_RELATIVE_NAME_U: nothing is relative to a handle
            const std::array<std::uint8_t, 32> zero{};
            x.m.write(x.arg(3), zero.data(), x.name.find("Relative") != x.name.npos ? 32 : 24);
        }
        if (!x.arg(0)) return nt::name_invalid;
        const auto dos = x.c.wide(x.arg(0), 1u << 16);
        if (dos.empty()) return nt::name_invalid;
        const auto path = nt_path(x, dos);
        if (path.text.size() > 32766) return 0xc0000106;
        const auto block = store_unicode(x, x.arg(1), path.text);
        put<Va>(x, x.arg(2), path.file == path.text.npos ? 0 : block + path.file * 2);
        return 0;
    };
    static constexpr Handler nt_path_status = [](Context& x) -> Va { return native(x, [&] { return to_nt_path(x); }); };
    static constexpr Handler nt_path_bool = [](Context& x) -> Va { return !native(x, [&] { return to_nt_path(x); }); };
    static constexpr Handler current_directory = [](Context& x) -> Va { // (bytes, buffer): bytes
        return Va(Dword(invoke(x, K, "GetCurrentDirectoryW", {x.arg32(0) / 2, x.arg(1)}))) * 2;
    };
    static constexpr Handler set_directory = [](Context& x) -> Va { // (UNICODE_STRING*)
        return native(x, [&]() -> Va {
            const auto name = unicode(x, x.arg(0));
            const auto space = scratch(x, name.size() * 2 + 2);
            x.m.write(space.address, name.c_str(), name.size() * 2 + 2);
            win32(x, "SetCurrentDirectoryW", {space.address});
            return 0;
        });
    };
    static constexpr Handler file_exists = [](Context& x) -> Va {
        const auto last = x.c.error();
        const auto found = Dword(invoke(x, K, "GetFileAttributesW", {x.arg(0)})) != none;
        x.c.error(last);
        return found;
    };

    // ---- Environment ----
    // The block that `address` points at, or the process environment.
    static constexpr auto environment_text = [](Context& x, Va address) {
        return address ? Environment::read_block(x.m, address, true) : x.r.env_.snapshot();
    };
    static constexpr auto heap_text = [](Context& x, std::u16string_view text) -> Va {
        const auto block = win32(x, "HeapAlloc", {invoke(x, K, "GetProcessHeap", {}), 0, text.size() * 2});
        x.m.write(block, text.data(), text.size() * 2);
        return block;
    };
    static constexpr Handler environment_create = [](Context& x) -> Va { // (inherit, block**)
        return native(x, [&]() -> Va {
            const auto text = x.arg32(0) & 0xff ? block_text(variables(environment_text(x, 0))) : std::u16string(2, u'\0');
            x.m.write(x.arg(1), heap_text(x, text));
            return 0;
        });
    };
    static constexpr Handler environment_destroy = [](Context& x) -> Va {
        invoke(x, K, "HeapFree", {invoke(x, K, "GetProcessHeap", {}), 0, x.arg(0)});
        return 0;
    };
    static constexpr Handler environment_set = [](Context& x) -> Va { // (block**, name, value)
        return native(x, [&]() -> Va {
            const auto name = unicode(x, x.arg(1));
            if (name.empty() || name.find(u'=', 1) != name.npos) return nt::invalid_parameter;
            std::optional<std::u16string> value;
            if (x.arg(2)) value = unicode(x, x.arg(2));
            if (!x.arg(0)) {
                const auto space = scratch(x, name.size() * 2 + (value ? value->size() * 2 : 0) + 4);
                x.m.write(space.address, name.c_str(), name.size() * 2 + 2);
                const auto text = space.address + name.size() * 2 + 2;
                if (value) x.m.write(text, value->c_str(), value->size() * 2 + 2);
                if (!Dword(invoke(x, K, "SetEnvironmentVariableW", {space.address, value ? text : 0})) && value)
                    return status_of(x.c.error());
                return 0;
            }
            const auto old = x.m.read<Va>(x.arg(0));
            auto list = variables(environment_text(x, old));
            std::erase_if(list, [&](const auto& entry) { return service::same(variable_name(entry), name); });
            if (value) {
                const auto at = std::ranges::find_if(list, [&](const auto& entry) { return order(variable_name(entry), name) > 0; });
                list.insert(at, name + u"=" + *value);
            }
            x.m.write(x.arg(0), heap_text(x, block_text(list)));
            invoke(x, K, "HeapFree", {invoke(x, K, "GetProcessHeap", {}), 0, old});
            return 0;
        });
    };
    static constexpr Handler environment_query = [](Context& x) -> Va {
        return native(x, [&]() -> Va {
            const bool counted = x.name.ends_with("_U"); // (block, name, value)
            std::u16string name;
            if (counted) name = unicode(x, x.arg(1));
            else {                                       // (block, name, length, value, length, needed*)
                name.resize(x.arg(2));
                x.m.read(x.arg(1), name.data(), name.size() * 2);
            }
            const auto list = variables(environment_text(x, x.arg(0)));
            const auto* entry = lookup(list, name);
            if (!entry) {
                if (counted) x.m.write<Word>(x.arg(2), 0);
                else put<Va>(x, x.arg(5), 0);
                return 0xc0000100; // STATUS_VARIABLE_NOT_FOUND
            }
            const auto value = entry->substr(std::min(entry->size(), name.size() + 1));
            if (counted) {
                const auto room = x.m.read<Word>(x.arg(2) + 2);
                x.m.write(x.arg(2), Word(value.size() * 2));
                if (room < value.size() * 2) return too_small;
                const auto buffer = x.m.read<Va>(x.arg(2) + 8);
                x.m.write(buffer, value.data(), value.size() * 2);
                if (room >= value.size() * 2 + 2) x.m.write<Word>(buffer + value.size() * 2, 0);
                return 0;
            }
            const auto room = x.arg(4);
            if (room < value.size()) {
                x.m.write<Va>(x.arg(5), value.size() + 1);
                return too_small;
            }
            x.m.write<Va>(x.arg(5), value.size());
            x.m.write(x.arg(3), value.data(), value.size() * 2);
            if (room > value.size()) x.m.write<Word>(x.arg(3) + value.size() * 2, 0);
            return 0;
        });
    };
    static constexpr auto expand = [](Context& x, Va block, std::u16string_view source) {
        const auto list = variables(environment_text(x, block));
        std::u16string out;
        while (!source.empty()) {
            const auto start = source.find(u'%');
            out += source.substr(0, start);
            if (start == source.npos) break;
            source.remove_prefix(start);
            const auto end = source.find(u'%', 1);
            const auto* entry = end == source.npos || end == 1 ? nullptr : lookup(list, source.substr(1, end - 1));
            if (entry) {
                out += entry->substr(end);
                source.remove_prefix(end + 1);
            } else { // left as it is; its second % may start another name
                const auto keep = end == source.npos ? source.size() : end;
                out += source.substr(0, keep);
                source.remove_prefix(keep);
            }
        }
        return out;
    };
    static constexpr Handler environment_expand = [](Context& x) -> Va {
        return native(x, [&]() -> Va {
            if (x.name.ends_with("_U")) { // (block, source, target, needed*)
                const auto text = expand(x, x.arg(0), unicode(x, x.arg(1)));
                put<Dword>(x, x.arg(3), Dword(text.size() * 2 + 2));
                const auto room = x.m.read<Word>(x.arg(2) + 2);
                if (room < text.size() * 2 + 2) return too_small;
                x.m.write(x.arg(2), Word(text.size() * 2));
                x.m.write(x.m.read<Va>(x.arg(2) + 8), text.c_str(), text.size() * 2 + 2);
                return 0;
            }
            std::u16string source(x.arg(2), u'\0'); // (block, source, length, target, length, needed*)
            x.m.read(x.arg(1), source.data(), source.size() * 2);
            const auto text = expand(x, x.arg(0), source);
            put<Va>(x, x.arg(5), text.size() + 1);
            if (x.arg(4) < text.size() + 1) {
                if (x.arg(4)) x.m.write(x.arg(3), text.data(), x.arg(4) * 2);
                return too_small;
            }
            x.m.write(x.arg(3), text.c_str(), text.size() * 2 + 2);
            return 0;
        });
    };

    // ---- Atoms ----
    static constexpr auto atom_buffer = [](Context& x, Va text, Dword bytes) -> std::u16string {
        if (!text) return {};
        std::u16string name(bytes / 2, u'\0');
        x.m.read(text, name.data(), name.size() * 2);
        return name;
    };
    static constexpr Handler nt_atom = [](Context& x) -> Va { // (name, bytes, atom*)
        return native(x, [&]() -> Va {
            const auto name = atom_buffer(x, x.arg(0), x.arg32(1));
            if (name.empty() || name.size() > 255) return nt::invalid_parameter;
            const auto space = scratch(x, name.size() * 2 + 2);
            x.m.write(space.address, name.c_str(), name.size() * 2 + 2);
            const auto atom = win32(x, x.name == "NtAddAtom" ? "GlobalAddAtomW" : "GlobalFindAtomW", {space.address});
            put<Word>(x, x.arg(2), Word(atom));
            return 0;
        });
    };
    static constexpr Handler nt_delete_atom = [](Context& x) -> Va {
        return native(x, [&]() -> Va {
            const auto last = x.c.error();
            x.c.error(0);
            invoke(x, K, "GlobalDeleteAtom", {x.arg32(0) & 0xffff});
            const auto error = x.c.error();
            x.c.error(last);
            return error ? Dword(nt::invalid_handle) : 0;
        });
    };

    static constexpr Entry entries[]{
        {T, "RtlInitializeCriticalSection", forward}, {T, "RtlInitializeCriticalSectionAndSpinCount", forward},
        {T, "RtlDeleteCriticalSection", forward}, {T, "RtlEnterCriticalSection", forward}, {T, "RtlLeaveCriticalSection", forward},
        {T, "RtlTryEnterCriticalSection", forward}, {T, "RtlSetCriticalSectionSpinCount", forward},
        {T, "RtlInitializeSRWLock", forward}, {T, "RtlAcquireSRWLockExclusive", forward}, {T, "RtlAcquireSRWLockShared", forward},
        {T, "RtlReleaseSRWLockExclusive", forward}, {T, "RtlReleaseSRWLockShared", forward},
        {T, "RtlTryAcquireSRWLockExclusive", forward}, {T, "RtlTryAcquireSRWLockShared", forward},
        {T, "RtlInitializeConditionVariable", forward}, {T, "RtlWakeConditionVariable", forward},
        {T, "RtlWakeAllConditionVariable", forward}, {T, "RtlRunOnceInitialize", forward},
        {T, "RtlWakeAddressAll", forward}, {T, "RtlWakeAddressSingle", forward},
        {T, "RtlEncodePointer", forward}, {T, "RtlDecodePointer", forward}, {T, "RtlEncodeSystemPointer", forward},
        {T, "RtlDecodeSystemPointer", forward}, {T, "RtlGetLastWin32Error", forward}, {T, "RtlGetCurrentProcessorNumber", forward},
        {T, "RtlGetCurrentProcessorNumberEx", forward}, {T, "RtlQueryPerformanceCounter", forward},
        {T, "RtlQueryPerformanceFrequency", forward}, {T, "RtlQueryUnbiasedInterruptTime", forward},
        {T, "RtlGetProductInfo", forward}, {T, "RtlLockHeap", forward}, {T, "RtlUnlockHeap", forward}, {T, "RtlCompactHeap", forward},
        {T, "RtlGetProcessHeaps", forward}, {T, "RtlSetHeapInformation", forward}, {T, "RtlQueryHeapInformation", forward},
        {T, "RtlSetSearchPathMode", forward}, {T, "RtlInitBarrier", nt_barrier_create}, {T, "RtlDeleteBarrier", barrier_delete},
        {T, "RtlCreateSecurityDescriptor", forward}, {T, "RtlValidSecurityDescriptor", forward},
        {T, "RtlLengthSecurityDescriptor", forward}, {T, "RtlAbsoluteToSelfRelativeSD", forward},
        {T, "RtlSelfRelativeToAbsoluteSD", forward}, {T, "RtlGetControlSecurityDescriptor", forward},
        {T, "RtlSetControlSecurityDescriptor", forward}, {T, "RtlGetDaclSecurityDescriptor", forward},
        {T, "RtlGetSaclSecurityDescriptor", forward}, {T, "RtlGetOwnerSecurityDescriptor", forward},
        {T, "RtlGetGroupSecurityDescriptor", forward}, {T, "RtlSetDaclSecurityDescriptor", forward},
        {T, "RtlSetSaclSecurityDescriptor", forward}, {T, "RtlSetOwnerSecurityDescriptor", forward},
        {T, "RtlSetGroupSecurityDescriptor", forward}, {T, "RtlCreateAcl", forward}, {T, "RtlValidAcl", forward},
        {T, "RtlAddAce", forward}, {T, "RtlDeleteAce", forward}, {T, "RtlGetAce", forward}, {T, "RtlFirstFreeAce", forward},
        {T, "RtlAddAccessAllowedAce", forward}, {T, "RtlAddAccessAllowedAceEx", forward}, {T, "RtlAddAccessDeniedAce", forward},
        {T, "RtlAddAccessDeniedAceEx", forward}, {T, "RtlAddAuditAccessAce", forward}, {T, "RtlAddMandatoryAce", forward},
        {T, "RtlQueryInformationAcl", forward}, {T, "RtlSetInformationAcl", forward}, {T, "RtlMapGenericMask", forward},
        {T, "RtlImpersonateSelf", forward},

        {T, "RtlInitializeCriticalSectionEx", section_ex}, {T, "RtlIsCriticalSectionLocked", section_locked},
        {T, "RtlIsCriticalSectionLockedByThread", section_mine}, {T, "RtlSleepConditionVariableCS", sleep_condition},
        {T, "RtlSleepConditionVariableSRW", sleep_condition}, {T, "RtlWaitOnAddress", wait_address},
        {T, "RtlBarrier", barrier_enter}, {T, "RtlBarrierForDelete", barrier_enter},
        {K, "InitializeSynchronizationBarrier", barrier_create}, {K, "EnterSynchronizationBarrier", barrier_enter},
        {K, "DeleteSynchronizationBarrier", barrier_delete},
        {T, "RtlInitializeResource", resource_create}, {T, "RtlAcquireResourceExclusive", resource_acquire},
        {T, "RtlAcquireResourceShared", resource_acquire}, {T, "RtlReleaseResource", resource_release},
        {T, "RtlDeleteResource", nothing},

        {T, "RtlFillMemory", fill}, {T, "RtlFillMemoryUlong", fill}, {T, "RtlZeroMemory", fill}, {T, "RtlMoveMemory", move},
        {T, "RtlUniform", uniform}, {T, "RtlRandom", random}, {T, "RtlRandomEx", random},
        {T, "RtlAreAllAccessesGranted", all_access}, {T, "RtlAreAnyAccessesGranted", any_access},
        {T, "VerSetConditionMask", condition_mask}, {T, "RtlGetThreadErrorMode", error_mode},
        {T, "RtlSetThreadErrorMode", error_mode}, {T, "RtlSetLastWin32Error", set_error}, {T, "RtlRestoreLastWin32Error", set_error},
        {T, "RtlSetLastWin32ErrorAndNtStatusFromNtStatus", set_status}, {T, "RtlNtStatusToDosErrorNoTeb", status_error},
        {T, "RtlCreateHeap", heap_create}, {T, "RtlDestroyHeap", heap_destroy}, {T, "RtlVerifyVersionInfo", verify_version},
        {T, "RtlGetNtProductType", product_type}, {T, "RtlGetNtGlobalFlags", nothing},

        {T, "RtlTimeToTimeFields", time_fields}, {T, "RtlTimeToElapsedTimeFields", time_fields},
        {T, "RtlTimeFieldsToTime", fields_time}, {T, "RtlTimeToSecondsSince1970", to_seconds},
        {T, "RtlTimeToSecondsSince1980", to_seconds}, {T, "RtlSecondsSince1970ToTime", from_seconds},
        {T, "RtlSecondsSince1980ToTime", from_seconds}, {T, "RtlSystemTimeToLocalTime", zone_time},
        {T, "RtlLocalTimeToSystemTime", zone_time}, {T, "RtlQueryTimeZoneInformation", zone_information},
        {T, "RtlQueryDynamicTimeZoneInformation", zone_information}, {T, "NtQueryPerformanceCounter", performance_counter},
        {T, "RtlGetSystemTimePrecise", precise_time},

        {T, "RtlInitializeBitMap", bitmap_create}, {T, "RtlSetAllBits", bitmap_all}, {T, "RtlClearAllBits", bitmap_all},
        {T, "RtlSetBits", bitmap_change}, {T, "RtlClearBits", bitmap_change}, {T, "RtlSetBit", bitmap_change},
        {T, "RtlClearBit", bitmap_change}, {T, "RtlTestBit", bitmap_test}, {T, "RtlAreBitsSet", bitmap_are},
        {T, "RtlAreBitsClear", bitmap_are}, {T, "RtlFindSetBits", bitmap_find}, {T, "RtlFindClearBits", bitmap_find},
        {T, "RtlFindSetBitsAndClear", bitmap_find}, {T, "RtlFindClearBitsAndSet", bitmap_find},
        {T, "RtlFindNextForwardRunSet", bitmap_run}, {T, "RtlFindNextForwardRunClear", bitmap_run},
        {T, "RtlFindFirstRunSet", bitmap_run}, {T, "RtlFindFirstRunClear", bitmap_run},
        {T, "RtlFindLastBackwardRunSet", bitmap_backward}, {T, "RtlFindLastBackwardRunClear", bitmap_backward},
        {T, "RtlFindLongestRunSet", bitmap_longest}, {T, "RtlFindLongestRunClear", bitmap_longest},
        {T, "RtlFindSetRuns", bitmap_runs}, {T, "RtlFindClearRuns", bitmap_runs}, {T, "RtlNumberOfSetBits", bitmap_count},
        {T, "RtlNumberOfClearBits", bitmap_count}, {T, "RtlFindLeastSignificantBit", significant},
        {T, "RtlFindMostSignificantBit", significant},

        {T, "RtlIpv4AddressToStringA", ipv4_string}, {T, "RtlIpv4AddressToStringW", ipv4_string},
        {T, "RtlIpv4AddressToStringExA", ipv4_string_ex}, {T, "RtlIpv4AddressToStringExW", ipv4_string_ex},
        {T, "RtlIpv6AddressToStringA", ipv6_string}, {T, "RtlIpv6AddressToStringW", ipv6_string},
        {T, "RtlIpv6AddressToStringExA", ipv6_string_ex}, {T, "RtlIpv6AddressToStringExW", ipv6_string_ex},
        {T, "RtlIpv4StringToAddressA", string_ipv4}, {T, "RtlIpv4StringToAddressW", string_ipv4},
        {T, "RtlIpv4StringToAddressExA", string_ipv4_ex}, {T, "RtlIpv4StringToAddressExW", string_ipv4_ex},
        {T, "RtlIpv6StringToAddressA", string_ipv6}, {T, "RtlIpv6StringToAddressW", string_ipv6},
        {T, "RtlIpv6StringToAddressExA", string_ipv6_ex}, {T, "RtlIpv6StringToAddressExW", string_ipv6_ex},
        {T, "RtlEthernetAddressToStringA", ethernet_string}, {T, "RtlEthernetAddressToStringW", ethernet_string},

        {T, "RtlDetermineDosPathNameType_U", dos_type}, {T, "RtlIsDosDeviceName_U", device_name},
        {T, "RtlIsNameLegalDOS8Dot3", legal_name}, {T, "RtlGetFullPathName_U", full_path},
        {T, "RtlDosPathNameToNtPathName_U", nt_path_bool}, {T, "RtlDosPathNameToNtPathName_U_WithStatus", nt_path_status},
        {T, "RtlDosPathNameToRelativeNtPathName_U", nt_path_bool},
        {T, "RtlDosPathNameToRelativeNtPathName_U_WithStatus", nt_path_status}, {T, "RtlReleaseRelativeName", nothing},
        {T, "RtlGetCurrentDirectory_U", current_directory}, {T, "RtlSetCurrentDirectory_U", set_directory},
        {T, "RtlDoesFileExists_U", file_exists},

        {T, "RtlCreateEnvironment", environment_create}, {T, "RtlDestroyEnvironment", environment_destroy},
        {T, "RtlSetEnvironmentVariable", environment_set}, {T, "RtlQueryEnvironmentVariable", environment_query},
        {T, "RtlQueryEnvironmentVariable_U", environment_query}, {T, "RtlExpandEnvironmentStrings", environment_expand},
        {T, "RtlExpandEnvironmentStrings_U", environment_expand},

        {T, "NtAddAtom", nt_atom}, {T, "NtFindAtom", nt_atom}, {T, "NtDeleteAtom", nt_delete_atom},
    };
    return entries;
}

} // namespace transmute::win64
