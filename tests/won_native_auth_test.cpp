// TribesNext's native connect handshake: the account blob a challenge request carries, and the answer to the
// server's challenge (a server encrypts the nonce block to the account key; the client decrypts and finds it).
#include "won/tribesnext_native.h"

#include <cstdio>
#include <cstring>

using namespace won;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c); return 1; } } while (0)

int main() {
    AccountKey key = generateAccountKey(768);
    AccountCredentials account;
    account.certificate.username = "Tester";
    account.certificate.guid = 4242;
    account.certificate.exponent = BigInt(3);
    account.certificate.modulus = key.modulus;
    account.certificate.signature = BigInt::fromHex(std::string(256, 'a') + "1");
    account.privateExponent = key.privateExponent;

    // The blob: "name\tguid\tlen(E)\tlen(N)+1\t", E, a zero, N, then the 512-byte signature.
    Bytes blob = nativeAuthBlob(account.certificate);
    CHECK(!blob.empty());
    const std::string header = "Tester\t4242\t1\t97\t";
    CHECK(std::string(blob.begin(), blob.begin() + header.size()) == header);
    CHECK(blob[header.size()] == 3 && blob[header.size() + 1] == 0);
    CHECK(blob.size() == header.size() + 1 + 1 + 96 + 512);
    CHECK(Bytes(blob.begin() + header.size() + 2, blob.begin() + header.size() + 98) == key.modulus.toBytesBE());
    CHECK(blob.size() >= kNativeAuthBlobMin && blob.size() <= kNativeAuthBlobMax);
    // The signature is left-padded to 512 bytes and ends the blob.
    CHECK(Bytes(blob.end() - 512, blob.end()) == account.certificate.signature.toBytesBE(512));
    // A certificate without a usable GUID has no blob.
    AccountCertificate bad = account.certificate;
    bad.guid = 0;
    CHECK(nativeAuthBlob(bad).empty());
    bad = account.certificate;
    bad.guid = 0x80000000ull;
    CHECK(nativeAuthBlob(bad).empty());

    // The server's challenge: leading zeros, then the client's nonce and 56 more bytes, encrypted to the key.
    uint8_t nonce[8] = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88};
    Bytes plain(96, 0);
    for (int i = 0; i < 8; ++i) plain[4 + i] = nonce[i];
    for (int i = 8; i < 64; ++i) plain[4 + i] = (uint8_t)(i * 7 + 1);
    const Bytes cipher = BigInt::powMod(BigInt::fromBytesBE(plain), BigInt(3), key.modulus).toBytesBE(96);
    uint8_t block[64] = {};
    CHECK(nativeAuthAnswer(account, cipher, nonce, block));
    CHECK(memcmp(block, plain.data() + 4, 64) == 0);
    // A challenge that does not hold our nonce is refused, as is one that is too short or too long.
    uint8_t other[8] = {9, 9, 9, 9, 9, 9, 9, 9};
    CHECK(!nativeAuthAnswer(account, cipher, other, block));
    CHECK(!nativeAuthAnswer(account, Bytes(32, 1), nonce, block));
    CHECK(!nativeAuthAnswer(account, Bytes(100, 1), nonce, block));

    printf("won native auth ok\n");
    return 0;
}
