#include "win64/host/darwin/decimal.hpp"

#include <cerrno>
#include <cstdlib>
#include <stdexcept>
#include <xlocale.h>

namespace transmute::win64::host {
namespace {
struct NumericLocale {
    locale_t value=newlocale(LC_NUMERIC_MASK,"C",nullptr);
    NumericLocale() {
        if (!value) throw std::runtime_error("cannot create C numeric locale");
    }
    ~NumericLocale() { freelocale(value); }
};

template<typename T, typename Parse>
ParsedNumber<T> parse(const char* text, Parse fn) {
    // Do not change the process-global locale or consult the user's settings.
    static const NumericLocale locale;
    char* end=nullptr;
    auto saved=errno;
    errno=0;
    const auto value=fn(text,&end,locale.value);
    const bool range=errno==ERANGE;
    errno=saved;
    return {value,static_cast<std::size_t>(end-text),range};
}
} // namespace

ParsedNumber<float> parse_float(const char* text) { return parse<float>(text,strtof_l); }
ParsedNumber<double> parse_double(const char* text) { return parse<double>(text,strtod_l); }
} // namespace transmute::win64::host
