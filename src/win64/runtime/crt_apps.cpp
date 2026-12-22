// Universal CRT and VCRUNTIME entry points that applications import but
// that no earlier group covers: integer to text conversions, bit rotation,
// floating-point classification and environment queries, bounded forms of
// older functions, and heap walking. Semantics follow the Microsoft Learn
// CRT reference and the C standard.
#include "win64/runtime/service_util.hpp"

#include <atomic>
#include <cmath>
#include <limits>

namespace transmute::win64 {
namespace {

using Context = CoreOps::Context;
using Handler = CoreOps::Handler;
using Entry = CoreOps::Entry;
constexpr std::string_view ucrt = "ucrtbase.dll", K = "kernel32.dll", V = "vcruntime140.dll";
constexpr unsigned einval = 22, erange = 34;

void set_errno(Context& x, unsigned value) {
    x.m.write<unsigned>(CoreOps::invoke(x,ucrt,"_errno",{}),value);
}

std::string digits(std::uint64_t value, unsigned radix, bool negative) {
    std::string out;
    do {
        const auto d = value % radix;
        out.push_back(char(d < 10 ? '0'+d : 'a'+d-10));
        value /= radix;
    } while (value);
    if (negative) out.push_back('-');
    std::reverse(out.begin(),out.end());
    return out;
}

// Only radix 10 treats a signed argument as negative.
enum class Integer { Int32, UInt32, Int64, UInt64 };
std::string convert(Va value, unsigned radix, Integer type) {
    const bool narrow = type == Integer::Int32 || type == Integer::UInt32;
    const auto number = narrow ? std::int64_t(std::int32_t(value)) : std::int64_t(value);
    if ((type == Integer::Int32 || type == Integer::Int64) && radix == 10 && number < 0)
        return digits(0-std::uint64_t(number),radix,true);
    return digits(narrow ? std::uint32_t(value) : value,radix,false);
}
void put(Context& x, Va buffer, const std::string& text, bool wide) {
    for (std::size_t i = 0; i <= text.size(); ++i) {
        const char ch = i < text.size() ? text[i] : '\0';
        if (wide) x.m.write<char16_t>(buffer+2*i,static_cast<unsigned char>(ch));
        else x.m.write<char>(buffer+i,ch);
    }
}
// char* _itoa(value, buffer, radix)
template<Integer Type, bool Wide> Va to_text(Context& x) {
    const auto buffer = x.arg(1);
    const auto radix = x.arg32(2);
    if (!buffer || radix < 2 || radix > 36) { set_errno(x,einval); return buffer; }
    put(x,buffer,convert(x.arg(0),radix,Type),Wide);
    return buffer;
}
// errno_t _itoa_s(value, buffer, size, radix)
template<Integer Type, bool Wide> Va to_text_s(Context& x) {
    const auto buffer = x.arg(1), size = x.arg(2);
    const auto radix = x.arg32(3);
    auto fail = [&](unsigned error) { set_errno(x,error); return Va{error}; };
    if (!buffer || !size) return fail(einval);
    put(x,buffer,"",Wide);
    if (radix < 2 || radix > 36) return fail(einval);
    const auto text = convert(x.arg(0),radix,Type);
    if (text.size() >= size) return fail(erange);
    put(x,buffer,text,Wide);
    return 0;
}

// fpclassify as <math.h> encodes it.
template<class T> Va classify(T value) {
    int code;
    switch (std::fpclassify(value)) {
    case FP_ZERO: code = 0; break;
    case FP_SUBNORMAL: code = -2; break;
    case FP_INFINITE: code = 1; break;
    case FP_NAN: code = 2; break;
    default: code = -1; break;
    }
    return static_cast<std::uint32_t>(code);
}
template<class T> Va compare(T a, T b) {
    if (std::isnan(a) || std::isnan(b)) return 0;
    return a < b ? 1 : a == b ? 2 : 4; // _FP_LT, _FP_EQ, _FP_GT
}

// FE_* flags are the _SW_* status bits: inexact 1, underflow 2, overflow 4,
// divide by zero 8, invalid 16. MXCSR stores them in its low six bits.
constexpr std::pair<unsigned,unsigned> exception_bits[]{{0x01,0x20},{0x02,0x10},{0x04,0x08},{0x08,0x04},{0x10,0x01}};
unsigned exceptions(unsigned mxcsr) {
    unsigned flags = 0;
    for (const auto [fe,bit] : exception_bits) if (mxcsr & bit) flags |= fe;
    return flags;
}
// FE_TONEAREST 0, FE_DOWNWARD 0x100, FE_UPWARD 0x200, FE_TOWARDZERO 0x300
// are MXCSR's rounding field moved to bits 8 and 9.
constexpr unsigned rounding_shift = 5;

// Correctly rounded decimal digits of a finite value, as _ecvt returns them.
std::pair<std::string,int> decimal(double value, int count) {
    if (value == 0) return {std::string(std::size_t(std::max(count,0)),'0'),0};
    if (count <= 0) return {"",static_cast<int>(std::floor(std::log10(std::fabs(value))))+1};
    std::string text(std::size_t(count)+32,'\0');
    const auto length = std::snprintf(text.data(),text.size(),"%.*e",count-1,std::fabs(value));
    text.resize(std::size_t(length));
    const auto mark = text.find('e');
    const int exponent = std::atoi(text.c_str()+mark+1);
    std::string out;
    for (const char ch : text.substr(0,mark)) if (ch >= '0' && ch <= '9') out.push_back(ch);
    return {out,exponent+1};
}

struct ErrorMode { std::atomic<unsigned> value{0}; }; // _OUT_TO_DEFAULT

} // namespace

std::span<const CoreOps::Entry> CoreOps::crt_apps() {
    static constexpr Handler nothing = [](Context&) -> Va { return 0; };
#define CONVERSIONS(name,type) \
    {ucrt,"_" name "a",to_text<Integer::type,false>},{ucrt,"_" name "w",to_text<Integer::type,true>}, \
    {ucrt,"_" name "a_s",to_text_s<Integer::type,false>},{ucrt,"_" name "w_s",to_text_s<Integer::type,true>}
    static constexpr Entry entries[]{
        CONVERSIONS("ito",Int32), CONVERSIONS("lto",Int32), CONVERSIONS("ulto",UInt32),
        CONVERSIONS("i64to",Int64), CONVERSIONS("ui64to",UInt64),
        {ucrt,"_lrotl",[](Context& x) -> Va { return std::rotl(x.arg32(0),int(x.arg32(1) & 31)); }},
        {ucrt,"_lrotr",[](Context& x) -> Va { return std::rotr(x.arg32(0),int(x.arg32(1) & 31)); }},

        {ucrt,"_dtest",[](Context& x) { return classify(x.m.read<double>(x.arg(0))); }},
        {ucrt,"_ldtest",[](Context& x) { return classify(x.m.read<double>(x.arg(0))); }},
        {ucrt,"_fdtest",[](Context& x) { return classify(x.m.read<float>(x.arg(0))); }},
        {ucrt,"_ldpcomp",[](Context& x) { return compare(x.c.fp<double>(0),x.c.fp<double>(1)); }},
        {ucrt,"_fdpcomp",[](Context& x) { return compare(x.c.fp<float>(0),x.c.fp<float>(1)); }},
        {ucrt,"nexttoward",[](Context& x) -> Va {
            x.c.return_float(std::nextafter(x.c.fp<double>(0),x.c.fp<double>(1)));
            return 0;
        }},
        {ucrt,"nexttowardl",[](Context& x) -> Va {
            x.c.return_float(std::nextafter(x.c.fp<double>(0),x.c.fp<double>(1)));
            return 0;
        }},
        {ucrt,"nexttowardf",[](Context& x) -> Va {
            // The direction has more precision than the result.
            const auto from = x.c.fp<float>(0);
            const auto to = x.c.fp<double>(1);
            float result = from;
            if (std::isnan(from) || std::isnan(to)) result = std::numeric_limits<float>::quiet_NaN();
            else if (double(from) == to) result = static_cast<float>(to);
            else result = std::nextafter(from,to > from ? std::numeric_limits<float>::infinity()
                                                        : -std::numeric_limits<float>::infinity());
            x.c.return_float(result);
            return 0;
        }},
        {ucrt,"nan",[](Context& x) -> Va { x.c.return_float(std::numeric_limits<double>::quiet_NaN()); return 0; }},
        {ucrt,"nanl",[](Context& x) -> Va { x.c.return_float(std::numeric_limits<double>::quiet_NaN()); return 0; }},
        {ucrt,"nanf",[](Context& x) -> Va { x.c.return_float(std::numeric_limits<float>::quiet_NaN()); return 0; }},

        {ucrt,"fetestexcept",[](Context& x) -> Va { return exceptions(x.t.cpu.mxcsr) & x.arg32(0); }},
        {ucrt,"feclearexcept",[](Context& x) -> Va {
            for (const auto [fe,bit] : exception_bits) if (x.arg32(0) & fe) x.t.cpu.mxcsr &= ~bit;
            return 0;
        }},
        {ucrt,"fegetexceptflag",[](Context& x) -> Va {
            x.m.write<std::uint32_t>(x.arg(0),exceptions(x.t.cpu.mxcsr) & x.arg32(1));
            return 0;
        }},
        {ucrt,"fesetexceptflag",[](Context& x) -> Va {
            const auto value = x.m.read<std::uint32_t>(x.arg(0));
            for (const auto [fe,bit] : exception_bits)
                if (x.arg32(1) & fe) x.t.cpu.mxcsr = value & fe ? x.t.cpu.mxcsr | bit : x.t.cpu.mxcsr & ~bit;
            return 0;
        }},
        {ucrt,"fegetround",[](Context& x) -> Va { return (x.t.cpu.mxcsr & 0x6000u) >> rounding_shift; }},
        {ucrt,"fesetround",[](Context& x) -> Va {
            const auto mode = x.arg32(0);
            if (mode & ~0x300u) return 1;
            x.t.cpu.mxcsr = (x.t.cpu.mxcsr & ~0x6000u) | (mode << rounding_shift);
            return 0;
        }},

        {ucrt,"_ecvt_s",[](Context& x) -> Va {
            // (buffer, size, value, count, decimal point*, sign*)
            const auto buffer = x.arg(0), size = x.arg(1);
            const auto value = x.c.fp<double>(2);
            const auto count = static_cast<std::int32_t>(x.arg(3));
            if (!buffer || !size || !x.arg(4) || !x.arg(5)) { set_errno(x,einval); return einval; }
            x.m.write<char>(buffer,0);
            const auto [text,point] = std::isfinite(value) ? decimal(value,count) :
                std::pair<std::string,int>{std::isnan(value) ? "1#QNAN" : "1#INF",1};
            if (text.size() >= size) { set_errno(x,erange); return erange; }
            put(x,buffer,text,false);
            x.m.write<std::int32_t>(x.arg(4),point);
            x.m.write<std::int32_t>(x.arg(5),std::signbit(value));
            return 0;
        }},
        {ucrt,"_mktemp_s",[](Context& x) -> Va {
            const auto buffer = x.arg(0), size = x.arg(1);
            if (!buffer || !size) { set_errno(x,einval); return einval; }
            const auto text = x.c.narrow(buffer,std::size_t(size));
            if (!text.ends_with("XXXXXX")) { x.m.write<char>(buffer,0); set_errno(x,einval); return einval; }
            if (invoke(x,ucrt,"_mktemp",{buffer})) return 0;
            x.m.write<char>(buffer,0);
            return x.m.read<unsigned>(invoke(x,ucrt,"_errno",{}));
        }},
        {ucrt,"_wmktemp_s",[](Context& x) -> Va {
            const auto buffer = x.arg(0), size = x.arg(1);
            if (!buffer || !size) { set_errno(x,einval); return einval; }
            const auto text = x.c.wide(buffer,std::size_t(size));
            if (!text.ends_with(u"XXXXXX")) { x.m.write<char16_t>(buffer,0); set_errno(x,einval); return einval; }
            if (invoke(x,ucrt,"_wmktemp",{buffer})) return 0;
            x.m.write<char16_t>(buffer,0);
            return x.m.read<unsigned>(invoke(x,ucrt,"_errno",{}));
        }},
        {ucrt,"_timespec64_get",[](Context& x) -> Va {
            // TIME_UTC is the only base; {time_t seconds, long nanoseconds}.
            if (!x.arg(0) || x.arg32(1) != 1) return 0;
            const auto file_time = scratch(x,16);
            invoke(x,K,"GetSystemTimePreciseAsFileTime",{file_time.address});
            const auto ticks = x.m.read<std::uint64_t>(file_time.address) - 116444736000000000ull;
            x.m.write<std::uint64_t>(x.arg(0),ticks/10000000);
            x.m.write<std::uint32_t>(x.arg(0)+8,static_cast<std::uint32_t>(ticks%10000000*100));
            return 1;
        }},
        {ucrt,"_set_error_mode",[](Context& x) -> Va {
            const auto mode = x.arg32(0);
            auto& current = state<ErrorMode>(x,"crt_error_mode").value;
            if (mode == 3) return current.load(); // _REPORT_ERRMODE
            if (mode > 2) { set_errno(x,einval); return 0xffffffffu; }
            return current.exchange(mode);
        }},
        // localeconv already reports CHAR_MAX for unset fields as signed
        // char does; a program built with unsigned char asks for this.
        {ucrt,"__initialize_lconv_for_unsigned_char",nothing},
        {ucrt,"_heapwalk",[](Context& x) -> Va {
            // _HEAPINFO {int* entry; size_t size; int used}. Only blocks are
            // reported; regions and uncommitted ranges are stepped over.
            constexpr auto code = [](int value) { return Va(std::uint32_t(value)); };
            const auto info = x.arg(0);
            if (!info) { set_errno(x,einval); return code(-3); } // _HEAPBADBEGIN
            const auto heap = invoke(x,K,"GetProcessHeap",{});
            const auto entry = scratch(x,48);
            const auto start = x.m.read<Va>(info);
            x.m.write<Va>(entry.address,start);
            if (start) {
                x.m.write<std::uint32_t>(entry.address+8,static_cast<std::uint32_t>(x.m.read<Va>(info+8)));
                x.m.write<std::uint16_t>(entry.address+14,x.m.read<std::uint32_t>(info+16) ? 4 : 0);
            }
            while (std::uint32_t(invoke(x,K,"HeapWalk",{heap,entry.address}))) {
                const auto flags = x.m.read<std::uint16_t>(entry.address+14);
                if (flags & 3) continue; // PROCESS_HEAP_REGION, PROCESS_HEAP_UNCOMMITTED_RANGE
                x.m.write<Va>(info,x.m.read<Va>(entry.address));
                x.m.write<Va>(info+8,x.m.read<std::uint32_t>(entry.address+8));
                x.m.write<std::uint32_t>(info+16,flags & 4 ? 1 : 0); // _USEDENTRY, _FREEENTRY
                return code(-2); // _HEAPOK
            }
            return code(x.c.error() == 259 ? -5 : -4); // _HEAPEND, _HEAPBADNODE
        }},

        // FNV-1a of the decorated name after its leading dot. The argument
        // is type_info's data: {undecorated name, decorated name[]}.
        {V,"__std_type_info_hash",[](Context& x) -> Va {
            std::uint64_t hash = 14695981039346656037ull;
            for (const unsigned char ch : x.c.narrow(x.arg(0)+9,1u << 20)) hash = (hash ^ ch) * 1099511628211ull;
            return hash;
        }},
        {V,"__vcrt_GetModuleFileNameW",[](Context& x) { return invoke(x,K,"GetModuleFileNameW",{x.arg(0),x.arg(1),x.arg32(2)}); }},
        {V,"__vcrt_GetModuleHandleW",[](Context& x) { return invoke(x,K,"GetModuleHandleW",{x.arg(0)}); }},
        {V,"__vcrt_LoadLibraryExW",[](Context& x) { return invoke(x,K,"LoadLibraryExW",{x.arg(0),x.arg(1),x.arg32(2)}); }},
    };
#undef CONVERSIONS
    return entries;
}

} // namespace transmute::win64
