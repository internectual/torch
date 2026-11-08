#pragma once
// Unsigned arbitrary-precision integer for the WON emulator's ElGamal / NR
// signature / RSA arithmetic (128..2048-bit moduli). Straightforward 32-bit
// limbs with Knuth division; no constant-time guarantees.
#include "won/bytes.h"

namespace won {

class BigInt {
public:
    BigInt() = default;
    BigInt(uint64_t v);  // NOLINT: implicit for literals

    static BigInt fromBytesBE(const Bytes& b);
    static BigInt fromBytesBE(const uint8_t* p, size_t n);
    static BigInt fromHex(const std::string& s);
    static BigInt fromDecimal(const std::string& s);
    // Uniform in [0, bound).
    static BigInt randomBelow(const BigInt& bound);

    // Big-endian; with width, left-padded (throws if the value does not fit).
    Bytes toBytesBE(size_t width = 0) const;
    std::string toHex() const;  // lowercase, no leading zeros ("0" for zero)

    bool isZero() const { return d.empty(); }
    bool isOdd() const { return !d.empty() && (d[0] & 1); }
    size_t bitLength() const;
    bool bit(size_t i) const { return i / 32 < d.size() && ((d[i / 32] >> (i % 32)) & 1); }
    uint64_t low64() const;

    friend int compare(const BigInt& a, const BigInt& b);
    friend bool operator==(const BigInt& a, const BigInt& b) { return a.d == b.d; }
    friend bool operator!=(const BigInt& a, const BigInt& b) { return a.d != b.d; }
    friend bool operator<(const BigInt& a, const BigInt& b) { return compare(a, b) < 0; }
    friend bool operator<=(const BigInt& a, const BigInt& b) { return compare(a, b) <= 0; }
    friend bool operator>(const BigInt& a, const BigInt& b) { return compare(a, b) > 0; }
    friend bool operator>=(const BigInt& a, const BigInt& b) { return compare(a, b) >= 0; }

    friend BigInt operator+(const BigInt& a, const BigInt& b);
    friend BigInt operator-(const BigInt& a, const BigInt& b);  // requires a >= b
    friend BigInt operator*(const BigInt& a, const BigInt& b);
    friend BigInt operator/(const BigInt& a, const BigInt& b);
    friend BigInt operator%(const BigInt& a, const BigInt& b);
    BigInt operator>>(size_t n) const;
    BigInt operator<<(size_t n) const;

    static void divmod(const BigInt& a, const BigInt& b, BigInt& q, BigInt& r);
    // (a - b) mod m for a, b already reduced or not.
    static BigInt subMod(const BigInt& a, const BigInt& b, const BigInt& m);
    static BigInt mulMod(const BigInt& a, const BigInt& b, const BigInt& m);
    static BigInt powMod(const BigInt& base, const BigInt& exp, const BigInt& m);
    // Multiplicative inverse mod m (m > 1, gcd 1); throws WonError otherwise.
    static BigInt invMod(const BigInt& a, const BigInt& m);
    // Miller-Rabin with the first small primes plus `rounds` random bases.
    bool isProbablePrime(int rounds = 24) const;
    static BigInt randomPrime(size_t bits);

private:
    std::vector<uint32_t> d;  // little-endian limbs, no leading zeros
    void trim();
};

}  // namespace won
