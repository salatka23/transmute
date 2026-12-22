// Complex arithmetic of the Universal CRT (<complex.h>), following the C
// standard's Annex G for special values. The Windows ABI passes _Fcomplex
// (8 bytes) in one integer register and returns it in RAX. _Dcomplex and
// _Lcomplex (16 bytes, long double is binary64) are passed by reference and
// returned through a hidden first argument.
#include "win64/runtime/service_table.hpp"

#include <bit>
#include <cmath>

// C++ mode's <complex.h> is <complex>, so declare libSystem's C functions.
#define MAPS(name) double _Complex name(double _Complex); float _Complex name##f(float _Complex);
#define MEASURES(name) double name(double _Complex); float name##f(float _Complex);
extern "C" {
MAPS(cacos) MAPS(cacosh) MAPS(casin) MAPS(casinh) MAPS(catan) MAPS(catanh)
MAPS(ccos) MAPS(ccosh) MAPS(cexp) MAPS(clog) MAPS(conj) MAPS(cproj)
MAPS(csin) MAPS(csinh) MAPS(csqrt) MAPS(ctan) MAPS(ctanh)
MEASURES(cabs) MEASURES(carg) MEASURES(cimag) MEASURES(creal)
double _Complex cpow(double _Complex, double _Complex);
float _Complex cpowf(float _Complex, float _Complex);
}
#undef MAPS
#undef MEASURES

namespace transmute::win64 {
namespace {

using Context = CoreOps::Context;
using Handler = CoreOps::Handler;
using Entry = CoreOps::Entry;
using DoubleC = double _Complex;
using FloatC = float _Complex;

struct Pair { double real, imaginary; };
struct FloatPair { float real, imaginary; };

DoubleC load(Context& x, unsigned index) { return std::bit_cast<DoubleC>(x.m.read<Pair>(x.arg(index))); }
FloatC load_float(Context& x, unsigned index) { return std::bit_cast<FloatC>(x.arg(index)); }
Va store(Context& x, DoubleC value) {
    x.m.write(x.arg(0),std::bit_cast<Pair>(value));
    return x.arg(0);
}
Va store(FloatC value) { return std::bit_cast<Va>(value); }

// Complex to complex.
template<DoubleC (*F)(DoubleC)> Va map(Context& x) { return store(x,F(load(x,1))); }
template<FloatC (*F)(FloatC)> Va map_float(Context& x) { return store(F(load_float(x,0))); }
// Complex to real.
template<double (*F)(DoubleC)> Va measure(Context& x) { x.c.return_float(F(load(x,0))); return 0; }
template<float (*F)(FloatC)> Va measure_float(Context& x) { x.c.return_float(F(load_float(x,0))); return 0; }

DoubleC make(double real, double imaginary) { return std::bit_cast<DoubleC>(Pair{real,imaginary}); }
FloatC make(float real, float imaginary) { return std::bit_cast<FloatC>(FloatPair{real,imaginary}); }
DoubleC log10_of(DoubleC z) { return make(std::log10(::cabs(z)),::carg(z)/std::log(10.0)); }
FloatC log10_of_float(FloatC z) { return make(std::log10(::cabsf(z)),::cargf(z)/std::log(10.0f)); }
double norm(DoubleC z) { const auto p = std::bit_cast<Pair>(z); return p.real*p.real+p.imaginary*p.imaginary; }
float norm_float(FloatC z) { const auto p = std::bit_cast<FloatPair>(z); return p.real*p.real+p.imaginary*p.imaginary; }

constexpr std::string_view ucrt = "ucrtbase.dll";

} // namespace

std::span<const CoreOps::Entry> CoreOps::complex_math() {
#define MAP(name) {ucrt,#name,map<::name>},{ucrt,#name "l",map<::name>},{ucrt,#name "f",map_float<::name##f>}
#define MEASURE(name) {ucrt,#name,measure<::name>},{ucrt,#name "l",measure<::name>},{ucrt,#name "f",measure_float<::name##f>}
    static constexpr Entry entries[]{
        MAP(cacos), MAP(cacosh), MAP(casin), MAP(casinh), MAP(catan), MAP(catanh), MAP(ccos), MAP(ccosh),
        MAP(cexp), MAP(clog), MAP(conj), MAP(cproj), MAP(csin), MAP(csinh), MAP(csqrt), MAP(ctan), MAP(ctanh),
        MEASURE(cabs), MEASURE(carg), MEASURE(cimag), MEASURE(creal),
        {ucrt,"clog10",map<log10_of>},{ucrt,"clog10l",map<log10_of>},{ucrt,"clog10f",map_float<log10_of_float>},
        {ucrt,"norm",measure<norm>},{ucrt,"norml",measure<norm>},{ucrt,"normf",measure_float<norm_float>},
        {ucrt,"_cabs",measure<::cabs>},
        {ucrt,"cpow",[](Context& x) -> Va { return store(x,::cpow(load(x,1),load(x,2))); }},
        {ucrt,"cpowl",[](Context& x) -> Va { return store(x,::cpow(load(x,1),load(x,2))); }},
        {ucrt,"cpowf",[](Context& x) -> Va { return store(::cpowf(load_float(x,0),load_float(x,1))); }},
        // _Cbuild(real, imaginary) follows the hidden result pointer.
        {ucrt,"_Cbuild",[](Context& x) -> Va { return store(x,make(x.c.fp<double>(1),x.c.fp<double>(2))); }},
        {ucrt,"_LCbuild",[](Context& x) -> Va { return store(x,make(x.c.fp<double>(1),x.c.fp<double>(2))); }},
        {ucrt,"_FCbuild",[](Context& x) -> Va { return store(make(x.c.fp<float>(0),x.c.fp<float>(1))); }},
        {ucrt,"_Cmulcc",[](Context& x) -> Va { return store(x,load(x,1)*load(x,2)); }},
        {ucrt,"_LCmulcc",[](Context& x) -> Va { return store(x,load(x,1)*load(x,2)); }},
        {ucrt,"_FCmulcc",[](Context& x) -> Va { return store(load_float(x,0)*load_float(x,1)); }},
        {ucrt,"_Cmulcr",[](Context& x) -> Va { return store(x,load(x,1)*x.c.fp<double>(2)); }},
        {ucrt,"_LCmulcr",[](Context& x) -> Va { return store(x,load(x,1)*x.c.fp<double>(2)); }},
        {ucrt,"_FCmulcr",[](Context& x) -> Va { return store(load_float(x,0)*x.c.fp<float>(1)); }},
    };
#undef MAP
#undef MEASURE
    return entries;
}

} // namespace transmute::win64
