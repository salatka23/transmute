#pragma once

// Non-negative integers of any size, for RSA, Diffie-Hellman and DSA keys.
#include "win64/host/darwin/crypto.hpp"

#include <compare>

namespace transmute::win64::crypto {

class Number {
public:
    Number(std::uint64_t value = 0);
    static Number from(View big_endian);
    static Number random(unsigned bits);        // below 2^bits
    static Number random_below(const Number& limit); // 1 <= result < limit
    Bytes bytes(std::size_t size = 0) const;    // big-endian, at least `size` bytes
    Bytes little(std::size_t size) const;
    unsigned bits() const;
    bool bit(unsigned index) const;
    void set_bit(unsigned index);
    bool zero() const { return digits_.empty(); }
    bool odd() const { return bit(0); }
    std::uint32_t remainder(std::uint32_t divisor) const;

    friend std::strong_ordering operator<=>(const Number& a, const Number& b);
    friend bool operator==(const Number& a, const Number& b) { return a.digits_ == b.digits_; }
    friend Number operator+(const Number& a, const Number& b);
    friend Number operator-(const Number& a, const Number& b); // needs a >= b
    friend Number operator*(const Number& a, const Number& b);
    friend Number operator/(const Number& a, const Number& b);
    friend Number operator%(const Number& a, const Number& b);
    Number shifted_left(unsigned bits) const;
    Number shifted_right(unsigned bits) const;

private:
    static void divide(const Number& a, const Number& b, Number& quotient, Number& rest);
    void trim() { while (!digits_.empty() && !digits_.back()) digits_.pop_back(); }
    std::vector<std::uint32_t> digits_; // least significant first, no leading zero
    friend Number power(const Number&, const Number&, const Number&);
};

Number power(const Number& base, const Number& exponent, const Number& modulus);
Number inverse(const Number& value, const Number& modulus); // zero when there is none
bool prime(const Number& value, unsigned rounds = 32);
Number random_prime(unsigned bits); // with its two highest bits set

} // namespace transmute::win64::crypto
