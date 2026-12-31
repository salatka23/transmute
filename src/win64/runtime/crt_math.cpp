#include "win64/runtime/crt_math.hpp"
#include "win64/host/darwin/decimal.hpp"
#include "win64/runtime/streams.hpp"
#include "win64/runtime/vm.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <cfenv>
#include <cmath>
#include <limits>
#include <type_traits>
#include <utility>

#pragma STDC FENV_ACCESS ON

namespace transmute::win64::crt {
namespace {

using Name=std::string_view;
template<class F> struct Operation { Name name; F fn; };
template<class T> constexpr Operation<T(*)(T)> unary[]{
    {"fabs",std::fabs},{"ceil",std::ceil},{"floor",std::floor},{"round",std::round},
    {"sqrt",std::sqrt},{"acos",std::acos},{"asin",std::asin},{"atan",std::atan},
    {"cos",std::cos},{"sin",std::sin},{"tan",std::tan},{"cosh",std::cosh},
    {"sinh",std::sinh},{"tanh",std::tanh},{"exp",std::exp},{"log",std::log},{"log10",std::log10},
    {"asinh",std::asinh},{"atanh",std::atanh},{"acosh",std::acosh},{"exp2",std::exp2},
    {"log2",std::log2},{"log1p",std::log1p},{"expm1",std::expm1},{"logb",std::logb},
    {"nearbyint",std::nearbyint},{"rint",std::rint},{"trunc",std::trunc},{"cbrt",std::cbrt},
    {"erf",std::erf},{"erfc",std::erfc},{"tgamma",std::tgamma},{"lgamma",std::lgamma}
};
template<class T> constexpr Operation<T(*)(T,T)> binary[]{
    {"_copysign",std::copysign},{"_hypot",std::hypot},{"atan2",std::atan2},
    {"fmod",std::fmod},{"pow",std::pow},{"hypot",std::hypot},{"copysign",std::copysign},
    {"fmax",std::fmax},{"fmin",std::fmin},{"fdim",std::fdim},{"remainder",std::remainder},
    {"nextafter",std::nextafter},{"_nextafter",std::nextafter}
};
constexpr Name other[]{"_isnan","_finite","_fpclass","ldexp","scalbn","modf","frexp","ilogb",
                       "fma","_chgsign","remquo","lrint","llrint","lround","llround"};
// Windows long double is binary64, so these share the double versions. The
// headers define the remaining long double functions inline.
constexpr Name long_double[]{"acoshl","asinhl","atanhl","cbrtl","copysignl","erfcl","erfl","exp2l","expm1l",
                             "fdiml","fmal","fmaxl","fminl","ilogbl","lgammal","llrintl","llroundl","log1pl",
                             "logbl","lrintl","lroundl","nearbyintl","nextafterl","remainderl","remquol","rintl",
                             "roundl","scalbnl","tgammal","truncl"};
constexpr Name conversions[]{"atof","_wtof","strtod","strtof","strtold","wcstod","wcstof","wcstold"};

template<class F,std::size_t N>
F lookup(Name name,const Operation<F> (&ops)[N]) {
    for (const auto& op : ops) if (op.name==name) return op.fn;
    return nullptr;
}

bool scalar(Name name) {
    return lookup(name,unary<double>) || lookup(name,binary<double>) ||
           std::ranges::find(other,name)!=std::end(other);
}

// Save the containing native callback's state, including nonstandard ARM
// default-NaN and flush-to-zero bits. Only guest status escapes the scope.
class FloatingEnvironment {
    int saved_errno_{errno};
    std::fenv_t saved_{};
    unsigned& mxcsr_;
public:
    explicit FloatingEnvironment(unsigned& mxcsr) : mxcsr_(mxcsr) {
        std::fegetenv(&saved_);
        std::fesetenv(FE_DFL_ENV);
        constexpr int rounds[]{FE_TONEAREST, FE_DOWNWARD, FE_UPWARD, FE_TOWARDZERO};
        std::fesetround(rounds[(mxcsr>>13)&3]);
        errno=0;
    }
    ~FloatingEnvironment() {
        auto flags=std::fetestexcept(FE_ALL_EXCEPT);
        if (flags&FE_INVALID) mxcsr_|=1;
        if (flags&FE_DIVBYZERO) mxcsr_|=4;
        if (flags&FE_OVERFLOW) mxcsr_|=8;
        if (flags&FE_UNDERFLOW) mxcsr_|=16;
        if (flags&FE_INEXACT) mxcsr_|=32;
        std::fesetenv(&saved_);
        errno=saved_errno_;
    }
};

// Read one numeric field, stopping at its delimiter. A caller can parse
// the last field in a page without granting access to the following page.
// The libraries before the Universal CRT accept d for an exponent, but no
// hexadecimal, infinite or NaN spellings.
struct NumericField {
    std::array<char,128> local;
    std::string long_field;
    std::size_t size{};

