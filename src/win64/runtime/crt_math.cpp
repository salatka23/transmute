#include "win64/runtime/crt_math.hpp"

#include <algorithm>
#include <cerrno>
#include <cfenv>
#include <cmath>

#pragma STDC FENV_ACCESS ON

namespace transmute::win64::crt {
namespace {
using Unary = double(*)(double);
using Binary = double(*)(double,double);
template<class F> struct Operation { std::string_view name; F fn; };
constexpr Operation<Unary> unary[]{
    {"fabs",std::fabs},{"ceil",std::ceil},{"floor",std::floor},{"round",std::round},
    {"sqrt",std::sqrt},{"acos",std::acos},{"asin",std::asin},{"atan",std::atan},
    {"cos",std::cos},{"sin",std::sin},{"tan",std::tan},{"cosh",std::cosh},
    {"sinh",std::sinh},{"tanh",std::tanh},{"exp",std::exp},{"log",std::log},{"log10",std::log10}
};
constexpr Operation<Binary> binary[]{
    {"_copysign",std::copysign},{"_hypot",std::hypot},{"atan2",std::atan2},
    {"fmod",std::fmod},{"pow",std::pow}
};
constexpr std::string_view other[]{"_isnan","_finite","ldexp","modf","frexp"};

template<class F,std::size_t N>
F lookup(std::string_view name,const Operation<F> (&ops)[N]) {
    for (const auto& op : ops) if (op.name==name) return op.fn;
    return nullptr;
}

// Darwin's floating point state and errno belong to the calling host thread.
class FloatingEnvironment {
    int saved_errno_{errno};
    std::fenv_t saved_{};
    unsigned& mxcsr_;
public:
    explicit FloatingEnvironment(unsigned& mxcsr) : mxcsr_(mxcsr) {
        std::feholdexcept(&saved_);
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
} // namespace

bool math_export(std::string_view name) {
    return lookup(name,unary) || lookup(name,binary) ||
           std::ranges::find(other,name)!=std::end(other);
}

std::optional<Va> math(std::string_view name, Call& c, GuestThread& t) {
    if (!math_export(name) && name!="__std_smf_hypot3" && name!="__std_smf_hypot3f") return std::nullopt;
    FloatingEnvironment env(t.cpu.mxcsr);
    if (name=="__std_smf_hypot3f") {
        c.return_float(std::hypot(c.fp<float>(0),c.fp<float>(1),c.fp<float>(2)));
        return 0;
    }
    const auto x=c.fp<double>(0);
    if (name=="_isnan") return std::isnan(x);
    if (name=="_finite") return std::isfinite(x);
    if (auto fn=lookup(name,unary)) c.return_float(fn(x));
    else if (auto fn=lookup(name,binary)) c.return_float(fn(x,c.fp<double>(1)));
    else if (name=="ldexp") c.return_float(std::ldexp(x,static_cast<int>(c.arg(1))));
    else if (name=="modf") {
        double base;
        auto y=std::modf(x,&base);
        c.memory.write(c.arg(1),base);
        c.return_float(y);
    } else if (name=="frexp") {
        int exponent{};
        auto y=std::frexp(x,&exponent);
        c.memory.write(c.arg(1),exponent);
        c.return_float(y);
    } else c.return_float(std::hypot(x,c.fp<double>(1),c.fp<double>(2)));
    return 0;
}

} // namespace transmute::win64::crt
