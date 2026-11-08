#pragma once
// TribesNext's native connect handshake (t2launch t2_hook.c "Native TribesNext handshake"). A QoL server
// authenticates an account in the connection itself: the client's challenge request carries a marker, a nonce,
// the server's address and an account blob; the server answers with a challenge encrypted to the account key; the
// client decrypts it, finds its nonce, and returns 40 bytes of the plain text in its connect request.
#include "won/bignum.h"
#include "won/tribesnext.h"

namespace won {

constexpr uint8_t kNativeAuthMarker = 0x54;
constexpr size_t kNativeAuthSignatureBytes = 512;
constexpr size_t kNativeAuthBlobMin = 0x218, kNativeAuthBlobMax = 0x400;  // the lengths a server accepts

// The account blob: "name\tguid\tlen(E)\tlen(N)+1\t", E, a zero byte and N (the zero ends the server's tab
// tokenizer before N), then the certificate signature as 512 bytes. Empty when the certificate is unusable.
Bytes nativeAuthBlob(const AccountCertificate& certificate);

// The first nonzero position of `plain` holding the nonce with 64 bytes left; those 64 bytes go to `block`.
bool nativeAuthFindBlock(const Bytes& plain, const uint8_t nonce[8], uint8_t block[64]);

// Decrypts a server's challenge with the account key and finds the nonce block (64 bytes) in it.
bool nativeAuthAnswer(const AccountCredentials& credentials, const Bytes& cipher, const uint8_t nonce[8], uint8_t block[64]);

// The unlocked TribesNext account the script handlers hold (hook_tn_unlock), if any.
bool tribesnextUnlockedAccount(AccountCredentials& out);

}  // namespace won
