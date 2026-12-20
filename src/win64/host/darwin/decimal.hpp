#pragma once

#include <cstddef>

namespace transmute::win64::host {

// Parse a NUL-terminated host buffer in the C locale and current rounding mode.
// Direct conversion to the requested precision avoids double rounding.
template<typename T> struct ParsedNumber {
    T value;
    std::size_t consumed;
    bool out_of_range;
};
ParsedNumber<float> parse_float(const char* text);
ParsedNumber<double> parse_double(const char* text);

} // namespace transmute::win64::host
