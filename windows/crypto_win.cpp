// Windows crypto primitives. X25519 / ChaCha20-Poly1305 come from Monocypher:
// the built-in CNG only has ChaCha20-Poly1305 from Windows 11 on.
#include "../Sources/CAudioCore/include/flowcore.h"
#include "third_party/monocypher.h"
#include <cstring>
#include <vector>
#ifdef _WIN32
#include <windows.h>
#include <bcrypt.h>
static void w_random(uint8_t *o, size_t n) {
    if (BCryptGenRandom(nullptr, o, (ULONG)n, BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) abort(); // cannot run safely without randomness
}
static void w_sha256(const uint8_t *in, size_t n, uint8_t out[32]) {
    if (BCryptHash(BCRYPT_SHA256_ALG_HANDLE, nullptr, 0, (PUCHAR)in, (ULONG)n, out, 32) != 0) abort();
}
static void hmac(const uint8_t *k, size_t kn, const uint8_t *in, size_t n, uint8_t out[32]) {
    if (BCryptHash(BCRYPT_HMAC_SHA256_ALG_HANDLE, (PUCHAR)k, (ULONG)kn, (PUCHAR)in, (ULONG)n, out, 32) != 0) abort();
}
#else // lets the same construction be checked on a Mac
#include <CommonCrypto/CommonCrypto.h>
#include <cstdlib>
static void w_random(uint8_t *o, size_t n) { arc4random_buf(o, n); }
static void w_sha256(const uint8_t *in, size_t n, uint8_t out[32]) { CC_SHA256(in, (CC_LONG)n, out); }
static void hmac(const uint8_t *k, size_t kn, const uint8_t *in, size_t n, uint8_t out[32]) { CCHmac(kCCHmacAlgSHA256, k, kn, in, n, out); }
#endif

static void w_hkdf(const uint8_t *ikm, size_t ikm_n, const uint8_t *salt, size_t salt_n, const uint8_t *info, size_t info_n, uint8_t out[32]) {
    uint8_t prk[32];
    hmac(salt, salt_n, ikm, ikm_n, prk);
    std::vector<uint8_t> b(info, info + info_n);
    b.push_back(1); // 32 bytes of output need only one expand round
    hmac(prk, 32, b.data(), b.size(), out);
    crypto_wipe(prk, 32);
}
static bool w_keypair(uint8_t priv[32], uint8_t pub[32]) { w_random(priv, 32); crypto_x25519_public_key(pub, priv); return true; }
static bool w_x25519(const uint8_t priv[32], const uint8_t pub[32], uint8_t out[32]) {
    static const uint8_t zero[32] = {0};
    crypto_x25519(out, priv, pub);
    return crypto_verify32(out, zero) != 0; // reject low-order points
}

// RFC 8439 AEAD
static void tag_of(const uint8_t key[32], const uint8_t nonce[12], const uint8_t *aad, size_t aad_n, const uint8_t *ct, size_t n, uint8_t tag[16]) {
    static const uint8_t zero[16] = {0};
    uint8_t otk[64] = {0}, len[16];
    crypto_chacha20_ietf(otk, otk, 64, key, nonce, 0);
    uint64_t a = aad_n, c = n;
    memcpy(len, &a, 8); memcpy(len + 8, &c, 8);
    crypto_poly1305_ctx p;
    crypto_poly1305_init(&p, otk);
    crypto_poly1305_update(&p, aad, aad_n);
    crypto_poly1305_update(&p, zero, (16 - aad_n % 16) % 16);
    crypto_poly1305_update(&p, ct, n);
    crypto_poly1305_update(&p, zero, (16 - n % 16) % 16);
    crypto_poly1305_update(&p, len, 16);
    crypto_poly1305_final(&p, tag);
    crypto_wipe(otk, 64);
}
static bool w_seal(const uint8_t key[32], const uint8_t nonce[12], const uint8_t *aad, size_t aad_n, const uint8_t *in, size_t n, uint8_t *out) {
    crypto_chacha20_ietf(out, in, n, key, nonce, 1);
    tag_of(key, nonce, aad, aad_n, out, n, out + n);
    return true;
}
static bool w_open(const uint8_t key[32], const uint8_t nonce[12], const uint8_t *aad, size_t aad_n, const uint8_t *in, size_t n, uint8_t *out) {
    if (n < 16) return false;
    uint8_t tag[16];
    tag_of(key, nonce, aad, aad_n, in, n - 16, tag);
    if (crypto_verify16(tag, in + n - 16) != 0) return false;
    crypto_chacha20_ietf(out, in, n - 16, key, nonce, 1);
    return true;
}

void fill_crypto(fc_platform *p) {
    p->random = w_random; p->sha256 = w_sha256; p->hkdf = w_hkdf;
    p->x25519_keypair = w_keypair; p->x25519 = w_x25519; p->seal = w_seal; p->open = w_open;
}