    void append(char ch) {
        if (size < local.size()-1) local[size]=ch;
        else {
            if (long_field.empty()) long_field.assign(local.data(),size);
            long_field.push_back(ch);
        }
        ++size;
    }
    const char* text() {
        if (!long_field.empty()) return long_field.c_str();
        local[size]=0;
        return local.data();
    }
};

void field(Memory& memory,Va address,unsigned step,bool legacy,NumericField& result) {
    GuestReader reader(memory);
    auto read=[&]() -> unsigned {
        const auto p=address+step*result.size;
        return step==1 ? reader.read<std::uint8_t>(p) : reader.read<std::uint16_t>(p);
    };
    auto ch=read();
    auto take=[&] {
        if (result.size>=(1u<<24)) throw std::runtime_error("CRT numeric field too long");
        result.append(static_cast<char>(ch));
        ch=read();
    };
    auto folded=[&] { return ch>='A' && ch<='Z' ? ch+32 : ch; };
    auto decimal=[&] { return ch>='0' && ch<='9'; };
    auto sign=[&] { if (ch=='+' || ch=='-') take(); };
    while (ch==' ' || (ch>=9 && ch<=13)) take();
    sign();
    if (legacy && (folded()=='i' || folded()=='n')) return;
    if (folded()=='i' || folded()=='n') {
        const bool nan=folded()=='n';
        for (char c : nan ? Name("nan") : Name("infinity")) {
            if (folded()!=static_cast<unsigned>(c)) return;
            take();
        }
        if (nan && ch=='(') {
            take();
            while ((folded()>='a' && folded()<='z') || decimal() || ch=='_') take();
            if (ch==')') result.append(')');
        }
        return;
    }
    bool hex=false;
    if (ch=='0') {
        take();
        if (folded()=='x' && !legacy) { take(); hex=true; }
    }
    auto digits=[&] {
        while (decimal() || (hex && folded()>='a' && folded()<='f')) take();
    };
    digits();
    if (ch=='.') { take(); digits(); }
    if (folded()==(hex ? 'p' : 'e') || (legacy && folded()=='d')) {
        if (!hex) ch='e';
        take();
        sign();
        while (decimal()) take();
    }
}

template<class T>
Va parse(Name name,Call& c,Streams& streams,Va teb) {
    const auto first=c.arg(0);
    const auto end=name=="atof" || name=="_wtof" ? 0 : c.arg(1);
    const unsigned step=name.starts_with('w') || name=="_wtof" ? 2 : 1;
    host::ParsedNumber<T> number{};
    if (first) {
        NumericField text;
        field(c.memory,first,step,c.legacy_crt,text);
        if constexpr (std::is_same_v<T,float>) number=host::parse_float(text.text());
        else number=host::parse_double(text.text());
    }
    if (end) c.memory.write(end,first+step*number.consumed);
    // A subnormal result is in range.
    if (!first || (number.out_of_range && (number.value==0 || std::isinf(number.value))))
        c.memory.write<unsigned>(streams.dispatch("_errno",c,teb).value(),first ? 34 : 22);
    c.return_float(number.value);
    return 0;
}

template<class T>
unsigned classify(T x) {
    // The Windows _FPCLASS_* encoding distinguishes quiet and signaling
    // NaNs. Inspect the bits before doing any floating-point comparisons.
    using Bits=std::conditional_t<sizeof(T)==4,std::uint32_t,std::uint64_t>;
    const auto bits=std::bit_cast<Bits>(x);
    constexpr auto frac=std::numeric_limits<T>::digits-1;
    constexpr auto infinity=std::bit_cast<Bits>(std::numeric_limits<T>::infinity());
    const auto magnitude=bits & (~Bits{0}>>1);
    const bool neg=bits!=magnitude;
    if (magnitude>infinity) return magnitude&(Bits{1}<<(frac-1)) ? 2 : 1;
    if (magnitude==infinity) return neg ? 4 : 512;
    if (magnitude==0) return neg ? 32 : 64;
    if (magnitude<(Bits{1}<<frac)) return neg ? 16 : 128;
    return neg ? 8 : 256;
}

Va finish_math(Call& c,GuestThread& t,Streams& streams,Va result,bool single,bool is_unary) {
    const int flags=std::fetestexcept(FE_INVALID|FE_DIVBYZERO|FE_OVERFLOW);
    unsigned error=errno==EDOM || (flags&FE_INVALID) ? 33 :
        errno==ERANGE || (flags&(FE_DIVBYZERO|FE_OVERFLOW)) ? 34 : 0;
    if (!error && c.legacy_crt && is_unary && (single ? std::isnan(c.fp<float>(0)) : std::isnan(c.fp<double>(0))))
        error=33; // these libraries report a NaN argument
    if (error) c.memory.write<unsigned>(streams.dispatch("_errno",c,t.cpu.gs_base).value(),error);
    return result;
}

template<class T>
void apply_unary(Call& c,T (*fn)(T)) {
    const auto x=c.fp<T>(0);
    // The host's default NaN loses the sign and the payload.
    c.return_float(std::isnan(x) ? x+x : fn(x));
}

template<class T,auto fn>
Va invoke_scalar(Call& c,GuestThread& t,Streams& streams) {
    FloatingEnvironment env(t.cpu.mxcsr);
    constexpr bool is_unary=std::is_invocable_v<decltype(fn),T>;
    if constexpr (is_unary) apply_unary(c,fn);
    else if constexpr (std::is_invocable_v<decltype(fn),T,T>) c.return_float(fn(c.fp<T>(0),c.fp<T>(1)));
    else c.return_float(fn(c.fp<T>(0),c.fp<T>(1),c.fp<T>(2)));
    return finish_math(c,t,streams,0,std::is_same_v<T,float>,is_unary);
}

// Generate the bindings from the same tables as the ordinary CRT path.
template<class T,auto& ops,std::size_t... I>
Scalar bind_table(Name name,std::index_sequence<I...>) {
    static constexpr Operation<Scalar> bound[]{{ops[I].name,invoke_scalar<T,ops[I].fn>}...};
    return lookup(name,bound);
}

template<class T>
Scalar bind_operation(Name name) {
    if (name=="fma") return invoke_scalar<T,static_cast<T(*)(T,T,T)>(std::fma)>;
    if (auto fn=bind_table<T,unary<T>>(name,std::make_index_sequence<std::size(unary<T>)>{})) return fn;
    return bind_table<T,binary<T>>(name,std::make_index_sequence<std::size(binary<T>)>{});
}

template<class T>
Va calculate(Name name, Call& c) {
    const auto x=c.fp<T>(0);
    if (name=="_isnan") return std::isnan(x);
    if (name=="_finite") return std::isfinite(x);
    if (name=="_fpclass") return classify(x);
    if (name=="ilogb") return static_cast<unsigned>(std::ilogb(x));
    if (name=="lround" || name=="llround" || name=="lrint" || name=="llrint") {
        // Darwin long is 64 bits. Check the Windows range before conversion
        // and avoid an out-of-range C++ cast even on infinity or NaN.
        const bool wide=name.starts_with("ll");
        const auto limit=static_cast<T>(wide ? 0x1p63 : 0x1p31);
        const auto y=name.ends_with("rint") ? std::rint(x) : std::round(x);
        if (!(y>=-limit && y<limit)) {
            std::feraiseexcept(FE_INVALID);
            return 0;
        }
        if (wide) return static_cast<Va>(static_cast<std::int64_t>(y));
        return static_cast<unsigned>(static_cast<std::int32_t>(y));
    }
    if (auto fn=lookup(name,unary<T>)) apply_unary(c,fn);
    else if (auto fn=lookup(name,binary<T>)) c.return_float(fn(x,c.fp<T>(1)));
    else if (name=="ldexp" || name=="scalbn") c.return_float(std::ldexp(x,static_cast<int>(c.arg(1))));
    else if (name=="_chgsign") c.return_float(-x);
    else if (name=="modf") {
        T base;
        auto y=std::modf(x,&base);
        c.memory.write(c.arg(1),base);
        c.return_float(y);
    } else if (name=="frexp") {
        int exponent{};
        auto y=std::frexp(x,&exponent);
        c.memory.write(c.arg(1),exponent);
        c.return_float(y);
    } else if (name=="remquo") {
        int quotient{};
        auto y=std::remquo(x,c.fp<T>(1),&quotient);
        c.memory.write(c.arg(2),quotient);
        c.return_float(y);
    } else if (name=="fma") c.return_float(std::fma(x,c.fp<T>(1),c.fp<T>(2)));
    else if (name=="__std_smf_hypot3") c.return_float(std::hypot(x,c.fp<T>(1),c.fp<T>(2)));
    else throw std::logic_error("missing scalar math implementation");
    return 0;
}

} // namespace

Scalar bind_scalar(Name name) {
    if (name.ends_with('f') && name!="modf") return bind_operation<float>(name.substr(0,name.size()-1));
    if (std::ranges::find(long_double,name)!=std::end(long_double)) name.remove_suffix(1);
    return bind_operation<double>(name);
}

bool math_export(Name name) {
    return scalar(name) || (name.ends_with('f') && scalar(name.substr(0,name.size()-1))) ||
           std::ranges::find(conversions,name)!=std::end(conversions) ||
           std::ranges::find(long_double,name)!=std::end(long_double);
}

std::optional<Va> math(Name name,Call& c,GuestThread& t,Streams& streams) {
    if (std::ranges::find(conversions,name)!=std::end(conversions)) {
        FloatingEnvironment env(t.cpu.mxcsr);
        // Windows long double has binary64 semantics.
        if (name=="strtof" || name=="wcstof") return parse<float>(name,c,streams,t.cpu.gs_base);
        return parse<double>(name,c,streams,t.cpu.gs_base);
    }
    const bool single=name.ends_with('f') && name!="modf";
    if (single || std::ranges::find(long_double,name)!=std::end(long_double)) name.remove_suffix(1);
    if (!scalar(name) && name!="__std_smf_hypot3") return std::nullopt;
    FloatingEnvironment env(t.cpu.mxcsr);
    const auto result=single ? calculate<float>(name,c) : calculate<double>(name,c);
    return finish_math(c,t,streams,result,single,c.legacy_crt && lookup(name,unary<double>));
}

} // namespace transmute::win64::crt
