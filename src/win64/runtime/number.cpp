#include "win64/runtime/number.hpp"
#include "win64/host/darwin/random.hpp"

#include <algorithm>
#include <array>
#include <bit>

namespace transmute::win64::crypto {

Number::Number(std::uint64_t value) : digits_{std::uint32_t(value),std::uint32_t(value >> 32)} { trim(); }
Number Number::from(View bytes) {
    Number result;
    result.digits_.assign((bytes.size()+3)/4,0);
    for (std::size_t i = 0; i < bytes.size(); ++i)
        result.digits_[i/4] |= std::uint32_t(bytes[bytes.size()-1-i]) << i%4*8;
    result.trim();
    return result;
}
Number Number::random(unsigned bits) {
    Bytes bytes((bits+7)/8);
    host::random_bytes(std::as_writable_bytes(std::span(bytes)));
    if (bits%8) bytes[0] &= 0xff >> (8-bits%8);
    return from(bytes);
}
Number Number::random_below(const Number& limit) {
    for (;;) if (auto value = random(limit.bits()); !value.zero() && value < limit) return value;
}
Bytes Number::bytes(std::size_t size) const {
    Bytes result(std::max<std::size_t>(size,(bits()+7)/8));
    for (std::size_t i = 0; i < result.size() && i/4 < digits_.size(); ++i)
        result[result.size()-1-i] = std::uint8_t(digits_[i/4] >> i%4*8);
    return result;
}
Bytes Number::little(std::size_t size) const {
    auto result = bytes(size);
    std::ranges::reverse(result);
    return result;
}
unsigned Number::bits() const { return digits_.empty() ? 0 : unsigned(digits_.size()*32)-std::countl_zero(digits_.back()); }
bool Number::bit(unsigned i) const { return i/32 < digits_.size() && digits_[i/32] >> i%32 & 1; }
void Number::set_bit(unsigned i) {
    if (digits_.size() <= i/32) digits_.resize(i/32+1);
    digits_[i/32] |= 1u << i%32;
}
std::uint32_t Number::remainder(std::uint32_t divisor) const {
    std::uint64_t rest = 0;
    for (auto i = digits_.size(); i--;) rest = (rest << 32 | digits_[i])%divisor;
    return std::uint32_t(rest);
}
std::strong_ordering operator<=>(const Number& a, const Number& b) {
    if (const auto order = a.digits_.size() <=> b.digits_.size(); order != 0) return order;
    for (auto i = a.digits_.size(); i--;)
        if (const auto order = a.digits_[i] <=> b.digits_[i]; order != 0) return order;
    return std::strong_ordering::equal;
}
Number operator+(const Number& a, const Number& b) {
    Number result;
    std::uint64_t carry = 0;
    for (std::size_t i = 0; i < std::max(a.digits_.size(),b.digits_.size()) || carry; ++i) {
        if (i < a.digits_.size()) carry += a.digits_[i];
        if (i < b.digits_.size()) carry += b.digits_[i];
        result.digits_.push_back(std::uint32_t(carry));
        carry >>= 32;
    }
    result.trim();
    return result;
}
Number operator-(const Number& a, const Number& b) {
    Number result = a;
    std::int64_t borrow = 0;
    for (std::size_t i = 0; i < result.digits_.size(); ++i) {
        borrow += std::int64_t(result.digits_[i])-(i < b.digits_.size() ? b.digits_[i] : 0);
        result.digits_[i] = std::uint32_t(borrow);
        borrow >>= 32;
    }
    result.trim();
    return result;
}
Number operator*(const Number& a, const Number& b) {
    Number result;
    result.digits_.assign(a.digits_.size()+b.digits_.size(),0);
    for (std::size_t i = 0; i < a.digits_.size(); ++i) {
        std::uint64_t carry = 0;
        for (std::size_t j = 0; j < b.digits_.size(); ++j) {
            carry += std::uint64_t(a.digits_[i])*b.digits_[j]+result.digits_[i+j];
            result.digits_[i+j] = std::uint32_t(carry);
            carry >>= 32;
        }
        result.digits_[i+b.digits_.size()] = std::uint32_t(carry);
    }
    result.trim();
    return result;
}
Number Number::shifted_left(unsigned n) const {
    if (zero()) return {};
    Number result;
    result.digits_.assign(n/32,0);
    std::uint64_t carry = 0;
    for (const auto digit : digits_) {
        carry |= std::uint64_t(digit) << n%32;
        result.digits_.push_back(std::uint32_t(carry));
        carry >>= 32;
    }
    result.digits_.push_back(std::uint32_t(carry));
    result.trim();
    return result;
}
Number Number::shifted_right(unsigned n) const {
    Number result;
    for (std::size_t i = n/32; i < digits_.size(); ++i) {
        const std::uint64_t pair = digits_[i] | (i+1 < digits_.size() ? std::uint64_t(digits_[i+1]) << 32 : 0);
        result.digits_.push_back(std::uint32_t(pair >> n%32));
    }
    result.trim();
    return result;
}
// Long division with 32-bit digits: the divisor is scaled so that its highest
// bit is set, which keeps every estimated digit at most two too large.
void Number::divide(const Number& a, const Number& b, Number& quotient, Number& rest) {
    quotient = {};
    if (a < b) { rest = a; return; }
    const unsigned shift = std::countl_zero(b.digits_.back());
    const auto divisor = b.shifted_left(shift).digits_;
    auto value = a.shifted_left(shift).digits_;
    const auto n = divisor.size();
    value.resize(std::max(value.size(),a.digits_.size())+1);
    const auto count = value.size()-n;
    quotient.digits_.assign(count,0);
    const std::uint64_t high = divisor[n-1], next = n > 1 ? divisor[n-2] : 0;
    for (auto at = count; at--;) {
        const auto top = std::uint64_t(value[at+n]) << 32 | value[at+n-1];
        auto digit = std::min<std::uint64_t>(top/high,0xffffffff), remains = top-digit*high;
        while (remains <= 0xffffffff && digit*next > (remains << 32 | (n > 1 ? value[at+n-2] : 0))) { --digit; remains += high; }
        std::int64_t borrow = 0;
        std::uint64_t carry = 0;
        for (std::size_t i = 0; i < n; ++i) {
            carry += digit*divisor[i];
            borrow += std::int64_t(value[at+i])-std::uint32_t(carry);
            value[at+i] = std::uint32_t(borrow);
            borrow >>= 32;
            carry >>= 32;
        }
        borrow += std::int64_t(value[at+n])-std::int64_t(carry);
        value[at+n] = std::uint32_t(borrow);
        if (borrow < 0) {
            --digit;
            carry = 0;
            for (std::size_t i = 0; i < n; ++i) {
                carry += std::uint64_t(value[at+i])+divisor[i];
                value[at+i] = std::uint32_t(carry);
                carry >>= 32;
            }
            value[at+n] += std::uint32_t(carry);
        }
        quotient.digits_[at] = std::uint32_t(digit);
    }
    quotient.trim();
    Number scaled;
    scaled.digits_.assign(value.begin(),value.begin()+std::ptrdiff_t(n));
    scaled.trim();
    rest = scaled.shifted_right(shift);
}
Number operator/(const Number& a, const Number& b) { Number q, r; Number::divide(a,b,q,r); return q; }
Number operator%(const Number& a, const Number& b) { Number q, r; Number::divide(a,b,q,r); return r; }

// Fixed four-bit windows over Montgomery products of 64-bit digits.
Number power(const Number& base, const Number& exponent, const Number& modulus) {
    if (modulus.bits() < 2) return {};
    if (!modulus.odd()) {
        Number result = 1, square = base%modulus;
        for (unsigned i = 0; i < exponent.bits(); ++i) {
            if (exponent.bit(i)) result = result*square%modulus;
            square = square*square%modulus;
        }
        return result;
    }
    using Wide = unsigned __int128;
    using Digits = std::vector<std::uint64_t>;
    const auto n = (modulus.digits_.size()+1)/2;
    const auto pack = [&](const Number& value) {
        Digits out(n);
        for (std::size_t i = 0; i < value.digits_.size(); ++i) out[i/2] |= std::uint64_t(value.digits_[i]) << i%2*32;
        return out;
    };
    const auto m = pack(modulus);
    std::uint64_t negative = 1; // -1/m mod 2^64
    for (int i = 0; i < 6; ++i) negative *= 2-m[0]*negative;
    negative = 0-negative;
    Digits t(n+2);
    const auto product = [&](const Digits& a, const Digits& b, Digits& out) {
        std::ranges::fill(t,0);
        for (std::size_t i = 0; i < n; ++i) {
            Wide carry = 0;
            for (std::size_t j = 0; j < n; ++j) {
                carry += Wide(a[j])*b[i]+t[j];
                t[j] = std::uint64_t(carry);
                carry >>= 64;
            }
            carry += t[n];
            t[n] = std::uint64_t(carry);
            t[n+1] = std::uint64_t(carry >> 64);
            const auto q = t[0]*negative;
            carry = (Wide(q)*m[0]+t[0]) >> 64;
            for (std::size_t j = 1; j < n; ++j) {
                carry += Wide(q)*m[j]+t[j];
                t[j-1] = std::uint64_t(carry);
                carry >>= 64;
            }
            carry += t[n];
            t[n-1] = std::uint64_t(carry);
            t[n] = t[n+1]+std::uint64_t(carry >> 64);
        }
        // Subtract the modulus once when the value reaches it.
        std::uint64_t borrow = 0;
        for (std::size_t j = 0; j < n; ++j) {
            const auto difference = Wide(t[j])-m[j]-borrow;
            out[j] = std::uint64_t(difference);
            borrow = std::uint64_t(difference >> 64) & 1;
        }
        const auto keep = 0-std::uint64_t(borrow > t[n]);
        for (std::size_t j = 0; j < n; ++j) out[j] = (out[j] & ~keep) | (t[j] & keep);
    };
    const auto scale = unsigned(n*64);
    std::array<Digits,16> table;
    Number one = 1;
    table[0] = pack(one.shifted_left(scale)%modulus);
    table[1] = pack((base%modulus).shifted_left(scale)%modulus);
    for (int i = 2; i < 16; ++i) { table[i].resize(n); product(table[i-1],table[1],table[i]); }
    Digits result = table[0], picked(n);
    for (auto window = (exponent.bits()+3)/4; window--;) {
        for (int i = 0; i < 4; ++i) product(result,result,result);
        const unsigned digit = exponent.bit(4*window) | exponent.bit(4*window+1) << 1 |
                               exponent.bit(4*window+2) << 2 | exponent.bit(4*window+3) << 3;
        std::ranges::fill(picked,0);
        for (unsigned i = 0; i < 16; ++i) { // read every entry: the digit is secret
            const auto mask = 0-std::uint64_t(i == digit);
            for (std::size_t j = 0; j < n; ++j) picked[j] |= table[i][j] & mask;
        }
        product(result,picked,result);
    }
    Digits unit(n);
    unit[0] = 1;
    product(result,unit,result);
    Number out;
    for (const auto digit : result) { out.digits_.push_back(std::uint32_t(digit)); out.digits_.push_back(std::uint32_t(digit >> 32)); }
    out.trim();
    return out;
}
Number inverse(const Number& value, const Number& modulus) {
    // Extended Euclid; the coefficients alternate in sign.
    Number a = modulus, b = value%modulus, x = 0, y = 1;
    bool negative = false; // sign of y
    while (!b.zero()) {
        const auto q = a/b;
        auto r = a-q*b, z = x+q*y;
        a = std::move(b); b = std::move(r);
        x = std::move(y); y = std::move(z);
        negative = !negative;
    }
    if (a != Number(1)) return {};
    // x belongs to the last step before b became zero.
    return negative ? x%modulus : modulus-x%modulus;
}
bool prime(const Number& value, unsigned rounds) {
    static const auto small = [] {
        std::vector<std::uint32_t> found;
        for (std::uint32_t n = 3; n < 8192; n += 2)
            if (std::ranges::none_of(found,[&](std::uint32_t p) { return p*p <= n && n%p == 0; })) found.push_back(n);
        return found;
    }();
    if (value.bits() < 2) return false;
    if (!value.odd()) return value == Number(2);
    for (const auto p : small) if (!value.remainder(p)) return value == Number(p);
    if (value < Number(8192*8192)) return true;
    const auto less = value-Number(1);
    unsigned twos = 0;
    while (!less.bit(twos)) ++twos;
    const auto odd = less.shifted_right(twos);
    for (unsigned i = 0; i < rounds; ++i) {
        auto x = power(Number::random_below(less-Number(1))+Number(1),odd,value);
        if (x == Number(1) || x == less) continue;
        bool passed = false;
        for (unsigned k = 1; k < twos && !passed; ++k) {
            x = x*x%value;
            passed = x == less;
        }
        if (!passed) return false;
    }
    return true;
}
Number random_prime(unsigned bits) {
    for (;;) {
        auto value = Number::random(bits);
        value.set_bit(bits-1);
        value.set_bit(bits-2);
        value.set_bit(0);
        for (int i = 0; i < 512 && value.bits() == bits; ++i, value = value+Number(2))
            if (prime(value)) return value;
    }
}

} // namespace transmute::win64::crypto
