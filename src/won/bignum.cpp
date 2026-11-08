#include "won/bignum.h"

#include "won/hash.h"

#include <algorithm>

namespace won {

BigInt::BigInt(uint64_t v) {
    if (v) d.push_back((uint32_t)v);
    if (v >> 32) d.push_back((uint32_t)(v >> 32));
}

void BigInt::trim() {
    while (!d.empty() && d.back() == 0) d.pop_back();
}

BigInt BigInt::fromBytesBE(const uint8_t* p, size_t n) {
    BigInt r;
    r.d.assign((n + 3) / 4, 0);
    for (size_t i = 0; i < n; ++i) {
        size_t pos = n - 1 - i;  // little-endian byte index
        r.d[pos / 4] |= (uint32_t)p[i] << (8 * (pos % 4));
    }
    r.trim();
    return r;
}
BigInt BigInt::fromBytesBE(const Bytes& b) { return fromBytesBE(b.data(), b.size()); }

BigInt BigInt::fromHex(const std::string& s) {
    std::string t = s;
    if (t.size() % 2) t.insert(t.begin(), '0');
    return fromBytesBE(hexDecode(t));
}

BigInt BigInt::fromDecimal(const std::string& s) {
    BigInt r;
    for (char c : s) {
        if (c < '0' || c > '9') throw WonError("bad decimal digit");
        r = r * BigInt(10) + BigInt((uint64_t)(c - '0'));
    }
    return r;
}

Bytes BigInt::toBytesBE(size_t width) const {
    size_t n = (bitLength() + 7) / 8;
    if (width && n > width) throw WonError("integer does not fit in width");
    size_t out = width ? width : std::max<size_t>(n, 1);
    Bytes b(out, 0);
    for (size_t i = 0; i < n; ++i) b[out - 1 - i] = (uint8_t)(d[i / 4] >> (8 * (i % 4)));
    return b;
}

std::string BigInt::toHex() const {
    if (isZero()) return "0";
    std::string h = hexEncode(toBytesBE());
    size_t nz = h.find_first_not_of('0');
    return h.substr(nz);
}

size_t BigInt::bitLength() const {
    if (d.empty()) return 0;
    uint32_t top = d.back();
    size_t bits = 0;
    while (top) { ++bits; top >>= 1; }
    return (d.size() - 1) * 32 + bits;
}

uint64_t BigInt::low64() const {
    uint64_t v = 0;
    if (!d.empty()) v |= d[0];
    if (d.size() > 1) v |= (uint64_t)d[1] << 32;
    return v;
}

int compare(const BigInt& a, const BigInt& b) {
    if (a.d.size() != b.d.size()) return a.d.size() < b.d.size() ? -1 : 1;
    for (size_t i = a.d.size(); i-- > 0;)
        if (a.d[i] != b.d[i]) return a.d[i] < b.d[i] ? -1 : 1;
    return 0;
}

BigInt operator+(const BigInt& a, const BigInt& b) {
    BigInt r;
    size_t n = std::max(a.d.size(), b.d.size());
    r.d.resize(n + 1);
    uint64_t carry = 0;
    for (size_t i = 0; i < n; ++i) {
        uint64_t s = carry + (i < a.d.size() ? a.d[i] : 0) + (i < b.d.size() ? b.d[i] : 0);
        r.d[i] = (uint32_t)s;
        carry = s >> 32;
    }
    r.d[n] = (uint32_t)carry;
    r.trim();
    return r;
}

BigInt operator-(const BigInt& a, const BigInt& b) {
    if (compare(a, b) < 0) throw WonError("negative BigInt result");
    BigInt r;
    r.d.resize(a.d.size());
    int64_t borrow = 0;
    for (size_t i = 0; i < a.d.size(); ++i) {
        int64_t s = (int64_t)a.d[i] - (i < b.d.size() ? b.d[i] : 0) - borrow;
        borrow = s < 0;
        if (s < 0) s += (int64_t)1 << 32;
        r.d[i] = (uint32_t)s;
    }
    r.trim();
    return r;
}

BigInt operator*(const BigInt& a, const BigInt& b) {
    if (a.isZero() || b.isZero()) return BigInt();
    BigInt r;
    r.d.assign(a.d.size() + b.d.size(), 0);
    for (size_t i = 0; i < a.d.size(); ++i) {
        uint64_t carry = 0;
        for (size_t j = 0; j < b.d.size(); ++j) {
            uint64_t t = (uint64_t)a.d[i] * b.d[j] + r.d[i + j] + carry;
            r.d[i + j] = (uint32_t)t;
            carry = t >> 32;
        }
        r.d[i + b.d.size()] = (uint32_t)carry;
    }
    r.trim();
    return r;
}

BigInt BigInt::operator>>(size_t n) const {
    size_t limbs = n / 32, bits = n % 32;
    if (limbs >= d.size()) return BigInt();
    BigInt r;
    r.d.assign(d.size() - limbs, 0);
    for (size_t i = 0; i < r.d.size(); ++i) {
        uint64_t v = d[i + limbs];
        if (i + limbs + 1 < d.size()) v |= (uint64_t)d[i + limbs + 1] << 32;
        r.d[i] = (uint32_t)(v >> bits);
    }
    r.trim();
    return r;
}

BigInt BigInt::operator<<(size_t n) const {
    if (isZero()) return BigInt();
    size_t limbs = n / 32, bits = n % 32;
    BigInt r;
    r.d.assign(d.size() + limbs + 1, 0);
    for (size_t i = 0; i < d.size(); ++i) {
        uint64_t v = (uint64_t)d[i] << bits;
        r.d[i + limbs] |= (uint32_t)v;
        r.d[i + limbs + 1] |= (uint32_t)(v >> 32);
    }
    r.trim();
    return r;
}

void BigInt::divmod(const BigInt& a, const BigInt& b, BigInt& q, BigInt& r) {
    if (b.isZero()) throw WonError("division by zero");
    if (compare(a, b) < 0) {
        q = BigInt();
        r = a;
        return;
    }
    if (b.d.size() == 1) {
        BigInt quo;
        quo.d.assign(a.d.size(), 0);
        uint64_t rem = 0;
        for (size_t i = a.d.size(); i-- > 0;) {
            uint64_t cur = (rem << 32) | a.d[i];
            quo.d[i] = (uint32_t)(cur / b.d[0]);
            rem = cur % b.d[0];
        }
        quo.trim();
        q = quo;
        r = BigInt(rem);
        return;
    }
    // Knuth algorithm D.
    const size_t n = b.d.size(), m = a.d.size() - n;
    int s = 0;
    for (uint32_t t = b.d.back(); !(t & 0x80000000u); t <<= 1) ++s;
    BigInt vb = b << s, ua = a << s;
    std::vector<uint32_t> v = vb.d, u = ua.d;
    v.resize(n, 0);
    u.resize(a.d.size() + 1, 0);
    std::vector<uint32_t> quo(m + 1, 0);
    const uint64_t base = (uint64_t)1 << 32;
    for (size_t j = m + 1; j-- > 0;) {
        uint64_t num = ((uint64_t)u[j + n] << 32) | u[j + n - 1];
        uint64_t qhat = num / v[n - 1], rhat = num % v[n - 1];
        while (qhat >= base || qhat * v[n - 2] > ((rhat << 32) | u[j + n - 2])) {
            --qhat;
            rhat += v[n - 1];
            if (rhat >= base) break;
        }
        int64_t borrow = 0;
        uint64_t carry = 0;
        for (size_t i = 0; i < n; ++i) {
            uint64_t p = qhat * v[i] + carry;
            carry = p >> 32;
            int64_t t = (int64_t)u[i + j] - borrow - (int64_t)(p & 0xffffffffu);
            borrow = t < 0;
            u[i + j] = (uint32_t)t;
        }
        int64_t t = (int64_t)u[j + n] - borrow - (int64_t)carry;
        u[j + n] = (uint32_t)t;
        if (t < 0) {  // qhat was one too large: add the divisor back
            --qhat;
            uint64_t c = 0;
            for (size_t i = 0; i < n; ++i) {
                uint64_t x = (uint64_t)u[i + j] + v[i] + c;
                u[i + j] = (uint32_t)x;
                c = x >> 32;
            }
            u[j + n] += (uint32_t)c;
        }
        quo[j] = (uint32_t)qhat;
    }
    BigInt qq, rr;
    qq.d = quo;
    qq.trim();
    u.resize(n);
    rr.d = u;
    rr.trim();
    q = qq;
    r = rr >> s;
}

BigInt operator/(const BigInt& a, const BigInt& b) {
    BigInt q, r;
    BigInt::divmod(a, b, q, r);
    return q;
}
BigInt operator%(const BigInt& a, const BigInt& b) {
    BigInt q, r;
    BigInt::divmod(a, b, q, r);
    return r;
}

BigInt BigInt::subMod(const BigInt& a, const BigInt& b, const BigInt& m) {
    BigInt x = a % m, y = b % m;
    return compare(x, y) >= 0 ? x - y : x + m - y;
}

BigInt BigInt::mulMod(const BigInt& a, const BigInt& b, const BigInt& m) { return (a * b) % m; }

BigInt BigInt::powMod(const BigInt& base, const BigInt& exp, const BigInt& m) {
    if (m.isZero()) throw WonError("modulus is zero");
    BigInt result(1);
    result = result % m;
    BigInt b = base % m;
    for (size_t i = exp.bitLength(); i-- > 0;) {
        result = mulMod(result, result, m);
        if (exp.bit(i)) result = mulMod(result, b, m);
    }
    return result;
}

BigInt BigInt::invMod(const BigInt& a, const BigInt& m) {
    // Extended Euclid tracking the coefficient of a modulo m.
    BigInt r0 = m, r1 = a % m, t0(0), t1(1);
    while (!r1.isZero()) {
        BigInt q, rem;
        divmod(r0, r1, q, rem);
        // t2 = t0 - q*t1 (mod m)
        BigInt t2 = subMod(t0, mulMod(q, t1, m), m);
        r0 = r1;
        r1 = rem;
        t0 = t1;
        t1 = t2;
    }
    if (r0 != BigInt(1)) throw WonError("no modular inverse");
    return t0;
}

BigInt BigInt::randomBelow(const BigInt& bound) {
    if (bound.isZero()) throw WonError("empty random range");
    const size_t bits = bound.bitLength(), bytes = (bits + 7) / 8;
    for (;;) {
        Bytes raw = randomBytes(bytes);
        if (bits % 8) raw[0] &= (uint8_t)(0xff >> (8 - bits % 8));
        BigInt v = fromBytesBE(raw);
        if (v < bound) return v;
    }
}

bool BigInt::isProbablePrime(int rounds) const {
    static const uint32_t small[] = {2,  3,  5,  7,  11, 13, 17, 19, 23, 29, 31, 37,
                                     41, 43, 47, 53, 59, 61, 67, 71, 73, 79, 83, 89, 97};
    if (compare(*this, BigInt(2)) < 0) return false;
    for (uint32_t p : small) {
        if (*this == BigInt(p)) return true;
        if ((*this % BigInt(p)).isZero()) return false;
    }
    BigInt nm1 = *this - BigInt(1), dd = nm1;
    size_t s = 0;
    while (!dd.isOdd()) { dd = dd >> 1; ++s; }
    auto witness = [&](const BigInt& a) {
        BigInt x = powMod(a, dd, *this);
        if (x == BigInt(1) || x == nm1) return true;
        for (size_t i = 1; i < s; ++i) {
            x = mulMod(x, x, *this);
            if (x == nm1) return true;
        }
        return false;
    };
    for (uint32_t p : {2u, 3u, 5u, 7u, 11u, 13u, 17u, 19u, 23u, 29u, 31u, 37u})
        if (!witness(BigInt(p))) return false;
    for (int i = 0; i < rounds; ++i) {
        BigInt a = randomBelow(nm1 - BigInt(3)) + BigInt(2);
        if (!witness(a)) return false;
    }
    return true;
}

BigInt BigInt::randomPrime(size_t bits) {
    if (bits < 8) throw WonError("prime too small");
    for (;;) {
        Bytes raw = randomBytes((bits + 7) / 8);
        if (bits % 8) raw[0] &= (uint8_t)(0xff >> (8 - bits % 8));
        raw[0] |= (uint8_t)(1u << ((bits - 1) % 8));  // exact bit length
        raw.back() |= 1;                              // odd
        BigInt c = fromBytesBE(raw);
        if (c.isProbablePrime()) return c;
    }
}

}  // namespace won
