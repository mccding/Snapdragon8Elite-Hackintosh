// SPDX-License-Identifier: BSD-2-Clause-Patent
// piano-wifi-supplicant: the user-space side of PianoWifi's 802.1X/SAE port (docs/drivers/wifi.md section 13.7): WPA2-Personal
// (IEEE 802.11-2020 section 12.7) and WPA3-Personal SAE Group 19 H2E / H&P (section 12.4 + RFC 9380 SSWU + PMF BIP-CMAC-128)
// over the kernel control socket com.unixnu.driver.PianoWifi.8021x (PianoWifiNet.h is the whole contract).
//
//   piano-wifi-supplicant [--profile FILE] [--once]   run as root (a LaunchDaemon); FILE defaults to the root-only join profile
//   piano-wifi-supplicant --self-test                 crypto against RFC/IEEE vectors and end-to-end SAE + 4-way tests
//
// Logged (syslog, facility daemon, and stderr): states, message numbers, lengths and results only; never the network's name,
// a passphrase, a key, a nonce or an address.
#include <CommonCrypto/CommonCrypto.h>
#include <CommonCrypto/CommonKeyDerivation.h>
#include <CommonCrypto/CommonSymmetricKeywrap.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/kern_control.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sys_domain.h>
#include <sys/time.h>
#include <syslog.h>
#include <unistd.h>

#include "../../../drivers/PianoWifi/PianoWifiNet.h"
#include "../../../drivers/PianoWifi/WifiProfile.h"

#define DEFAULT_PROFILE PIANO_WIFI_PROFILE_PATH

static bool gSyslog;

static void say(const char *fmt, ...)
{
  va_list ap;
  va_start(ap, fmt);
  char line[512];
  vsnprintf(line, sizeof line, fmt, ap);
  va_end(ap);
  fprintf(stderr, "piano-wifi-supplicant: %s\n", line);
  if (gSyslog) syslog(LOG_NOTICE, "%s", line);
}

static void wipe(void *p, size_t n)
{
  volatile uint8_t *v = p;
  while (n--) *v++ = 0;
}

static int ct_memcmp(const void *a, const void *b, size_t n)
{
  const uint8_t *pa = a, *pb = b;
  uint8_t d = 0;
  for (size_t i = 0; i < n; i++) d |= pa[i] ^ pb[i];
  return d != 0;
}

static uint16_t le16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static void put_le16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static uint16_t be16(const uint8_t *p) { return (uint16_t)((p[0] << 8) | p[1]); }
static void put_be16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }

static uint64_t le64_of(const uint8_t *p)
{
  uint64_t v = 0;
  for (int i = 7; i >= 0; i--) v = (v << 8) | p[i];
  return v;
}

static uint64_t le48_of(const uint8_t *p)
{
  uint64_t v = 0;
  for (int i = 5; i >= 0; i--) v = (v << 8) | p[i];
  return v;
}

// ---------------------------------------------------------------------------------------------------------- symmetric crypto
// PRF-n of IEEE 802.11 12.7.1.2: HMAC-SHA1(K, A || 0 || B || i) for i = 0, 1, ... concatenated, the first `len` bytes.
static void prf_sha1(const uint8_t *key, size_t key_len, const char *label, const uint8_t *data, size_t data_len, uint8_t *out,
                     size_t len)
{
  size_t label_len = strlen(label), done = 0;
  uint8_t buf[256];
  for (uint8_t i = 0; done < len; i++) {
    size_t n = 0;
    memcpy(buf + n, label, label_len); n += label_len;
    buf[n++] = 0;
    memcpy(buf + n, data, data_len); n += data_len;
    buf[n++] = i;
    uint8_t digest[CC_SHA1_DIGEST_LENGTH];
    CCHmac(kCCHmacAlgSHA1, key, key_len, buf, n, digest);
    size_t take = len - done < sizeof digest ? len - done : sizeof digest;
    memcpy(out + done, digest, take);
    done += take;
    wipe(digest, sizeof digest);
  }
  wipe(buf, sizeof buf);
}

// IEEE 802.11 KDF-256: HMAC-SHA256(key, LE16(i) || label || data || LE16(len_bits)), counter i = 1, 2, ...
static void kdf_sha256(const uint8_t *key, size_t key_len, const char *label, const uint8_t *data, size_t data_len, uint8_t *out,
                       size_t out_len)
{
  size_t label_len = strlen(label), done = 0;
  uint8_t ctr[2], len_bits[2], digest[CC_SHA256_DIGEST_LENGTH];
  put_le16(len_bits, (uint16_t)(out_len * 8));
  for (uint16_t i = 1; done < out_len; i++) {
    put_le16(ctr, i);
    CCHmacContext ctx;
    CCHmacInit(&ctx, kCCHmacAlgSHA256, key, key_len);
    CCHmacUpdate(&ctx, ctr, sizeof ctr);
    CCHmacUpdate(&ctx, label, label_len);
    CCHmacUpdate(&ctx, data, data_len);
    CCHmacUpdate(&ctx, len_bits, sizeof len_bits);
    CCHmacFinal(&ctx, digest);
    size_t take = out_len - done < sizeof digest ? out_len - done : sizeof digest;
    memcpy(out + done, digest, take);
    done += take;
    wipe(&ctx, sizeof ctx);
  }
  wipe(digest, sizeof digest);
}

static void hmac_sha256(const uint8_t *key, size_t key_len, const uint8_t *data, size_t data_len, uint8_t out[32])
{
  CCHmac(kCCHmacAlgSHA256, key, key_len, data, data_len, out);
}

// RFC 5869 HKDF-Extract & HKDF-Expand (SHA-256).
static void hkdf_extract_sha256(const uint8_t *salt, size_t salt_len, const uint8_t *ikm, size_t ikm_len, uint8_t prk[32])
{
  uint8_t zeros[32] = {0};
  if (!salt || salt_len == 0) { salt = zeros; salt_len = sizeof zeros; }
  hmac_sha256(salt, salt_len, ikm, ikm_len, prk);
}

static void hkdf_expand_sha256(const uint8_t prk[32], const uint8_t *info, size_t info_len, uint8_t *out, size_t out_len)
{
  uint8_t T[32];
  size_t T_len = 0, done = 0;
  for (uint8_t ctr = 1; done < out_len; ctr++) {
    CCHmacContext ctx;
    CCHmacInit(&ctx, kCCHmacAlgSHA256, prk, 32);
    if (T_len) CCHmacUpdate(&ctx, T, T_len);
    if (info_len) CCHmacUpdate(&ctx, info, info_len);
    CCHmacUpdate(&ctx, &ctr, 1);
    CCHmacFinal(&ctx, T);
    T_len = sizeof T;
    size_t take = out_len - done < sizeof T ? out_len - done : sizeof T;
    memcpy(out + done, T, take);
    done += take;
    wipe(&ctx, sizeof ctx);
  }
  wipe(T, sizeof T);
}

// RFC 4493 AES-128-CMAC (OMAC1).
static void gf_mulx128(uint8_t b[16])
{
  uint8_t carry = (b[0] & 0x80) ? 0x87 : 0x00;
  for (int i = 0; i < 15; i++) b[i] = (uint8_t)((b[i] << 1) | (b[i + 1] >> 7));
  b[15] = (uint8_t)((b[15] << 1) ^ carry);
}

static int aes128_ecb_block(const uint8_t key[16], const uint8_t in[16], uint8_t out[16])
{
  size_t moved = 0;
  CCCryptorStatus st = CCCrypt(kCCEncrypt, kCCAlgorithmAES128, kCCOptionECBMode, key, 16, NULL, in, 16, out, 16, &moved);
  return (st == kCCSuccess && moved == 16) ? 0 : -1;
}

static int aes_cmac_128(const uint8_t key[16], const uint8_t *msg, size_t len, uint8_t mac[16])
{
  uint8_t K1[16] = {0}, K2[16] = {0}, cbc[16] = {0}, last[16] = {0};
  if (aes128_ecb_block(key, cbc, K1) != 0) return -1;
  gf_mulx128(K1);
  memcpy(K2, K1, 16);
  gf_mulx128(K2);

  size_t n = (len + 15) / 16;
  bool complete = (len > 0 && (len % 16) == 0);
  if (n == 0) n = 1;

  for (size_t b = 0; b + 1 < n; b++) {
    for (int i = 0; i < 16; i++) cbc[i] ^= msg[b * 16 + i];
    if (aes128_ecb_block(key, cbc, cbc) != 0) goto fail;
  }

  if (complete) {
    for (int i = 0; i < 16; i++) last[i] = msg[(n - 1) * 16 + i] ^ K1[i];
  } else {
    size_t rem = len - (n - 1) * 16;
    if (rem) memcpy(last, msg + (n - 1) * 16, rem);
    last[rem] = 0x80;
    for (int i = 0; i < 16; i++) last[i] ^= K2[i];
  }
  for (int i = 0; i < 16; i++) cbc[i] ^= last[i];
  int rc = aes128_ecb_block(key, cbc, mac);
  wipe(K1, sizeof K1); wipe(K2, sizeof K2); wipe(cbc, sizeof cbc); wipe(last, sizeof last);
  return rc;
fail:
  wipe(K1, sizeof K1); wipe(K2, sizeof K2); wipe(cbc, sizeof cbc); wipe(last, sizeof last);
  return -1;
}

static int pmk_from_passphrase(const char *passphrase, const uint8_t *ssid, size_t ssid_len, uint8_t pmk[32])
{
  return CCKeyDerivationPBKDF(kCCPBKDF2, passphrase, strlen(passphrase), ssid, ssid_len, kCCPRFHmacAlgSHA1, 4096, pmk, 32) ==
                 kCCSuccess ? 0 : -1;
}

// AES key unwrap (RFC 3394) with the KEK; 0 on success (the integrity check passed).
static int aes_unwrap(const uint8_t *kek, size_t kek_len, const uint8_t *wrapped, size_t wrapped_len, uint8_t *out,
                      size_t *out_len)
{
  if (wrapped_len < 24 || wrapped_len % 8) return -1;
  size_t n = CCSymmetricUnwrappedSize(kCCWRAPAES, wrapped_len);
  if (n > *out_len) return -1;
  size_t got = n;
  if (CCSymmetricKeyUnwrap(kCCWRAPAES, CCrfc3394_iv, CCrfc3394_ivLen, kek, kek_len, wrapped, wrapped_len, out, &got) != kCCSuccess)
    return -1;
  *out_len = got;
  return 0;
}

static int aes_wrap(const uint8_t *kek, size_t kek_len, const uint8_t *plain, size_t plain_len, uint8_t *out, size_t *out_len)
{
  size_t n = CCSymmetricWrappedSize(kCCWRAPAES, plain_len);
  if (n > *out_len) return -1;
  size_t got = n;
  if (CCSymmetricKeyWrap(kCCWRAPAES, CCrfc3394_iv, CCrfc3394_ivLen, kek, kek_len, plain, plain_len, out, &got) != kCCSuccess)
    return -1;
  *out_len = got;
  return 0;
}

// ------------------------------------------------------------------------------------ 256-bit modular & P-256 ECC arithmetic
typedef struct { uint64_t v[4]; } u256_t;   // little-endian limbs: v[0] LSB .. v[3] MSB

typedef struct {
  u256_t m;
  uint64_t m0inv;   // -m.v[0]^(-1) mod 2^64
  u256_t r2;        // 2^512 mod m
  u256_t r1;        // 2^256 mod m (Montgomery "1")
} mod_ctx_t;

// NIST P-256 parameters (RFC 6090 / FIPS 186-4 / IEEE 802.11 Group 19)
static const u256_t P256_P = {{0xffffffffffffffffULL, 0x00000000ffffffffULL, 0x0000000000000000ULL, 0xffffffff00000001ULL}};
static const u256_t P256_B = {{0x3bce3c3e27d2604bULL, 0x651d06b0cc53b0f6ULL, 0xb3ebbd55769886bcULL, 0x5ac635d8aa3a93e7ULL}};
static const u256_t P256_N = {{0xf3b9cac2fc632551ULL, 0xbce6faada7179e84ULL, 0xffffffffffffffffULL, 0xffffffff00000000ULL}};
static const u256_t P256_GX = {{0xf4a13945d898c296ULL, 0x77037d812deb33a0ULL, 0xf8bce6e563a440f2ULL, 0x6b17d1f2e12c4247ULL}};
static const u256_t P256_GY = {{0xcbb6406837bf51f5ULL, 0x2bce33576b315eceULL, 0x8ee7eb4a7c0f9e16ULL, 0x4fe342e2fe1a7f9bULL}};

static bool u256_is_zero(const u256_t *a) { return (a->v[0] | a->v[1] | a->v[2] | a->v[3]) == 0; }
static bool u256_is_one(const u256_t *a) { return a->v[0] == 1 && (a->v[1] | a->v[2] | a->v[3]) == 0; }

// Returns -1 if a < b, 0 if a == b, +1 if a > b.
static int u256_cmp(const u256_t *a, const u256_t *b)
{
  for (int i = 3; i >= 0; i--) {
    if (a->v[i] < b->v[i]) return -1;
    if (a->v[i] > b->v[i]) return 1;
  }
  return 0;
}

static void u256_from_be(u256_t *out, const uint8_t b[32])
{
  for (int i = 0; i < 4; i++) {
    const uint8_t *p = b + (3 - i) * 8;
    out->v[i] = ((uint64_t)p[0] << 56) | ((uint64_t)p[1] << 48) | ((uint64_t)p[2] << 40) | ((uint64_t)p[3] << 32) |
                ((uint64_t)p[4] << 24) | ((uint64_t)p[5] << 16) | ((uint64_t)p[6] << 8) | (uint64_t)p[7];
  }
}

static void u256_to_be(const u256_t *a, uint8_t b[32])
{
  for (int i = 0; i < 4; i++) {
    uint64_t w = a->v[3 - i];
    uint8_t *p = b + i * 8;
    for (int j = 7; j >= 0; j--) { p[j] = (uint8_t)w; w >>= 8; }
  }
}

static void u256_cselect(u256_t *out, const u256_t *when_zero, const u256_t *when_one, uint64_t sel)
{
  uint64_t mask = (uint64_t)0 - (sel & 1);
  for (int i = 0; i < 4; i++) out->v[i] = when_zero->v[i] ^ ((when_zero->v[i] ^ when_one->v[i]) & mask);
}

// out = (a >= m) ? (a - m) : a, constant-time. `top` is carry bit into limb 4 (0 or 1).
static void u256_csub5(uint64_t a[4], uint64_t top, const u256_t *m)
{
  uint64_t d[4];
  __uint128_t borrow = 0;
  for (int i = 0; i < 4; i++) {
    __uint128_t sub = (__uint128_t)m->v[i] + borrow;
    __uint128_t v = (__uint128_t)a[i];
    borrow = v < sub ? 1 : 0;
    d[i] = (uint64_t)(v - sub);
  }
  uint64_t take = top | (borrow ^ 1);
  uint64_t mask = (uint64_t)0 - take;
  for (int i = 0; i < 4; i++) a[i] ^= (a[i] ^ d[i]) & mask;
}

static void mod_add(u256_t *r, const u256_t *a, const u256_t *b, const u256_t *m)
{
  uint64_t t[4];
  __uint128_t c = 0;
  for (int i = 0; i < 4; i++) {
    __uint128_t s = (__uint128_t)a->v[i] + b->v[i] + c;
    t[i] = (uint64_t)s; c = s >> 64;
  }
  u256_csub5(t, (uint64_t)c, m);
  memcpy(r->v, t, sizeof t);
}

static void mod_sub(u256_t *r, const u256_t *a, const u256_t *b, const u256_t *m)
{
  uint64_t t[4];
  __uint128_t borrow = 0;
  for (int i = 0; i < 4; i++) {
    __uint128_t sub = (__uint128_t)b->v[i] + borrow;
    __uint128_t v = (__uint128_t)a->v[i];
    borrow = v < sub ? 1 : 0;
    t[i] = (uint64_t)(v - sub);
  }
  uint64_t mask = (uint64_t)0 - (uint64_t)borrow;
  __uint128_t c = 0;
  for (int i = 0; i < 4; i++) {
    __uint128_t s = (__uint128_t)t[i] + (m->v[i] & mask) + c;
    r->v[i] = (uint64_t)s; c = s >> 64;
  }
}

static void u256_sub_raw(u256_t *r, const u256_t *a, const u256_t *b)
{
  __uint128_t borrow = 0;
  for (int i = 0; i < 4; i++) {
    __uint128_t sub = (__uint128_t)b->v[i] + borrow;
    __uint128_t v = (__uint128_t)a->v[i];
    borrow = v < sub ? 1 : 0;
    r->v[i] = (uint64_t)(v - sub);
  }
}

// Constant-time CIOS Montgomery multiplication: r = a * b * 2^(-256) mod ctx->m
static void mont_mul(u256_t *r, const u256_t *a, const u256_t *b, const mod_ctx_t *ctx)
{
  uint64_t t[5] = {0};
  for (int i = 0; i < 4; i++) {
    __uint128_t c = 0;
    for (int j = 0; j < 4; j++) {
      __uint128_t s = (__uint128_t)t[j] + (__uint128_t)a->v[i] * b->v[j] + c;
      t[j] = (uint64_t)s; c = s >> 64;
    }
    __uint128_t top = (__uint128_t)t[4] + c;
    t[4] = (uint64_t)top;
    uint64_t t5 = (uint64_t)(top >> 64);

    uint64_t u = t[0] * ctx->m0inv;
    __uint128_t c2 = ((__uint128_t)t[0] + (__uint128_t)u * ctx->m.v[0]) >> 64;
    for (int j = 1; j < 4; j++) {
      __uint128_t s = (__uint128_t)t[j] + (__uint128_t)u * ctx->m.v[j] + c2;
      t[j - 1] = (uint64_t)s; c2 = s >> 64;
    }
    __uint128_t s4 = (__uint128_t)t[4] + c2;
    t[3] = (uint64_t)s4;
    t[4] = t5 + (uint64_t)(s4 >> 64);
  }
  u256_csub5(t, t[4], &ctx->m);
  memcpy(r->v, t, sizeof r->v);
}

static void mont_sqr(u256_t *r, const u256_t *a, const mod_ctx_t *ctx) { mont_mul(r, a, a, ctx); }
static void to_mont(u256_t *r, const u256_t *a, const mod_ctx_t *ctx) { mont_mul(r, a, &ctx->r2, ctx); }
static void from_mont(u256_t *r, const u256_t *a, const mod_ctx_t *ctx)
{
  u256_t one = {{1, 0, 0, 0}};
  mont_mul(r, a, &one, ctx);
}

// Generic big-endian byte string -> u256 mod m (works for 32B, 48B, 64B, mod P, N, or N-1).
static void be_bytes_mod(u256_t *out, const uint8_t *in, size_t len, const u256_t *m)
{
  u256_t acc = {{0}};
  for (size_t i = 0; i < len; i++) {
    for (int bit = 7; bit >= 0; bit--) {
      uint64_t top = acc.v[3] >> 63;
      acc.v[3] = (acc.v[3] << 1) | (acc.v[2] >> 63);
      acc.v[2] = (acc.v[2] << 1) | (acc.v[1] >> 63);
      acc.v[1] = (acc.v[1] << 1) | (acc.v[0] >> 63);
      acc.v[0] = (acc.v[0] << 1) | ((in[i] >> bit) & 1U);
      u256_csub5(acc.v, top, m);
    }
  }
  *out = acc;
}

static void mod_ctx_init(mod_ctx_t *ctx, const u256_t *m)
{
  ctx->m = *m;
  uint64_t inv = 1;
  for (int i = 0; i < 6; i++) inv *= 2 - m->v[0] * inv;
  ctx->m0inv = 0ULL - inv;

  // R = 2^256 mod m = (2^256 - m) mod m, then double 256 times for R^2 mod m.
  u256_t acc = {{0}};
  uint8_t top = 1;
  // Build 1 << 256 step via be_bytes_mod of 33 bytes {1, 0...0}.
  uint8_t rbuf[33] = {0};
  rbuf[0] = top;
  be_bytes_mod(&acc, rbuf, sizeof rbuf, m);
  ctx->r1 = acc;
  for (int i = 0; i < 256; i++) mod_add(&acc, &acc, &acc, m);
  ctx->r2 = acc;
}

static mod_ctx_t gModP, gModN;
static u256_t gP256_B_mont, gP256_B3_mont, gP256_A_mont, gP256_GX_mont, gP256_GY_mont;
static bool gEccInited;

// r = a_mont ^ exp mod ctx->m (result in Montgomery domain; 0^exp == 0 for exp > 0).
static void mont_pow(u256_t *r, const u256_t *a_mont, const u256_t *exp, const mod_ctx_t *ctx)
{
  u256_t res = ctx->r1;
  u256_t base = *a_mont;
  for (int i = 0; i < 4; i++) {
    for (int b = 0; b < 64; b++) {
      u256_t prod;
      mont_mul(&prod, &res, &base, ctx);
      u256_cselect(&res, &res, &prod, (exp->v[i] >> b) & 1ULL);
      mont_sqr(&base, &base, ctx);
    }
  }
  *r = res;
}

static void mont_inv_p(u256_t *r, const u256_t *a_mont)
{
  u256_t pm2 = P256_P;
  u256_t two = {{2, 0, 0, 0}};
  u256_sub_raw(&pm2, &pm2, &two);
  mont_pow(r, a_mont, &pm2, &gModP);
}

static void init_ecc(void)
{
  if (gEccInited) return;
  mod_ctx_init(&gModP, &P256_P);
  mod_ctx_init(&gModN, &P256_N);
  to_mont(&gP256_B_mont, &P256_B, &gModP);
  mod_add(&gP256_B3_mont, &gP256_B_mont, &gP256_B_mont, &P256_P);
  mod_add(&gP256_B3_mont, &gP256_B3_mont, &gP256_B_mont, &P256_P);
  u256_t a_raw = P256_P;
  u256_t three = {{3, 0, 0, 0}};
  u256_sub_raw(&a_raw, &a_raw, &three);
  to_mont(&gP256_A_mont, &a_raw, &gModP);
  to_mont(&gP256_GX_mont, &P256_GX, &gModP);
  to_mont(&gP256_GY_mont, &P256_GY, &gModP);
  gEccInited = true;
}

// Homogeneous projective point (X:Y:Z) in Montgomery coordinates mod P256_P. Infinity is (0 : R : 0).
typedef struct { u256_t X, Y, Z; } ec_pt_t;

static ec_pt_t ec_infinity(void)
{
  init_ecc();
  ec_pt_t p = { .X = {{0}}, .Y = gModP.r1, .Z = {{0}} };
  return p;
}

static bool ec_is_infinity(const ec_pt_t *p) { return u256_is_zero(&p->Z); }

static bool ec_on_curve_affine(const u256_t *x_raw, const u256_t *y_raw)
{
  init_ecc();
  if (u256_cmp(x_raw, &P256_P) >= 0 || u256_cmp(y_raw, &P256_P) >= 0) return false;
  u256_t xm, ym, lhs, rhs, x2, ax;
  to_mont(&xm, x_raw, &gModP);
  to_mont(&ym, y_raw, &gModP);
  mont_sqr(&lhs, &ym, &gModP);
  mont_sqr(&x2, &xm, &gModP);
  mont_mul(&rhs, &x2, &xm, &gModP);
  mod_add(&ax, &xm, &xm, &P256_P);
  mod_add(&ax, &ax, &xm, &P256_P);   // 3x
  mod_sub(&rhs, &rhs, &ax, &P256_P);
  mod_add(&rhs, &rhs, &gP256_B_mont, &P256_P);
  return u256_cmp(&lhs, &rhs) == 0;
}

static int ec_from_be(ec_pt_t *out, const uint8_t xy[64])
{
  u256_t x, y;
  u256_from_be(&x, xy);
  u256_from_be(&y, xy + 32);
  if (!ec_on_curve_affine(&x, &y)) return -1;
  to_mont(&out->X, &x, &gModP);
  to_mont(&out->Y, &y, &gModP);
  out->Z = gModP.r1;
  return 0;
}

static int ec_to_be(const ec_pt_t *p, uint8_t xy[64])
{
  if (ec_is_infinity(p)) return -1;
  u256_t zinv, xm, ym, x, y;
  mont_inv_p(&zinv, &p->Z);
  mont_mul(&xm, &p->X, &zinv, &gModP);
  mont_mul(&ym, &p->Y, &zinv, &gModP);
  from_mont(&x, &xm, &gModP);
  from_mont(&y, &ym, &gModP);
  u256_to_be(&x, xy);
  u256_to_be(&y, xy + 32);
  return 0;
}

static void ec_negate(ec_pt_t *r, const ec_pt_t *p)
{
  u256_t zero = {{0}};
  *r = *p;
  mod_sub(&r->Y, &zero, &p->Y, &P256_P);
}

// Renes-Costello-Batina (2015) complete addition formula for prime-order curves with a = -3 (Alg. 4).
static void ec_add(ec_pt_t *r, const ec_pt_t *p, const ec_pt_t *q)
{
  init_ecc();
  u256_t t0, t1, t2, t3, t4, X3, Y3, Z3;
  mont_mul(&t0, &p->X, &q->X, &gModP);
  mont_mul(&t1, &p->Y, &q->Y, &gModP);
  mont_mul(&t2, &p->Z, &q->Z, &gModP);
  mod_add(&t3, &p->X, &p->Y, &P256_P);
  mod_add(&t4, &q->X, &q->Y, &P256_P);
  mont_mul(&t3, &t3, &t4, &gModP);
  mod_add(&t4, &t0, &t1, &P256_P);
  mod_sub(&t3, &t3, &t4, &P256_P);
  mod_add(&t4, &p->Y, &p->Z, &P256_P);
  mod_add(&X3, &q->Y, &q->Z, &P256_P);
  mont_mul(&t4, &t4, &X3, &gModP);
  mod_add(&X3, &t1, &t2, &P256_P);
  mod_sub(&t4, &t4, &X3, &P256_P);
  mod_add(&X3, &p->X, &p->Z, &P256_P);
  mod_add(&Y3, &q->X, &q->Z, &P256_P);
  mont_mul(&X3, &X3, &Y3, &gModP);
  mod_add(&Y3, &t0, &t2, &P256_P);
  mod_sub(&Y3, &X3, &Y3, &P256_P);
  mont_mul(&Z3, &gP256_B_mont, &t2, &gModP);
  mod_sub(&X3, &Y3, &Z3, &P256_P);
  mod_add(&Z3, &X3, &X3, &P256_P);
  mod_add(&X3, &X3, &Z3, &P256_P);
  mod_sub(&Z3, &t1, &X3, &P256_P);
  mod_add(&X3, &t1, &X3, &P256_P);
  mont_mul(&Y3, &gP256_B_mont, &Y3, &gModP);
  mod_add(&t1, &t2, &t2, &P256_P);
  mod_add(&t2, &t1, &t2, &P256_P);
  mod_sub(&Y3, &Y3, &t2, &P256_P);
  mod_sub(&Y3, &Y3, &t0, &P256_P);
  mod_add(&t1, &Y3, &Y3, &P256_P);
  mod_add(&Y3, &t1, &Y3, &P256_P);
  mod_add(&t1, &t0, &t0, &P256_P);
  mod_add(&t0, &t1, &t0, &P256_P);
  mod_sub(&t0, &t0, &t2, &P256_P);
  mont_mul(&t1, &t4, &Y3, &gModP);
  mont_mul(&t2, &t0, &Y3, &gModP);
  mont_mul(&Y3, &X3, &Z3, &gModP);
  mod_add(&Y3, &Y3, &t2, &P256_P);
  mont_mul(&X3, &t3, &X3, &gModP);
  mod_sub(&X3, &X3, &t1, &P256_P);
  mont_mul(&Z3, &t4, &Z3, &gModP);
  mont_mul(&t1, &t3, &t0, &gModP);
  mod_add(&Z3, &Z3, &t1, &P256_P);
  r->X = X3; r->Y = Y3; r->Z = Z3;
}

static void ec_mul(ec_pt_t *r, const ec_pt_t *p, const u256_t *k_raw)
{
  ec_pt_t R0 = ec_infinity(), R1 = *p;
  for (int i = 3; i >= 0; i--) {
    for (int b = 63; b >= 0; b--) {
      uint64_t bit = (k_raw->v[i] >> b) & 1ULL;
      ec_pt_t sum, dbl;
      ec_add(&sum, &R0, &R1);
      if (bit) {
        ec_add(&dbl, &R1, &R1);
        R0 = sum; R1 = dbl;
      } else {
        ec_add(&dbl, &R0, &R0);
        R0 = dbl; R1 = sum;
      }
    }
  }
  *r = R0;
}

static void gf_p_gx(u256_t *gx_mont, const u256_t *x_mont)
{
  u256_t x2, t1, ax;
  mont_sqr(&x2, x_mont, &gModP);
  mont_mul(&t1, &x2, x_mont, &gModP);
  mod_add(&ax, x_mont, x_mont, &P256_P);
  mod_add(&ax, &ax, x_mont, &P256_P);
  mod_sub(&t1, &t1, &ax, &P256_P);
  mod_add(gx_mont, &t1, &gP256_B_mont, &P256_P);
}

// Compute sqrt(v_mont) in Montgomery domain using v^((p+1)/4) mod p (valid since P256_P === 3 mod 4).
static void gf_p_sqrt_mont(u256_t *y_mont, const u256_t *v_mont)
{
  static const u256_t P_PLUS_1_DIV_4 = {{0x0000000000000000ULL, 0x0000000040000000ULL,
                                         0x4000000000000000ULL, 0x3fffffffc0000000ULL}};
  mont_pow(y_mont, v_mont, &P_PLUS_1_DIV_4, &gModP);
}

// Compute Legendre check v^((p-1)/2) mod p; returns 1 iff res is 0 or 1 mod p (quadratic residue or 0).
static uint64_t gf_p_is_qr_mont(const u256_t *v_mont)
{
  static const u256_t P_MINUS_1_DIV_2 = {{0xffffffffffffffffULL, 0x000000007fffffffULL,
                                          0x8000000000000000ULL, 0x7fffffff80000000ULL}};
  u256_t res_m, res;
  mont_pow(&res_m, v_mont, &P_MINUS_1_DIV_2, &gModP);
  from_mont(&res, &res_m, &gModP);
  return (u256_is_zero(&res) || u256_is_one(&res)) ? 1ULL : 0ULL;
}

// ----------------------------------------------------------------------------------------------- WPA3-SAE Group 19 (RFC 9380/802.11)
static void sae_max_min_addrs(const uint8_t a[6], const uint8_t b[6], uint8_t out[12])
{
  if (memcmp(a, b, 6) > 0) { memcpy(out, a, 6); memcpy(out + 6, b, 6); }
  else { memcpy(out, b, 6); memcpy(out + 6, a, 6); }
}

// RFC 9380 / IEEE 802.11-2020 §12.4.4.3.2 Simplified SWU for P-256 (z = -10).
static void sae_sswu_p256(ec_pt_t *out, const u256_t *u_raw)
{
  init_ecc();
  u256_t ten = {{10, 0, 0, 0}}, z_raw, z_m, u_m, u2_m, t1, t2, t_m, x1a, x1b, x1_m, gx1, x2_m, gx2, v_m, x_m, y_m, y_raw;
  u256_t neg_b_over_a, ainv, b_div_za;
  u256_sub_raw(&z_raw, &P256_P, &ten);
  to_mont(&z_m, &z_raw, &gModP);
  to_mont(&u_m, u_raw, &gModP);

  // m = z*u^2 + (z*u^2)^2
  mont_sqr(&u2_m, &u_m, &gModP);
  mont_mul(&t1, &z_m, &u2_m, &gModP);
  mont_sqr(&t2, &t1, &gModP);
  mod_add(&t1, &t1, &t2, &P256_P);
  uint64_t m_is_zero = u256_is_zero(&t1) ? 1ULL : 0ULL;
  mont_inv_p(&t_m, &t1);

  // x1a = b / (z * a)
  mont_mul(&t1, &z_m, &gP256_A_mont, &gModP);
  mont_inv_p(&t1, &t1);
  mont_mul(&b_div_za, &gP256_B_mont, &t1, &gModP);
  x1a = b_div_za;

  // x1b = (-b / a) * (1 + t)
  u256_t neg_b = {{0}};
  mod_sub(&neg_b, &neg_b, &gP256_B_mont, &P256_P);
  mont_inv_p(&ainv, &gP256_A_mont);
  mont_mul(&neg_b_over_a, &neg_b, &ainv, &gModP);
  mod_add(&t2, &gModP.r1, &t_m, &P256_P);
  mont_mul(&x1b, &neg_b_over_a, &t2, &gModP);
  u256_cselect(&x1_m, &x1b, &x1a, m_is_zero);

  gf_p_gx(&gx1, &x1_m);
  mont_mul(&t1, &z_m, &u2_m, &gModP);
  mont_mul(&x2_m, &t1, &x1_m, &gModP);
  gf_p_gx(&gx2, &x2_m);

  uint64_t is_qr = gf_p_is_qr_mont(&gx1);
  u256_cselect(&v_m, &gx2, &gx1, is_qr);
  u256_cselect(&x_m, &x2_m, &x1_m, is_qr);

  gf_p_sqrt_mont(&y_m, &v_m);
  from_mont(&y_raw, &y_m, &gModP);
  u256_t neg_y = {{0}};
  mod_sub(&neg_y, &neg_y, &y_m, &P256_P);
  uint64_t parity_match = ((u_raw->v[0] & 1ULL) == (y_raw.v[0] & 1ULL)) ? 1ULL : 0ULL;
  u256_cselect(&y_m, &neg_y, &y_m, parity_match);

  out->X = x_m;
  out->Y = y_m;
  out->Z = gModP.r1;
}

static int sae_derive_pwe_h2e(ec_pt_t *pwe, const uint8_t *ssid, size_t ssid_len, const uint8_t *pw, size_t pw_len,
                              const uint8_t mac1[6], const uint8_t mac2[6])
{
  init_ecc();
  uint8_t pwd_seed[32], pwd_val[48], addrs[12], val_hash[32], zero32[32] = {0};
  hkdf_extract_sha256(ssid, ssid_len, pw, pw_len, pwd_seed);

  static const uint8_t lbl1[] = "SAE Hash to Element u1 P1";
  hkdf_expand_sha256(pwd_seed, lbl1, sizeof lbl1 - 1, pwd_val, sizeof pwd_val);
  u256_t u1, u2;
  be_bytes_mod(&u1, pwd_val, sizeof pwd_val, &P256_P);
  ec_pt_t P1, P2, PT;
  sae_sswu_p256(&P1, &u1);

  static const uint8_t lbl2[] = "SAE Hash to Element u2 P2";
  hkdf_expand_sha256(pwd_seed, lbl2, sizeof lbl2 - 1, pwd_val, sizeof pwd_val);
  be_bytes_mod(&u2, pwd_val, sizeof pwd_val, &P256_P);
  sae_sswu_p256(&P2, &u2);
  ec_add(&PT, &P1, &P2);

  sae_max_min_addrs(mac1, mac2, addrs);
  hkdf_extract_sha256(zero32, sizeof zero32, addrs, sizeof addrs, val_hash);
  u256_t n_minus_1 = P256_N, one = {{1, 0, 0, 0}}, val;
  u256_sub_raw(&n_minus_1, &n_minus_1, &one);
  be_bytes_mod(&val, val_hash, sizeof val_hash, &n_minus_1);
  mod_add(&val, &val, &one, &P256_N);
  ec_mul(pwe, &PT, &val);

  wipe(pwd_seed, sizeof pwd_seed);
  wipe(pwd_val, sizeof pwd_val);
  wipe(val_hash, sizeof val_hash);
  wipe(&PT, sizeof PT);
  return ec_is_infinity(pwe) ? -1 : 0;
}

static int sae_derive_pwe_hp(ec_pt_t *pwe, const uint8_t *pw, size_t pw_len, const uint8_t mac1[6], const uint8_t mac2[6])
{
  init_ecc();
  uint8_t salt[12], p_be[32], x_saved_be[32] = {0}, x_cand_be[32], pwd_seed[32];
  uint8_t ikm[65], stub[64];
  sae_max_min_addrs(mac1, mac2, salt);
  u256_to_be(&P256_P, p_be);
  arc4random_buf(stub, pw_len);

  bool found = false;
  uint8_t odd_saved = 0;
  for (unsigned c = 1; c <= 200 && (c <= 40 || !found); c++) {
    uint8_t pwd_seed_i[32];
    memcpy(ikm, found ? stub : pw, pw_len);
    ikm[pw_len] = (uint8_t)c;
    hmac_sha256(salt, sizeof salt, ikm, pw_len + 1, pwd_seed_i);
    kdf_sha256(pwd_seed_i, 32, "SAE Hunting and Pecking", p_be, sizeof p_be, x_cand_be, sizeof x_cand_be);
    u256_t x_raw, xm, gx;
    u256_from_be(&x_raw, x_cand_be);
    bool in_range = (u256_cmp(&x_raw, &P256_P) < 0);
    to_mont(&xm, &x_raw, &gModP);
    gf_p_gx(&gx, &xm);
    uint64_t qr = gf_p_is_qr_mont(&gx);
    if (!found && in_range && qr) {
      memcpy(x_saved_be, x_cand_be, 32);
      odd_saved = pwd_seed_i[31] & 1U;
      found = true;
    }
    wipe(pwd_seed_i, sizeof pwd_seed_i);
  }
  wipe(ikm, sizeof ikm);
  wipe(stub, sizeof stub);
  wipe(pwd_seed, sizeof pwd_seed);
  if (!found) return -1;

  u256_t x_raw, xm, gx, ym, y_raw, neg_ym;
  u256_from_be(&x_raw, x_saved_be);
  to_mont(&xm, &x_raw, &gModP);
  gf_p_gx(&gx, &xm);
  gf_p_sqrt_mont(&ym, &gx);
  from_mont(&y_raw, &ym, &gModP);
  u256_t zero = {{0}};
  mod_sub(&neg_ym, &zero, &ym, &P256_P);
  u256_cselect(&ym, &neg_ym, &ym, ((y_raw.v[0] & 1ULL) == odd_saved) ? 1ULL : 0ULL);
  pwe->X = xm; pwe->Y = ym; pwe->Z = gModP.r1;
  wipe(x_saved_be, sizeof x_saved_be);
  return 0;
}

static void random_scalar_gt1(u256_t *out)
{
  u256_t one = {{1, 0, 0, 0}};
  uint8_t buf[32];
  do {
    arc4random_buf(buf, sizeof buf);
    u256_from_be(out, buf);
  } while (u256_cmp(out, &P256_N) >= 0 || u256_cmp(out, &one) <= 0);
  wipe(buf, sizeof buf);
}

enum { SAE_IDLE = 0, SAE_COMMITTED = 1, SAE_CONFIRMED = 2, SAE_ACCEPTED = 3 };

struct sae_state {
  int state;
  uint32_t generation;
  bool h2e;
  uint16_t send_confirm;
  ec_pt_t pwe;
  u256_t rand_val, own_scalar, peer_scalar;
  ec_pt_t own_elem, peer_elem;
  uint8_t own_scalar_be[32], own_elem_be[64];
  uint8_t peer_scalar_be[32], peer_elem_be[64];
  uint8_t kck[32], pmk[32], pmkid[16];
  bool have_pmk;
};

static void sae_cn_confirm(const uint8_t kck[32], uint16_t sc, const uint8_t s1[32], const uint8_t e1[64], const uint8_t s2[32],
                           const uint8_t e2[64], uint8_t out[32])
{
  uint8_t sc_le[2];
  put_le16(sc_le, sc);
  CCHmacContext ctx;
  CCHmacInit(&ctx, kCCHmacAlgSHA256, kck, 32);
  CCHmacUpdate(&ctx, sc_le, 2);
  CCHmacUpdate(&ctx, s1, 32);
  CCHmacUpdate(&ctx, e1, 64);
  CCHmacUpdate(&ctx, s2, 32);
  CCHmacUpdate(&ctx, e2, 64);
  CCHmacFinal(&ctx, out);
  wipe(&ctx, sizeof ctx);
}

static int sae_start(struct sae_state *s, uint32_t generation, bool h2e, const uint8_t *ssid, size_t ssid_len, const char *pw,
                     size_t pw_len, const uint8_t own_mac[6], const uint8_t bssid[6], const u256_t *fixed_rand,
                     const u256_t *fixed_mask, uint8_t commit_body[98])
{
  wipe(s, sizeof *s);
  s->generation = generation;
  s->h2e = h2e;
  int rc = h2e ? sae_derive_pwe_h2e(&s->pwe, ssid, ssid_len, (const uint8_t *)pw, pw_len, own_mac, bssid)
               : sae_derive_pwe_hp(&s->pwe, (const uint8_t *)pw, pw_len, own_mac, bssid);
  if (rc != 0) return -1;

  u256_t mask, one = {{1, 0, 0, 0}};
  for (int tries = 0; tries < 64; tries++) {
    if (fixed_rand && fixed_mask) {
      s->rand_val = *fixed_rand;
      mask = *fixed_mask;
    } else {
      random_scalar_gt1(&s->rand_val);
      random_scalar_gt1(&mask);
    }
    mod_add(&s->own_scalar, &s->rand_val, &mask, &P256_N);
    if (u256_cmp(&s->own_scalar, &one) > 0 && u256_cmp(&s->own_scalar, &P256_N) < 0) break;
    if (fixed_rand) return -1;
  }
  ec_pt_t masked;
  ec_mul(&masked, &s->pwe, &mask);
  ec_negate(&s->own_elem, &masked);
  wipe(&mask, sizeof mask);
  wipe(&masked, sizeof masked);

  u256_to_be(&s->own_scalar, s->own_scalar_be);
  if (ec_to_be(&s->own_elem, s->own_elem_be) != 0) return -1;

  put_le16(commit_body, 19);
  memcpy(commit_body + 2, s->own_scalar_be, 32);
  memcpy(commit_body + 34, s->own_elem_be, 64);
  s->state = SAE_COMMITTED;
  return 0;
}

static int sae_handle_peer_commit(struct sae_state *s, const uint8_t body[98], uint8_t confirm_body[34])
{
  if (s->state != SAE_COMMITTED && s->state != SAE_CONFIRMED) return -1;
  if (le16(body) != 19) return -2;

  u256_t one = {{1, 0, 0, 0}};
  u256_from_be(&s->peer_scalar, body + 2);
  if (u256_cmp(&s->peer_scalar, &one) <= 0 || u256_cmp(&s->peer_scalar, &P256_N) >= 0) return -3;
  if (ec_from_be(&s->peer_elem, body + 34) != 0) return -4;

  // Reflection check: reject peer commit identical to our own.
  if (ct_memcmp(body + 2, s->own_scalar_be, 32) == 0 && ct_memcmp(body + 34, s->own_elem_be, 64) == 0) return -5;

  memcpy(s->peer_scalar_be, body + 2, 32);
  memcpy(s->peer_elem_be, body + 34, 64);

  // K = rand * (peer_scalar * PWE + peer_elem)
  ec_pt_t p1, sum, K;
  ec_mul(&p1, &s->pwe, &s->peer_scalar);
  ec_add(&sum, &p1, &s->peer_elem);
  ec_mul(&K, &sum, &s->rand_val);
  uint8_t k_xy[64];
  int krc = ec_to_be(&K, k_xy);
  wipe(&p1, sizeof p1); wipe(&sum, sizeof sum); wipe(&K, sizeof K);
  if (krc != 0) { wipe(k_xy, sizeof k_xy); return -6; }

  uint8_t zero32[32] = {0}, keyseed[32], scalar_sum_be[32], keys[64];
  hkdf_extract_sha256(zero32, sizeof zero32, k_xy, 32, keyseed);
  wipe(k_xy, sizeof k_xy);

  u256_t scalar_sum;
  mod_add(&scalar_sum, &s->own_scalar, &s->peer_scalar, &P256_N);
  u256_to_be(&scalar_sum, scalar_sum_be);
  memcpy(s->pmkid, scalar_sum_be, 16);

  kdf_sha256(keyseed, sizeof keyseed, "SAE KCK and PMK", scalar_sum_be, 32, keys, sizeof keys);
  memcpy(s->kck, keys, 32);
  memcpy(s->pmk, keys + 32, 32);
  s->have_pmk = true;
  wipe(keyseed, sizeof keyseed);
  wipe(keys, sizeof keys);
  wipe(scalar_sum_be, sizeof scalar_sum_be);

  if (s->send_confirm < 0xffff) s->send_confirm++;
  put_le16(confirm_body, s->send_confirm);
  sae_cn_confirm(s->kck, s->send_confirm, s->own_scalar_be, s->own_elem_be, s->peer_scalar_be, s->peer_elem_be,
                 confirm_body + 2);
  s->state = SAE_CONFIRMED;
  return 0;
}

static int sae_handle_peer_confirm(struct sae_state *s, const uint8_t body[34])
{
  if (s->state != SAE_CONFIRMED) return -1;
  uint16_t peer_sc = le16(body);
  uint8_t expected[32];
  sae_cn_confirm(s->kck, peer_sc, s->peer_scalar_be, s->peer_elem_be, s->own_scalar_be, s->own_elem_be, expected);
  int bad = ct_memcmp(expected, body + 2, 32);
  wipe(expected, sizeof expected);
  if (bad) return -2;

  // Retain PMK + PMKID for 4-way handshake; wipe ephemeral SAE secrets.
  wipe(&s->rand_val, sizeof s->rand_val);
  wipe(&s->pwe, sizeof s->pwe);
  wipe(s->kck, sizeof s->kck);
  s->state = SAE_ACCEPTED;
  return 0;
}

// ---------------------------------------------------------------------------------------------------- EAPOL-Key frames
// The 802.1X header (version, type 3 = Key, body length; 4 bytes) and the EAPOL-Key body of IEEE 802.11 12.7.2.
enum { K_DESC = 4, K_INFO = 5, K_LEN = 7, K_REPLAY = 9, K_NONCE = 17, K_IV = 49, K_RSC = 65, K_MIC = 81, K_DATALEN = 97,
       K_DATA = 99 };
enum { KI_VERSION = 0x0007, KI_PAIRWISE = 0x0008, KI_INSTALL = 0x0040, KI_ACK = 0x0080, KI_MIC = 0x0100, KI_SECURE = 0x0200,
       KI_ERROR = 0x0400, KI_REQUEST = 0x0800, KI_ENCRYPTED = 0x1000 };

static bool akm_uses_sha256_kdf(uint8_t akm)
{
  return akm == PIANO_WIFI_8021X_AKM_SAE || akm == PIANO_WIFI_8021X_AKM_PSK_SHA256 ||
         akm == PIANO_WIFI_8021X_AKM_8021X_SHA256 || akm == PIANO_WIFI_8021X_AKM_FT_SHA256;
}

static bool key_ver_valid(uint8_t akm, uint16_t ver)
{
  if (akm == PIANO_WIFI_8021X_AKM_SAE) return ver == 0 || ver == 3;
  if (akm_uses_sha256_kdf(akm)) return ver == 3 || ver == 0;
  return ver == 2;
}

static int mic_of(uint8_t akm, uint16_t ver, const uint8_t kck[16], const uint8_t *frame, size_t len, uint8_t mic[16])
{
  uint8_t copy[PIANO_WIFI_8021X_EAPOL_MAX];
  memcpy(copy, frame, len);
  memset(copy + K_MIC, 0, 16);
  if ((akm == PIANO_WIFI_8021X_AKM_SAE && ver == 0) || ver == 3) {
    int rc = aes_cmac_128(kck, copy, len, mic);
    wipe(copy, len);
    return rc;
  }
  uint8_t digest[CC_SHA1_DIGEST_LENGTH];
  CCHmac(kCCHmacAlgSHA1, kck, 16, copy, len, digest);
  memcpy(mic, digest, 16);
  wipe(digest, sizeof digest);
  wipe(copy, len);
  return 0;
}

static uint8_t gEapolVersion = 2;   // mirrors the access point's 802.1X version from message 1

static size_t build_key(uint8_t *f, uint8_t akm, uint16_t info, const uint8_t replay[8], const uint8_t *nonce,
                        const uint8_t *data, uint16_t data_len, const uint8_t kck[16])
{
  size_t len = K_DATA + data_len;
  memset(f, 0, len);
  f[0] = gEapolVersion; f[1] = 3; put_be16(f + 2, (uint16_t)(len - 4));
  f[K_DESC] = 2;
  put_be16(f + K_INFO, info);
  memcpy(f + K_REPLAY, replay, 8);
  if (nonce) memcpy(f + K_NONCE, nonce, 32);
  put_be16(f + K_DATALEN, data_len);
  if (data_len) memcpy(f + K_DATA, data, data_len);
  if (info & KI_MIC) mic_of(akm, info & KI_VERSION, kck, f, len, f + K_MIC);
  return len;
}

static bool rsn_has_h2e_rsnxe(const uint8_t *buf, size_t len)
{
  for (size_t i = 0; i + 2 <= len;) {
    uint8_t id = buf[i], elen = buf[i + 1];
    if (i + 2 + elen > len) break;
    if (id == 0xf4 && elen >= 1 && (buf[i + 2] & 0x20)) return true;
    i += 2 + (size_t)elen;
  }
  return false;
}

struct parsed_kd {
  bool rsn_ok;
  bool rsnxe_mismatch;
  bool have_gtk;
  uint8_t gtk[32];
  size_t gtk_len;
  uint8_t gtk_index;
  bool have_igtk;
  uint8_t igtk[16];
  uint16_t igtk_index;
  uint64_t igtk_ipn;
};

// Parse decrypted M3 / Group Rekey Key Data: matches AP RSN (+ RSNXE if present), extracts GTK and IGTK KDEs.
static int parse_key_data(const uint8_t *d, size_t n, const uint8_t *ap_rsn, size_t ap_rsn_len, bool want_rsn,
                          struct parsed_kd *out)
{
  memset(out, 0, sizeof *out);
  const uint8_t *exp_rsn = NULL, *exp_rsnxe = NULL;
  size_t exp_rsn_len = 0, exp_rsnxe_len = 0;
  if (want_rsn) {
    for (size_t i = 0; i + 2 <= ap_rsn_len;) {
      uint8_t id = ap_rsn[i], el = ap_rsn[i + 1];
      if (i + 2 + el > ap_rsn_len) break;
      if (id == 48 && !exp_rsn) { exp_rsn = ap_rsn + i; exp_rsn_len = 2 + (size_t)el; }
      else if (id == 244 && !exp_rsnxe) { exp_rsnxe = ap_rsn + i; exp_rsnxe_len = 2 + (size_t)el; }
      i += 2 + (size_t)el;
    }
    if (!exp_rsn) return -2;
  } else {
    out->rsn_ok = true;
  }

  for (size_t i = 0; i + 2 <= n;) {
    uint8_t id = d[i], len = d[i + 1];
    if (id == 0xdd && len == 0) break;                    // KDE padding
    if (i + 2 + len > n) return -1;
    if (id == 48 && want_rsn) {
      if ((size_t)len + 2 == exp_rsn_len && memcmp(d + i, exp_rsn, exp_rsn_len) == 0) out->rsn_ok = true;
      else if ((size_t)len + 2 == ap_rsn_len && memcmp(d + i, ap_rsn, ap_rsn_len) == 0) out->rsn_ok = true;
    } else if (id == 244 && want_rsn && exp_rsnxe) {
      if ((size_t)len + 2 != exp_rsnxe_len || memcmp(d + i, exp_rsnxe, exp_rsnxe_len) != 0) out->rsnxe_mismatch = true;
    } else if (id == 0xdd && len >= 6 && d[i + 2] == 0x00 && d[i + 3] == 0x0f && d[i + 4] == 0xac) {
      uint8_t kde_type = d[i + 5];
      if (kde_type == 1) {
        size_t gl = (size_t)len - 6;
        if (gl < 16 || gl > 32) return -1;
        out->gtk_index = d[i + 6] & 3;
        memcpy(out->gtk, d + i + 8, gl);
        out->gtk_len = gl;
        out->have_gtk = true;
      } else if (kde_type == 9) {
        if (len < 28) return -1;
        out->igtk_index = le16(d + i + 6);
        out->igtk_ipn = le48_of(d + i + 8);
        memcpy(out->igtk, d + i + 14, 16);
        out->have_igtk = true;
      }
    }
    i += 2 + (size_t)len;
  }
  if (!out->rsn_ok || out->rsnxe_mismatch) return -2;
  return (out->have_gtk || (!want_rsn && out->have_igtk)) ? 0 : -3;
}

// ------------------------------------------------------------------------------------------------------- the exchange
struct handshake {
  uint32_t generation;
  int state;                        // 0 waiting for message 1, 1 message 2 sent, 2 done (keys handed over)
  uint8_t aa[6], spa[6], anonce[32], snonce[32], replay[8];
  bool replay_seen;
  uint8_t ptk[48];                  // KCK 16, KEK 16, TK 16 (CCMP-128)
  uint8_t ap_rsn[64], own_rsn[64];
  size_t ap_rsn_len, own_rsn_len;
  uint8_t security, pairwise, group, akm;
  uint16_t key_ver;
  int bad_mic;
};

typedef int (*send_fn)(void *ctx, uint16_t type, const void *body, size_t body_len, const void *tail, size_t tail_len);

static int send_eapol(send_fn send, void *ctx, const struct handshake *h, const uint8_t *frame, size_t len)
{
  struct piano_wifi_8021x_eapol e = { .generation = h->generation, .pdu_len = (uint16_t)len };
  return send(ctx, PIANO_WIFI_8021X_EAPOL_TX, &e, sizeof e, frame, len);
}

static int send_key(send_fn send, void *ctx, const struct handshake *h, int group, uint8_t index, uint8_t cipher,
                    const uint8_t *key, uint8_t key_len, uint64_t rsc)
{
  struct piano_wifi_8021x_key k = { .generation = h->generation, .group = (uint8_t)group, .index = index, .cipher = cipher,
                                    .key_len = key_len, .rsc = rsc };
  memcpy(k.key, key, key_len);
  int rc = send(ctx, PIANO_WIFI_8021X_KEY, &k, sizeof k, NULL, 0);
  wipe(&k, sizeof k);
  return rc;
}

static int send_request(send_fn send, void *ctx, uint16_t type, uint32_t generation, uint16_t reason)
{
  struct piano_wifi_8021x_request r = { .generation = generation, .reason = reason };
  return send(ctx, type, &r, sizeof r, NULL, 0);
}

static int send_sae_tx(send_fn send, void *ctx, uint32_t generation, uint16_t auth_seq, uint16_t frame_len,
                       uint16_t status_code, uint8_t flags, const uint8_t *body, const uint8_t *pmkid)
{
  struct piano_wifi_8021x_sae_tx tx = { .generation = generation, .auth_seq = auth_seq, .frame_len = frame_len,
                                        .status_code = status_code, .flags = flags };
  if (body && frame_len && frame_len <= sizeof tx.body) memcpy(tx.body, body, frame_len);
  if (pmkid) memcpy(tx.pmkid, pmkid, sizeof tx.pmkid);
  int rc = send(ctx, PIANO_WIFI_8021X_SAE_TX, &tx, sizeof tx, NULL, 0);
  wipe(&tx, sizeof tx);
  return rc;
}

static void derive_ptk(const uint8_t pmk[32], struct handshake *h)
{
  uint8_t data[76];
  bool aa_first = memcmp(h->aa, h->spa, 6) < 0;
  memcpy(data, aa_first ? h->aa : h->spa, 6);
  memcpy(data + 6, aa_first ? h->spa : h->aa, 6);
  bool an_first = memcmp(h->anonce, h->snonce, 32) < 0;
  memcpy(data + 12, an_first ? h->anonce : h->snonce, 32);
  memcpy(data + 44, an_first ? h->snonce : h->anonce, 32);
  if (akm_uses_sha256_kdf(h->akm))
    kdf_sha256(pmk, 32, "Pairwise key expansion", data, sizeof data, h->ptk, 48);
  else
    prf_sha1(pmk, 32, "Pairwise key expansion", data, sizeof data, h->ptk, 48);
  wipe(data, sizeof data);
}

// One received EAPOL frame; returns 1 when the keys went to the kext (the caller then authorizes), 0 otherwise, <0 to leave.
static int on_eapol(const uint8_t pmk[32], struct handshake *h, const uint8_t *f, size_t len, send_fn send, void *ctx)
{
  if (len < K_DATA || f[1] != 3 || f[K_DESC] != 2) {
    say("an EAPOL frame of %zu bytes that is not an RSN key frame: ignored", len);
    return 0;
  }
  uint16_t info = be16(f + K_INFO), data_len = be16(f + K_DATALEN), ver = info & KI_VERSION;
  if ((size_t)K_DATA + data_len > len || !key_ver_valid(h->akm, ver)) {
    say("a key frame of %zu bytes with key data %u or descriptor version %u (akm %u): ignored", len, data_len, ver, h->akm);
    return 0;
  }
  if (h->replay_seen && memcmp(f + K_REPLAY, h->replay, 8) <= 0 && (info & KI_MIC)) {
    say("a key frame with an old replay counter: ignored");
    return 0;
  }
  uint8_t *kck = h->ptk, *kek = h->ptk + 16, *tk = h->ptk + 32;
  uint8_t out[PIANO_WIFI_8021X_EAPOL_MAX];
  if ((info & KI_PAIRWISE) && (info & KI_ACK) && !(info & KI_MIC)) {                       // message 1
    gEapolVersion = (f[0] == 1 || f[0] == 2) ? f[0] : 2;
    h->key_ver = ver;
    memcpy(h->anonce, f + K_NONCE, 32);
    memcpy(h->replay, f + K_REPLAY, 8);
    h->replay_seen = true;
    arc4random_buf(h->snonce, 32);
    derive_ptk(pmk, h);
    size_t n = build_key(out, h->akm, (uint16_t)(h->key_ver | KI_PAIRWISE | KI_MIC), h->replay, h->snonce,
                         h->own_rsn, (uint16_t)h->own_rsn_len, kck);
    int rc = send_eapol(send, ctx, h, out, n);
    say("four-way message 1 (%zu bytes, ver %u, akm %u) answered with message 2 (%zu bytes): %d",
        len, h->key_ver, h->akm, n, rc);
    h->state = 1;
    return 0;
  }
  if ((info & KI_PAIRWISE) && (info & KI_ACK) && (info & KI_MIC) && (info & KI_INSTALL)) {  // message 3
    if (h->state < 1) { say("four-way message 3 before message 1: ignored"); return 0; }
    uint8_t mic[16];
    if (mic_of(h->akm, ver, kck, f, len, mic) != 0 || ct_memcmp(mic, f + K_MIC, 16) != 0) {
      say("four-way message 3: the MIC does not match (a wrong passphrase?): ignored");
      return ++h->bad_mic >= 3 ? -1 : 0;
    }
    memcpy(h->replay, f + K_REPLAY, 8);
    uint8_t plain[256];
    size_t plain_len = sizeof plain;
    if (!(info & KI_ENCRYPTED) || aes_unwrap(kek, 16, f + K_DATA, data_len, plain, &plain_len) != 0) {
      say("four-way message 3: its key data does not unwrap");
      return -1;
    }
    struct parsed_kd kd;
    int pr = parse_key_data(plain, plain_len, h->ap_rsn, h->ap_rsn_len, true, &kd);
    wipe(plain, sizeof plain);
    if (pr == -2) { say("four-way message 3: its RSN element differs from the beacon's (a downgrade?): leaving"); wipe(&kd, sizeof kd); return -1; }
    if (pr != 0) { say("four-way message 3: no usable group key in its key data (%d)", pr); wipe(&kd, sizeof kd); return -1; }
    size_t n = build_key(out, h->akm, (uint16_t)(ver | KI_PAIRWISE | KI_MIC | KI_SECURE), h->replay, NULL, NULL, 0, kck);
    int rc = send_eapol(send, ctx, h, out, n);
    say("four-way message 3 (%zu bytes) checked, answered with message 4 (%zu bytes): %d", len, n, rc);
    int r1 = send_key(send, ctx, h, 0, 0, h->pairwise ? h->pairwise : PIANO_WIFI_8021X_CIPHER_CCMP, tk, 16, 0);
    int r2 = send_key(send, ctx, h, 1, kd.gtk_index, h->group ? h->group : PIANO_WIFI_8021X_CIPHER_CCMP,
                      kd.gtk, (uint8_t)kd.gtk_len, le64_of(f + K_RSC));
    int r3 = 0;
    if (kd.have_igtk) {
      r3 = send_key(send, ctx, h, 1, (uint8_t)kd.igtk_index, PIANO_WIFI_8021X_CIPHER_BIP_CMAC_128,
                    kd.igtk, 16, kd.igtk_ipn);
    }
    say("keys handed over: pairwise %d, group (index %u, %zu bytes) %d%s",
        r1, kd.gtk_index, kd.gtk_len, r2, kd.have_igtk ? ", igtk installed" : "");
    if (kd.have_igtk && r3 != 0) say("IGTK handover failed (index %u): %d", kd.igtk_index, r3);
    wipe(&kd, sizeof kd);
    h->state = 2;
    return (r1 == 0 && r2 == 0 && r3 == 0) ? 1 : -1;
  }
  if (!(info & KI_PAIRWISE) && (info & KI_ACK) && (info & KI_MIC)) {                      // group message 1 (a rekey)
    uint8_t mic[16];
    if (h->state < 2 || mic_of(h->akm, ver, kck, f, len, mic) != 0 || ct_memcmp(mic, f + K_MIC, 16) != 0) {
      say("group message 1: not after the four-way or a wrong MIC: ignored");
      return 0;
    }
    memcpy(h->replay, f + K_REPLAY, 8);
    uint8_t plain[256];
    size_t plain_len = sizeof plain;
    struct parsed_kd kd;
    if (aes_unwrap(kek, 16, f + K_DATA, data_len, plain, &plain_len) != 0 ||
        parse_key_data(plain, plain_len, NULL, 0, false, &kd) != 0) {
      wipe(plain, sizeof plain);
      say("group message 1: its key data does not unwrap or carries no group key: ignored");
      return 0;
    }
    wipe(plain, sizeof plain);
    size_t n = build_key(out, h->akm, (uint16_t)(ver | KI_MIC | KI_SECURE), h->replay, NULL, NULL, 0, kck);
    int rc = send_eapol(send, ctx, h, out, n);
    int r2 = kd.have_gtk ? send_key(send, ctx, h, 1, kd.gtk_index, h->group ? h->group : PIANO_WIFI_8021X_CIPHER_CCMP,
                                    kd.gtk, (uint8_t)kd.gtk_len, le64_of(f + K_RSC)) : 0;
    int r3 = kd.have_igtk ? send_key(send, ctx, h, 1, (uint8_t)kd.igtk_index, PIANO_WIFI_8021X_CIPHER_BIP_CMAC_128,
                                     kd.igtk, 16, kd.igtk_ipn) : 0;
    say("group rekey (gtk=%d/%u, igtk=%d/%u): message 2 %d, gtk %d, igtk %d",
        kd.have_gtk, kd.gtk_index, kd.have_igtk, kd.igtk_index, rc, r2, r3);
    wipe(&kd, sizeof kd);
    return 0;
  }
  say("a key frame (information 0x%04x, %zu bytes) this side does not expect: ignored", info, len);
  return 0;
}

// ---------------------------------------------------------------------------------------------------------- the profile
struct profile {
  uint8_t ssid[32];
  size_t ssid_len;
  char psk[65];
  size_t psk_len;
  uint8_t security;
};

static const char *parse_profile(const uint8_t *text, uint32_t length, struct profile *p)
{
  struct piano_wifi_profile parsed;
  const char *problem = piano_wifi_profile_parse(text, length, &parsed);
  if (!problem && parsed.security != PianoWifiSecWpa2Psk) problem = "not a WPA2-PSK profile";
  if (!problem) {
    *p = (struct profile){.ssid_len = parsed.ssid_len, .psk_len = parsed.psk_len, .security = parsed.security};
    memcpy(p->ssid, parsed.ssid, parsed.ssid_len);
    memcpy(p->psk, parsed.psk, parsed.psk_len);
  }
  piano_wifi_profile_wipe(&parsed);
  return problem;
}

static int read_profile(const char *path, struct profile *p)
{
  memset(p, 0, sizeof *p);
  char dir[1024];
  int length = snprintf(dir, sizeof dir, "%s", path);
  if (length < 0 || (size_t)length >= sizeof dir) return -1;
  char *slash = strrchr(dir, '/');
  if (!slash) return -1;
  *slash = 0;
  struct stat sd, sf;
  if (lstat(dir, &sd) != 0) { say("no join profile yet (its directory is not there)"); return -1; }
  if (!S_ISDIR(sd.st_mode) || sd.st_uid != 0 || (sd.st_mode & 0077)) { say("the profile's directory is not root-only (mode 700): refused"); return -1; }
  int fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
  if (fd < 0 || fstat(fd, &sf) != 0 || !S_ISREG(sf.st_mode) || sf.st_uid != 0 || (sf.st_mode & 0077) || sf.st_size > 4096) {
    if (fd >= 0) close(fd);
    say("the profile is missing or not a root-only file (mode 600, at most 4 KiB): refused");
    return -1;
  }
  uint8_t buf[4097];
  size_t got = 0;
  ssize_t n;
  do {
    n = read(fd, buf + got, sizeof buf - got);
    if (n > 0) got += (size_t)n;
  } while (got < sizeof buf && (n > 0 || (n < 0 && errno == EINTR)));
  close(fd);
  const char *problem = n < 0 || got == sizeof buf || got != (size_t)sf.st_size ?
                        "incomplete or oversized profile" : parse_profile(buf, (uint32_t)got, p);
  wipe(buf, sizeof buf);
  if (problem) { say("the profile was refused: %s", problem); return -1; }
  say("profile read: a network name of %zu byte(s), WPA2-PSK, a passphrase of %zu character(s)", p->ssid_len, p->psk_len);
  return 0;
}

static int pmk_of_profile(const struct profile *p, uint8_t pmk[32])
{
  size_t pl = strnlen(p->psk, sizeof p->psk);
  if (pl == 64) {                                   // a raw PSK in hex
    for (size_t i = 0; i < pl; ++i)
      if (piano_wifi_profile_hex((uint8_t)p->psk[i]) < 0) return -1;
    for (size_t i = 0; i < 32; ++i)
      pmk[i] = (uint8_t)(piano_wifi_profile_hex((uint8_t)p->psk[2 * i]) << 4 |
                        piano_wifi_profile_hex((uint8_t)p->psk[2 * i + 1]));
    return 0;
  }
  if (pl < 8 || pl > 63) return -1;
  for (size_t i = 0; i < pl; ++i)
    if ((uint8_t)p->psk[i] < 0x20 || (uint8_t)p->psk[i] > 0x7e) return -1;
  return pmk_from_passphrase(p->psk, p->ssid, p->ssid_len, pmk);
}

struct pmk_state {
  bool have;
  uint8_t pmk[32];
  ino_t ino;
  off_t size;
  struct timespec mtime;
};

static bool load_pmk(const char *path, struct pmk_state *ps)
{
  struct stat st;
  bool stamped = lstat(path, &st) == 0;
  if (stamped && ps->have && st.st_ino == ps->ino && st.st_size == ps->size && st.st_mtimespec.tv_sec == ps->mtime.tv_sec &&
      st.st_mtimespec.tv_nsec == ps->mtime.tv_nsec)
    return true;
  wipe(ps->pmk, sizeof ps->pmk);
  ps->have = false;
  struct profile prof;
  if (!stamped || read_profile(path, &prof) != 0) return false;
  bool ok = pmk_of_profile(&prof, ps->pmk) == 0;
  wipe(&prof, sizeof prof);
  if (!ok) { say("the PMK could not be derived"); wipe(ps->pmk, sizeof ps->pmk); return false; }
  ps->have = true;
  ps->ino = st.st_ino;
  ps->size = st.st_size;
  ps->mtime = st.st_mtimespec;
  return true;
}

static bool profile_from_wire(const struct piano_wifi_8021x_profile *wire, struct profile *out)
{
  if (!wire || wire->version != PIANO_WIFI_8021X_PROFILE_VERSION || wire->ssid_len < 1 || wire->ssid_len > 32 ||
      wire->psk_len > 64 || wire->security > PIANO_WIFI_8021X_SEC_WPA3_SAE)
    return false;
  if (wire->security == PIANO_WIFI_8021X_SEC_WPA2_PSK && wire->psk_len != 64 && (wire->psk_len < 8 || wire->psk_len > 63))
    return false;
  if (wire->security == PIANO_WIFI_8021X_SEC_WPA3_SAE && (wire->psk_len < 8 || wire->psk_len > 64))
    return false;
  if (wire->security == PIANO_WIFI_8021X_SEC_OPEN && wire->psk_len != 0)
    return false;
  if (memchr(wire->psk, 0, wire->psk_len))
    return false;
  memset(out, 0, sizeof *out);
  out->ssid_len = wire->ssid_len;
  memcpy(out->ssid, wire->ssid, out->ssid_len);
  out->security = wire->security;
  out->psk_len = wire->psk_len;
  if (wire->psk_len) memcpy(out->psk, wire->psk, wire->psk_len);
  out->psk[wire->psk_len] = 0;
  return true;
}

static bool set_pmk_profile(const struct profile *prof, struct pmk_state *ps)
{
  wipe(ps->pmk, sizeof ps->pmk);
  ps->have = false;
  if (!prof || prof->security != PIANO_WIFI_8021X_SEC_WPA2_PSK || pmk_of_profile(prof, ps->pmk) != 0) return false;
  ps->have = true;
  ps->ino = 0;
  ps->size = 0;
  memset(&ps->mtime, 0, sizeof ps->mtime);
  return true;
}

// --------------------------------------------------------------------------------------------------------- the socket
static int gSock = -1;
static uint32_t gSeq;

static int sock_send(void *ctx, uint16_t type, const void *body, size_t body_len, const void *tail, size_t tail_len)
{
  (void)ctx;
  uint8_t msg[PIANO_WIFI_8021X_MSG_MAX];
  size_t len = sizeof(struct piano_wifi_8021x_hdr) + body_len + tail_len;
  if (len > sizeof msg) return -EMSGSIZE;
  struct piano_wifi_8021x_hdr hd = { .type = type, .length = (uint16_t)len, .seq = ++gSeq };
  memcpy(msg, &hd, sizeof hd);
  memcpy(msg + sizeof hd, body, body_len);
  if (tail_len) memcpy(msg + sizeof hd + body_len, tail, tail_len);
  ssize_t n = send(gSock, msg, len, 0);
  wipe(msg, sizeof msg);
  return n == (ssize_t)len ? 0 : -errno;
}

static int open_port(void)
{
  int s = socket(PF_SYSTEM, SOCK_DGRAM, SYSPROTO_CONTROL);
  if (s < 0) return -errno;
  struct ctl_info info = {0};
  snprintf(info.ctl_name, sizeof info.ctl_name, "%s", PIANO_WIFI_8021X_CONTROL);
  if (ioctl(s, CTLIOCGINFO, &info) != 0) { int e = errno; close(s); return -e; }
  struct sockaddr_ctl addr = { .sc_len = sizeof addr, .sc_family = AF_SYSTEM, .ss_sysaddr = AF_SYS_CONTROL,
                               .sc_id = info.ctl_id, .sc_unit = 0 };
  if (connect(s, (struct sockaddr *)&addr, sizeof addr) != 0) { int e = errno; close(s); return -e; }
  return s;
}

static void maybe_begin_sae(struct sae_state *sae, struct handshake *h, const struct profile *menu_prof,
                            bool menu_valid, uint32_t menu_gen, struct pmk_state *ps)
{
  if (h->security != PIANO_WIFI_8021X_SEC_WPA3_SAE || h->generation == 0 || sae->state != SAE_IDLE) return;
  if (!menu_valid || menu_gen != h->generation || menu_prof->security != PIANO_WIFI_8021X_SEC_WPA3_SAE) return;

  bool h2e = rsn_has_h2e_rsnxe(h->own_rsn, h->own_rsn_len) || rsn_has_h2e_rsnxe(h->ap_rsn, h->ap_rsn_len);
  uint8_t commit_body[98];
  if (sae_start(sae, h->generation, h2e, menu_prof->ssid, menu_prof->ssid_len, menu_prof->psk, menu_prof->psk_len,
                h->spa, h->aa, NULL, NULL, commit_body) != 0) {
    say("WPA3-SAE commit derivation failed (generation %u, %s)", h->generation, h2e ? "H2E" : "H&P");
    send_request(sock_send, NULL, PIANO_WIFI_8021X_LEAVE, h->generation, 1);
    return;
  }
  wipe(ps->pmk, sizeof ps->pmk);
  ps->have = false;
  uint16_t status = h2e ? PIANO_WIFI_8021X_SAE_STATUS_H2E : 0u;
  int rc = send_sae_tx(sock_send, NULL, h->generation, 1, sizeof commit_body, status, 0, commit_body, NULL);
  wipe(commit_body, sizeof commit_body);
  say("WPA3-SAE commit sent (generation %u, %s, status %u): %d", h->generation, h2e ? "H2E" : "H&P", status, rc);
}

static int run(const char *profile_path, bool once)
{
  struct pmk_state ps = {0};
  load_pmk(profile_path, &ps);
  for (int tries = 0; (gSock = open_port()) < 0; tries++) {
    if (tries % 30 == 0) say("the 802.1X port is not there yet (%s): waiting", strerror(-gSock));
    sleep(2);
  }
  say("connected to the 802.1X port");
  sock_send(NULL, PIANO_WIFI_8021X_LINK_QUERY, &(struct piano_wifi_8021x_request){0}, sizeof(struct piano_wifi_8021x_request), NULL, 0);
  struct handshake h = {0};
  struct sae_state sae = {0};
  struct profile menu_profile = {0};
  bool menu_profile_valid = false;
  uint32_t menu_profile_generation = 0;
  struct timeval tv = { .tv_sec = 1 };
  setsockopt(gSock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
  time_t associated_at = 0;
  uint32_t nopmk_generation = 0;
  for (;;) {
    uint8_t msg[PIANO_WIFI_8021X_MSG_MAX];
    ssize_t n = recv(gSock, msg, sizeof msg, 0);
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      if (h.state == 0 && associated_at && time(NULL) - associated_at > 10) {
        say("no four-way message 1 within 10 s of the association: leaving (reason 15)");
        sock_send(NULL, PIANO_WIFI_8021X_LEAVE, &(struct piano_wifi_8021x_request){ .generation = h.generation, .reason = 15 },
                  sizeof(struct piano_wifi_8021x_request), NULL, 0);
        associated_at = 0;
      }
      continue;
    }
    if (n <= 0) { say("the port closed (%s)", n < 0 ? strerror(errno) : "end"); break; }
    if ((size_t)n < sizeof(struct piano_wifi_8021x_hdr)) continue;
    struct piano_wifi_8021x_hdr hd;
    memcpy(&hd, msg, sizeof hd);
    const uint8_t *body = msg + sizeof hd;
    size_t body_len = (size_t)n - sizeof hd;
    if (hd.type == PIANO_WIFI_8021X_PROFILE && body_len == sizeof(struct piano_wifi_8021x_profile)) {
      struct piano_wifi_8021x_profile wire;
      memcpy(&wire, body, sizeof wire);
      if (profile_from_wire(&wire, &menu_profile)) {
        menu_profile_valid = true;
        menu_profile_generation = wire.generation;
        if (menu_profile_generation == h.generation) {
          if (menu_profile.security == PIANO_WIFI_8021X_SEC_WPA2_PSK && !set_pmk_profile(&menu_profile, &ps)) {
            menu_profile_valid = false;
            say("the menu join profile's key could not be derived (generation %u)", wire.generation);
          } else if (menu_profile.security == PIANO_WIFI_8021X_SEC_WPA3_SAE) {
            maybe_begin_sae(&sae, &h, &menu_profile, menu_profile_valid, menu_profile_generation, &ps);
          }
        }
      } else {
        say("the menu join profile message was refused (invalid lengths or security kind)");
      }
      wipe(&wire, sizeof wire);
    } else if (hd.type == PIANO_WIFI_8021X_LINK && body_len >= sizeof(struct piano_wifi_8021x_link)) {
      struct piano_wifi_8021x_link l;
      memcpy(&l, body, sizeof l);
      if (l.state == PIANO_WIFI_8021X_STATE_ASSOCIATED && l.generation != h.generation) {
        wipe(&h, sizeof h);
        wipe(&sae, sizeof sae);
        h.generation = l.generation;
        memcpy(h.aa, l.bssid, 6);
        memcpy(h.spa, l.own, 6);
        h.ap_rsn_len = l.ap_rsn_len <= 64 ? l.ap_rsn_len : 0;
        h.own_rsn_len = l.own_rsn_len <= 64 ? l.own_rsn_len : 0;
        memcpy(h.ap_rsn, l.ap_rsn, h.ap_rsn_len);
        memcpy(h.own_rsn, l.own_rsn, h.own_rsn_len);
        h.security = l.security; h.pairwise = l.pairwise; h.group = l.group; h.akm = l.akm;
        associated_at = time(NULL);
        say("associated (generation %u, AID %u, %u MHz, sec %u, pairwise %u, group %u, AKM %u, ap_rsn %zu, own_rsn %zu)",
            l.generation, l.aid, l.freq, l.security, l.pairwise, l.group, l.akm, h.ap_rsn_len, h.own_rsn_len);
        if (l.security == PIANO_WIFI_8021X_SEC_WPA3_SAE) {
          maybe_begin_sae(&sae, &h, &menu_profile, menu_profile_valid, menu_profile_generation, &ps);
        } else if (menu_profile_valid && menu_profile_generation == l.generation &&
                   menu_profile.security == PIANO_WIFI_8021X_SEC_WPA2_PSK) {
          if (!set_pmk_profile(&menu_profile, &ps)) {
            menu_profile_valid = false;
            say("the menu join profile's key could not be derived (generation %u)", l.generation);
          }
        } else if (!load_pmk(profile_path, &ps)) {
          say("no usable join profile: the four-way handshake cannot run (generation %u)", l.generation);
        }
      } else if (l.state == PIANO_WIFI_8021X_STATE_ASSOCIATED && l.generation == h.generation) {
        // Post-SAE association updates AID and adds PMKID to own_rsn (and AP RSN/RSNXE).
        h.ap_rsn_len = l.ap_rsn_len <= 64 ? l.ap_rsn_len : 0;
        h.own_rsn_len = l.own_rsn_len <= 64 ? l.own_rsn_len : 0;
        memcpy(h.ap_rsn, l.ap_rsn, h.ap_rsn_len);
        memcpy(h.own_rsn, l.own_rsn, h.own_rsn_len);
        h.security = l.security; h.pairwise = l.pairwise; h.group = l.group; h.akm = l.akm;
        associated_at = time(NULL);
        say("association updated (generation %u, AID %u, ap_rsn %zu, own_rsn %zu)",
            l.generation, l.aid, h.ap_rsn_len, h.own_rsn_len);
      } else if (l.state == PIANO_WIFI_8021X_STATE_AUTHORIZED) {
        say("the port is open (generation %u)", l.generation);
      } else if (l.state == PIANO_WIFI_8021X_STATE_IDLE) {
        say("not associated (generation %u, reason %u)", l.generation, l.reason);
        wipe(h.ptk, sizeof h.ptk);
        wipe(&sae, sizeof sae);
        wipe(ps.pmk, sizeof ps.pmk);
        ps.have = false;
        h.state = 0; associated_at = 0;
        if (once && h.generation) break;
      }
    } else if (hd.type == PIANO_WIFI_8021X_SAE_RX && body_len >= sizeof(struct piano_wifi_8021x_sae_rx)) {
      struct piano_wifi_8021x_sae_rx rx;
      memcpy(&rx, body, sizeof rx);
      if (rx.generation != h.generation || h.security != PIANO_WIFI_8021X_SEC_WPA3_SAE ||
          sae.generation != h.generation) {
        wipe(&rx, sizeof rx);
        wipe(msg, sizeof msg);
        continue;
      }
      if (rx.auth_seq == 1) {
        uint16_t want_status = sae.h2e ? PIANO_WIFI_8021X_SAE_STATUS_H2E : 0u;
        if (rx.frame_len != 98 || (rx.status != want_status && !(sae.h2e && rx.status == 0))) {
          say("WPA3-SAE peer commit rejected (generation %u, len %u, status %u)", rx.generation, rx.frame_len, rx.status);
          send_request(sock_send, NULL, PIANO_WIFI_8021X_LEAVE, h.generation, 1);
          wipe(&sae, sizeof sae);
        } else {
          if (sae.h2e && rx.status == 0)
            say("WPA3-SAE peer commit carried status 0 during H2E (generation %u): continuing", rx.generation);
          uint8_t confirm_body[34];
          int rc = sae_handle_peer_commit(&sae, rx.body, confirm_body);
          if (rc != 0) {
            say("WPA3-SAE peer commit invalid (%d, generation %u)", rc, rx.generation);
            send_request(sock_send, NULL, PIANO_WIFI_8021X_LEAVE, h.generation, 1);
            wipe(&sae, sizeof sae);
          } else {
            memcpy(ps.pmk, sae.pmk, 32);
            ps.have = true;
            ps.ino = 0; ps.size = 0; memset(&ps.mtime, 0, sizeof ps.mtime);
            int st = send_sae_tx(sock_send, NULL, h.generation, 2, sizeof confirm_body, 0,
                                 PIANO_WIFI_8021X_SAE_TX_FLAG_PMKID, confirm_body, sae.pmkid);
            say("WPA3-SAE confirm sent (generation %u, sc %u): %d", h.generation, sae.send_confirm, st);
          }
          wipe(confirm_body, sizeof confirm_body);
        }
      } else if (rx.auth_seq == 2) {
        if (rx.frame_len != 34 || rx.status != 0) {
          say("WPA3-SAE peer confirm rejected (generation %u, len %u, status %u)", rx.generation, rx.frame_len, rx.status);
          send_request(sock_send, NULL, PIANO_WIFI_8021X_LEAVE, h.generation, 1);
          wipe(&sae, sizeof sae);
          wipe(ps.pmk, sizeof ps.pmk);
          ps.have = false;
        } else {
          int rc = sae_handle_peer_confirm(&sae, rx.body);
          if (rc != 0) {
            say("WPA3-SAE peer confirm mismatch (%d, generation %u): wrong passphrase?", rc, rx.generation);
            send_request(sock_send, NULL, PIANO_WIFI_8021X_LEAVE, h.generation, 1);
            wipe(&sae, sizeof sae);
            wipe(ps.pmk, sizeof ps.pmk);
            ps.have = false;
          } else {
            int st = send_sae_tx(sock_send, NULL, h.generation, 3, 0, 0, 0, NULL, NULL);
            associated_at = time(NULL);
            say("WPA3-SAE completed (generation %u), accept sent: %d", h.generation, st);
          }
        }
      }
      wipe(&rx, sizeof rx);
    } else if (hd.type == PIANO_WIFI_8021X_EAPOL_RX && body_len >= sizeof(struct piano_wifi_8021x_eapol)) {
      struct piano_wifi_8021x_eapol e;
      memcpy(&e, body, sizeof e);
      if (e.generation != h.generation || sizeof e + e.pdu_len > body_len) continue;
      if (h.security != PIANO_WIFI_8021X_SEC_WPA3_SAE) {
        if (!ps.have && menu_profile_valid && menu_profile_generation == h.generation) set_pmk_profile(&menu_profile, &ps);
        if (!ps.have && !load_pmk(profile_path, &ps)) {
          if (nopmk_generation != h.generation) {
            say("an EAPOL frame came, but there is no usable join profile: dropped (generation %u)", h.generation);
            nopmk_generation = h.generation;
          }
          continue;
        }
      } else if (!ps.have) {
        say("an EAPOL frame came before SAE derived PMK: dropped (generation %u)", h.generation);
        continue;
      }
      int rc = on_eapol(ps.pmk, &h, body + sizeof e, e.pdu_len, sock_send, NULL);
      if (rc == 1) {
        int ra = send_request(sock_send, NULL, PIANO_WIFI_8021X_AUTHORIZE, h.generation, 0);
        say("authorize sent: %d", ra);
        associated_at = 0;
      } else if (rc < 0) {
        send_request(sock_send, NULL, PIANO_WIFI_8021X_LEAVE, h.generation, 15);
        say("left the association (generation %u)", h.generation);
        associated_at = 0;
      }
    } else if (hd.type == PIANO_WIFI_8021X_RESULT && body_len >= sizeof(struct piano_wifi_8021x_result)) {
      struct piano_wifi_8021x_result r;
      memcpy(&r, body, sizeof r);
      if (r.status) say("request %u (seq %u): status %d, detail %u", r.request, hd.seq, r.status, r.detail);
    }
    wipe(msg, sizeof msg);
  }
  wipe(ps.pmk, sizeof ps.pmk);
  wipe(&menu_profile, sizeof menu_profile);
  wipe(&sae, sizeof sae);
  wipe(&h, sizeof h);
  return 0;
}

// --------------------------------------------------------------------------------------------------------- self-test
static int gFails;
static void check(bool ok, const char *what) { printf("  %s  %s\n", ok ? "ok  " : "FAIL", what); if (!ok) gFails++; }

static int hexeq(const uint8_t *b, const char *hex)
{
  for (size_t i = 0; hex[2 * i]; i++) { unsigned v; sscanf(hex + 2 * i, "%2x", &v); if (b[i] != v) return 0; }
  return 1;
}

static void hex_to_bytes(const char *hex, uint8_t *out, size_t n)
{
  for (size_t i = 0; i < n; i++) { unsigned v; sscanf(hex + 2 * i, "%2x", &v); out[i] = (uint8_t)v; }
}

// A model authenticator for the self-test.
struct model {
  uint8_t pmk[32], aa[6], spa[6], anonce[32], gtk[16], igtk[16];
  uint8_t last[PIANO_WIFI_8021X_EAPOL_MAX];
  size_t last_len;
  int eapol_tx, keys, key_group_index;
  uint8_t tk[16], gtk_got[16], igtk_got[16];
  uint16_t igtk_index;
  uint64_t igtk_ipn;
  bool got_igtk;
};

static int model_send(void *ctx, uint16_t type, const void *body, size_t body_len, const void *tail, size_t tail_len)
{
  struct model *m = ctx;
  if (type == PIANO_WIFI_8021X_EAPOL_TX) { memcpy(m->last, tail, tail_len); m->last_len = tail_len; m->eapol_tx++; }
  if (type == PIANO_WIFI_8021X_KEY) {
    const struct piano_wifi_8021x_key *k = body;
    if (k->group && k->cipher == PIANO_WIFI_8021X_CIPHER_BIP_CMAC_128) {
      memcpy(m->igtk_got, k->key, 16);
      m->igtk_index = k->index;
      m->igtk_ipn = k->rsc;
      m->got_igtk = true;
    } else if (k->group) {
      memcpy(m->gtk_got, k->key, 16);
      m->key_group_index = k->index;
    } else {
      memcpy(m->tk, k->key, 16);
    }
    m->keys++;
  }
  (void)body_len;
  return 0;
}

static int self_test(void)
{
  printf("piano-wifi-supplicant self-test\n");
  struct profile invalid = {.ssid = "IEEE", .ssid_len = 4, .security = PIANO_WIFI_8021X_SEC_WPA2_PSK};
  memset(invalid.psk, 'a', 64);
  invalid.psk[63] = 'z';
  struct pmk_state bad = {0};
  check(!set_pmk_profile(&invalid, &bad) && !bad.have, "raw PSK requires two hex digits per byte");
  invalid.psk[63] = 'F';
  check(set_pmk_profile(&invalid, &bad) && bad.pmk[0] == 0xaa && bad.pmk[31] == 0xaf,
        "raw PSK decodes lower and upper case hex");
  wipe(&bad, sizeof bad);
  wipe(&invalid, sizeof invalid);
  static const uint8_t text[] = "ssid=fixture\r\nsecurity=wpa2-psk\r\npsk=fixture-only\r\n";
  struct profile parsed;
  check(!parse_profile(text, sizeof text - 1, &parsed) && parsed.ssid_len == 7 &&
        !strcmp(parsed.psk, "fixture-only"), "complete profile uses shared parsing rules");
  check(parse_profile(text, sizeof text - 2, &parsed) != NULL &&
        parse_profile(text, 0, &parsed) != NULL, "truncated and empty profiles are refused");
  wipe(&parsed, sizeof parsed);
  struct piano_wifi_8021x_profile wire = {.version = PIANO_WIFI_8021X_PROFILE_VERSION, .ssid_len = 1,
                                          .security = 1, .psk_len = 9, .psk = "fixture1"};
  check(!profile_from_wire(&wire, &parsed), "a wire passphrase with an embedded NUL is refused");
  struct piano_wifi_8021x_profile wire_sae = {.version = PIANO_WIFI_8021X_PROFILE_VERSION, .ssid_len = 5,
                                              .security = PIANO_WIFI_8021X_SEC_WPA3_SAE, .psk_len = 8,
                                              .ssid = "Test!", .psk = "12345678"};
  check(profile_from_wire(&wire_sae, &parsed) && parsed.security == PIANO_WIFI_8021X_SEC_WPA3_SAE && parsed.psk_len == 8,
        "wire SAE passphrase (8..64 bytes) is accepted");
  uint8_t pmk[32];
  check(pmk_from_passphrase("password", (const uint8_t *)"IEEE", 4, pmk) == 0 &&
        hexeq(pmk, "f42c6fc52df0ebef9ebb4b90b38a5f902e83fe1b135a70e23aed762e9710a12e"), "PBKDF2: the PSK mapping's published vector");

  // RFC 3394 4.1: KEK 000102..0f wraps 00112233..ff.
  uint8_t kek[16], key[16], wrapped[24], back[16];
  for (int i = 0; i < 16; i++) { kek[i] = (uint8_t)i; key[i] = (uint8_t)(0x11 * i); }
  size_t wl = sizeof wrapped, bl = sizeof back;
  check(aes_wrap(kek, 16, key, 16, wrapped, &wl) == 0 && wl == 24 && hexeq(wrapped, "1fa68b0a8112b447aef34bd8fb5a7b829d3e862371d2cfe5"),
        "AES key wrap: RFC 3394's 128-bit vector");
  check(aes_unwrap(kek, 16, wrapped, 24, back, &bl) == 0 && bl == 16 && !memcmp(back, key, 16), "AES key unwrap gives it back");
  wrapped[3] ^= 1; bl = sizeof back;
  check(aes_unwrap(kek, 16, wrapped, 24, back, &bl) != 0, "AES key unwrap refuses a changed block");

  // RFC 4493 AES-128-CMAC vectors (empty, 16B, 40B).
  uint8_t cmac_k[16], cmac_m[64], cmac_out[16];
  hex_to_bytes("2b7e151628aed2a6abf7158809cf4f3c", cmac_k, 16);
  check(aes_cmac_128(cmac_k, NULL, 0, cmac_out) == 0 && hexeq(cmac_out, "bb1d6929e95937287fa37d129b756746"),
        "AES-CMAC: RFC 4493 empty vector");
  hex_to_bytes("6bc1bee22e409f96e93d7e117393172aae2d8a571e03ac9c9eb76fac45af8e5130c81c46a35ce411e5fbc1191a0a52ef", cmac_m, 48);
  check(aes_cmac_128(cmac_k, cmac_m, 16, cmac_out) == 0 && hexeq(cmac_out, "070a16b46b4d4144f79bdd9dd04a287c"),
        "AES-CMAC: RFC 4493 16-byte vector");
  check(aes_cmac_128(cmac_k, cmac_m, 40, cmac_out) == 0 && hexeq(cmac_out, "dfa66747de9ae63030ca32611497c827"),
        "AES-CMAC: RFC 4493 40-byte vector");

  // RFC 5869 Appendix A.1 HKDF-SHA256 vector.
  uint8_t hk_ikm[22], hk_salt[13], hk_info[10], hk_prk[32], hk_okm[42];
  memset(hk_ikm, 0x0b, sizeof hk_ikm);
  for (int i = 0; i < 13; i++) hk_salt[i] = (uint8_t)i;
  for (int i = 0; i < 10; i++) hk_info[i] = (uint8_t)(0xf0 + i);
  hkdf_extract_sha256(hk_salt, sizeof hk_salt, hk_ikm, sizeof hk_ikm, hk_prk);
  hkdf_expand_sha256(hk_prk, hk_info, sizeof hk_info, hk_okm, sizeof hk_okm);
  check(hexeq(hk_prk, "077709362c2e32df0ddc3f0dc47bba6390b6c73bb50f9c3122ec844ad7c2b3e5") &&
        hexeq(hk_okm, "3cb25f25faacd57a90434f64d0362f2a2d2d0a90cf1a5a4c5db02d56ecc4c5bf34007208d5b887185865"),
        "HKDF-SHA256: RFC 5869 Test Case 1");

  // P-256 ECC invariants + RFC 9380 Appendix J.1.1 SSWU vectors (P256_XMD:SHA-256_SSWU_RO_).
  init_ecc();
  ec_pt_t G = { .X = gP256_GX_mont, .Y = gP256_GY_mont, .Z = gModP.r1 }, ng, invg, sumg;
  u256_t n_minus_1 = P256_N, one = {{1, 0, 0, 0}};
  u256_sub_raw(&n_minus_1, &n_minus_1, &one);
  ec_mul(&ng, &G, &P256_N);
  ec_mul(&invg, &G, &n_minus_1);
  ec_add(&sumg, &G, &invg);
  uint8_t gxy[64], invxy[64];
  check(ec_is_infinity(&ng) && ec_is_infinity(&sumg) &&
        ec_to_be(&G, gxy) == 0 && ec_to_be(&invg, invxy) == 0 && memcmp(gxy, invxy, 32) == 0,
        "P-256 group order n*G = O and (n-1)*G = -G");

  static const struct {
    const char *u0, *u1, *q0x, *q0y, *q1x, *q1y, *px, *py;
  } sswu_vecs[] = {
    { "ad5342c66a6dd0ff080df1da0ea1c04b96e0330dd89406465eeba11582515009",
      "8c0f1d43204bd6f6ea70ae8013070a1518b43873bcd850aafa0a9e220e2eea5a",
      "ab640a12220d3ff283510ff3f4b1953d09fad35795140b1c5d64f313967934d5",
      "dccb558863804a881d4fff3455716c836cef230e5209594ddd33d85c565b19b1",
      "51cce63c50d972a6e51c61334f0f4875c9ac1cd2d3238412f84e31da7d980ef5",
      "b45d1a36d00ad90e5ec7840a60a4de411917fbe7c82c3949a6e699e5a1b66aac",
      "2c15230b26dbc6fc9a37051158c95b79656e17a1a920b11394ca91c44247d3e4",
      "8a7a74985cc5c776cdfe4b1f19884970453912e9d31528c060be9ab5c43e8415" },
    { "afe47f2ea2b10465cc26ac403194dfb68b7f5ee865cda61e9f3e07a537220af1",
      "379a27833b0bfe6f7bdca08e1e83c760bf9a338ab335542704edcd69ce9e46e0",
      "5219ad0ddef3cc49b714145e91b2f7de6ce0a7a7dc7406c7726c7e373c58cb48",
      "7950144e52d30acbec7b624c203b1996c99617d0b61c2442354301b191d93ecf",
      "019b7cb4efcfeaf39f738fe638e31d375ad6837f58a852d032ff60c69ee3875f",
      "589a62d2b22357fed5449bc38065b760095ebe6aeac84b01156ee4252715446e",
      "0bb8b87485551aa43ed54f009230450b492fead5f1cc91658775dac4a3388a0f",
      "5c41b3d0731a27a7b14bc0bf0ccded2d8751f83493404c84a88e71ffd424212e" },
    { "0fad9d125a9477d55cf9357105b0eb3a5c4259809bf87180aa01d651f53d312c",
      "b68597377392cd3419d8fcc7d7660948c8403b19ea78bbca4b133c9d2196c0fb",
      "a17bdf2965eb88074bc01157e644ed409dac97cfcf0c61c998ed0fa45e79e4a2",
      "4f1bc80c70d411a3cc1d67aeae6e726f0f311639fee560c7f5a664554e3c9c2e",
      "7da48bb67225c1a17d452c983798113f47e438e4202219dd0715f8419b274d66",
      "b765696b2913e36db3016c47edb99e24b1da30e761a8a3215dc0ec4d8f96e6f9",
      "65038ac8f2b1def042a5df0b33b1f4eca6bff7cb0f9c6c1526811864e544ed80",
      "cad44d40a656e7aff4002a8de287abc8ae0482b5ae825822bb870d6df9b56ca3" },
  };
  bool sswu_ok = true;
  for (size_t i = 0; i < sizeof sswu_vecs / sizeof sswu_vecs[0]; i++) {
    uint8_t u0b[32], u1b[32], q0b[64], q1b[64], pb[64];
    u256_t u0, u1;
    hex_to_bytes(sswu_vecs[i].u0, u0b, 32); hex_to_bytes(sswu_vecs[i].u1, u1b, 32);
    u256_from_be(&u0, u0b); u256_from_be(&u1, u1b);
    ec_pt_t Q0, Q1, P;
    sae_sswu_p256(&Q0, &u0);
    sae_sswu_p256(&Q1, &u1);
    ec_add(&P, &Q0, &Q1);
    if (ec_to_be(&Q0, q0b) != 0 || ec_to_be(&Q1, q1b) != 0 || ec_to_be(&P, pb) != 0 ||
        !hexeq(q0b, sswu_vecs[i].q0x) || !hexeq(q0b + 32, sswu_vecs[i].q0y) ||
        !hexeq(q1b, sswu_vecs[i].q1x) || !hexeq(q1b + 32, sswu_vecs[i].q1y) ||
        !hexeq(pb, sswu_vecs[i].px) || !hexeq(pb + 32, sswu_vecs[i].py))
      sswu_ok = false;
  }
  check(sswu_ok, "P-256 SSWU + complete point addition: RFC 9380 Appendix J.1.1 vectors");

  // Full SAE H2E and H&P exchanges between STA and AP instances.
  const uint8_t sta_mac[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55}, ap_mac[6] = {0xc4, 0x92, 0xd9, 0x10, 0x20, 0x30};
  const char *sae_ssid = "ZTE-Test-5G", *sae_pw = "correct-horse-battery";
  for (int use_h2e = 0; use_h2e <= 1; use_h2e++) {
    struct sae_state sta = {0}, ap = {0};
    uint8_t c_sta[98], c_ap[98], cf_sta[34], cf_ap[34];
    bool ok = sae_start(&sta, 1, use_h2e != 0, (const uint8_t *)sae_ssid, strlen(sae_ssid),
                        sae_pw, strlen(sae_pw), sta_mac, ap_mac, NULL, NULL, c_sta) == 0 &&
              sae_start(&ap, 1, use_h2e != 0, (const uint8_t *)sae_ssid, strlen(sae_ssid),
                        sae_pw, strlen(sae_pw), ap_mac, sta_mac, NULL, NULL, c_ap) == 0 &&
              sae_handle_peer_commit(&sta, c_ap, cf_sta) == 0 &&
              sae_handle_peer_commit(&ap, c_sta, cf_ap) == 0 &&
              memcmp(sta.pmk, ap.pmk, 32) == 0 && memcmp(sta.pmkid, ap.pmkid, 16) == 0 &&
              sae_handle_peer_confirm(&sta, cf_ap) == 0 &&
              sae_handle_peer_confirm(&ap, cf_sta) == 0;
    check(ok, use_h2e ? "SAE H2E Group 19 full Commit/Confirm mutual key derivation"
                      : "SAE H&P Group 19 full Commit/Confirm mutual key derivation");
    // Ensure wrong password and reflection fail cleanly.
    struct sae_state bad_sta = {0};
    uint8_t c_bad[98], cf_bad[34];
    check(sae_start(&bad_sta, 1, use_h2e != 0, (const uint8_t *)sae_ssid, strlen(sae_ssid),
                    "wrong-passphrase", 16, sta_mac, ap_mac, NULL, NULL, c_bad) == 0 &&
          sae_handle_peer_commit(&bad_sta, c_ap, cf_bad) == 0 &&
          sae_handle_peer_confirm(&bad_sta, cf_ap) != 0 &&
          sae_handle_peer_commit(&sta, c_sta, cf_sta) < 0,
          use_h2e ? "SAE H2E rejects wrong passphrase and reflection"
                  : "SAE H&P rejects wrong passphrase and reflection");
    if (use_h2e) memcpy(pmk, sta.pmk, 32);
  }

  // WPA3-SAE 4-way handshake (AKM=8, Key Descriptor Version=0, AES-128-CMAC MIC, SHA-256 PTK, RSN+RSNXE, GTK+IGTK cipher=7).
  struct model ms = {0};
  memcpy(ms.pmk, pmk, 32);
  memcpy(ms.aa, ap_mac, 6); memcpy(ms.spa, sta_mac, 6);
  arc4random_buf(ms.anonce, 32); arc4random_buf(ms.gtk, 16); arc4random_buf(ms.igtk, 16);
  struct handshake hs = { .generation = 9, .security = PIANO_WIFI_8021X_SEC_WPA3_SAE, .pairwise = 4, .group = 4, .akm = 8 };
  memcpy(hs.aa, ms.aa, 6); memcpy(hs.spa, ms.spa, 6);
  const uint8_t sae_ap_rsn[] = {
    48, 20, 1, 0, 0x00, 0x0f, 0xac, 4, 1, 0, 0x00, 0x0f, 0xac, 4, 1, 0, 0x00, 0x0f, 0xac, 8, 0x80, 0x00,
    0xf4, 1, 0x20
  };
  uint8_t sae_own_rsn[43] = {
    48, 38, 1, 0, 0x00, 0x0f, 0xac, 4, 1, 0, 0x00, 0x0f, 0xac, 4, 1, 0, 0x00, 0x0f, 0xac, 8, 0xc0, 0x00, 1, 0
  };
  memset(sae_own_rsn + 24, 0x7a, 16);
  sae_own_rsn[40] = 0xf4; sae_own_rsn[41] = 1; sae_own_rsn[42] = 0x20;
  memcpy(hs.ap_rsn, sae_ap_rsn, sizeof sae_ap_rsn); hs.ap_rsn_len = sizeof sae_ap_rsn;
  memcpy(hs.own_rsn, sae_own_rsn, sizeof sae_own_rsn); hs.own_rsn_len = sizeof sae_own_rsn;
  check(rsn_has_h2e_rsnxe(hs.own_rsn, hs.own_rsn_len), "RSNXE H2E bit 5 detected on own_rsn");

  uint8_t f[512], replay[8] = {0, 0, 0, 0, 0, 0, 0, 1}, zero16[16] = {0};
  size_t n = build_key(f, 8, 0 | KI_PAIRWISE | KI_ACK, replay, ms.anonce, NULL, 0, zero16);
  check(on_eapol(ms.pmk, &hs, f, n, model_send, &ms) == 0 && ms.eapol_tx == 1 && hs.state == 1,
        "WPA3-SAE M1 (key_ver=0) answered with M2");
  struct handshake sa = hs;
  memcpy(sa.snonce, ms.last + K_NONCE, 32); memcpy(sa.anonce, ms.anonce, 32);
  derive_ptk(ms.pmk, &sa);
  uint8_t mic[16];
  check(mic_of(8, 0, sa.ptk, ms.last, ms.last_len, mic) == 0 && ct_memcmp(mic, ms.last + K_MIC, 16) == 0 &&
        be16(ms.last + K_INFO) == (0 | KI_PAIRWISE | KI_MIC) &&
        be16(ms.last + K_DATALEN) == sizeof sae_own_rsn &&
        memcmp(ms.last + K_DATA, sae_own_rsn, sizeof sae_own_rsn) == 0,
        "WPA3-SAE M2 CMAC MIC and RSN+PMKID+RSNXE key data verify");

  uint8_t kd[128]; size_t kl = 0;
  memcpy(kd, sae_ap_rsn, sizeof sae_ap_rsn); kl = sizeof sae_ap_rsn;
  kd[kl++] = 0xdd; kd[kl++] = 22; kd[kl++] = 0x00; kd[kl++] = 0x0f; kd[kl++] = 0xac; kd[kl++] = 1; kd[kl++] = 1; kd[kl++] = 0;
  memcpy(kd + kl, ms.gtk, 16); kl += 16;
  kd[kl++] = 0xdd; kd[kl++] = 28; kd[kl++] = 0x00; kd[kl++] = 0x0f; kd[kl++] = 0xac; kd[kl++] = 9;
  kd[kl++] = 4; kd[kl++] = 0; // KeyID 4 LE
  kd[kl++] = 0x22; kd[kl++] = 0x11; kd[kl++] = 0; kd[kl++] = 0; kd[kl++] = 0; kd[kl++] = 0; // IPN
  memcpy(kd + kl, ms.igtk, 16); kl += 16;
  kd[kl++] = 0xdd; while (kl % 8) kd[kl++] = 0;
  uint8_t wk[160]; size_t wkl = sizeof wk;
  aes_wrap(sa.ptk + 16, 16, kd, kl, wk, &wkl);
  replay[7] = 2;
  n = build_key(f, 8, 0 | KI_PAIRWISE | KI_ACK | KI_MIC | KI_INSTALL | KI_SECURE | KI_ENCRYPTED, replay, ms.anonce, wk, (uint16_t)wkl, sa.ptk);
  f[K_RSC] = 7;
  mic_of(8, 0, sa.ptk, f, n, f + K_MIC);
  check(on_eapol(ms.pmk, &hs, f, n, model_send, &ms) == 1 && ms.eapol_tx == 2 && hs.state == 2 &&
        ms.keys == 3 && !memcmp(ms.tk, sa.ptk + 32, 16) && !memcmp(ms.gtk_got, ms.gtk, 16) &&
        ms.got_igtk && ms.igtk_index == 4 && ms.igtk_ipn == 0x1122ULL && !memcmp(ms.igtk_got, ms.igtk, 16),
        "WPA3-SAE M3 installs PTK, GTK, IGTK (BIP-CMAC-128) and answers with M4");

  // Legacy WPA2-PSK 4-way handshake regression check.
  struct model m = {0};
  pmk_from_passphrase("password", (const uint8_t *)"IEEE", 4, m.pmk);
  for (int i = 0; i < 6; i++) { m.aa[i] = (uint8_t)(0x02 + i); m.spa[i] = (uint8_t)(0x12 + i); }
  arc4random_buf(m.anonce, 32); arc4random_buf(m.gtk, 16);
  struct handshake h = { .generation = 7, .security = PIANO_WIFI_8021X_SEC_WPA2_PSK, .pairwise = 4, .group = 4, .akm = 2 };
  memcpy(h.aa, m.aa, 6); memcpy(h.spa, m.spa, 6);
  const uint8_t rsn[] = {48, 20, 1, 0, 0x00, 0x0f, 0xac, 4, 1, 0, 0x00, 0x0f, 0xac, 4, 1, 0, 0x00, 0x0f, 0xac, 2, 0, 0};
  memcpy(h.ap_rsn, rsn, sizeof rsn); h.ap_rsn_len = sizeof rsn;
  memcpy(h.own_rsn, rsn, sizeof rsn); h.own_rsn_len = sizeof rsn;
  replay[7] = 1;
  n = build_key(f, 2, 2 | KI_PAIRWISE | KI_ACK, replay, m.anonce, NULL, 0, zero16);
  check(on_eapol(m.pmk, &h, f, n, model_send, &m) == 0 && m.eapol_tx == 1 && h.state == 1, "WPA2 M1 answered with M2");
  struct handshake a = h;
  memcpy(a.snonce, m.last + K_NONCE, 32); memcpy(a.anonce, m.anonce, 32);
  derive_ptk(m.pmk, &a);
  kl = 0; memcpy(kd, rsn, sizeof rsn); kl = sizeof rsn;
  kd[kl++] = 0xdd; kd[kl++] = 22; kd[kl++] = 0x00; kd[kl++] = 0x0f; kd[kl++] = 0xac; kd[kl++] = 1; kd[kl++] = 1; kd[kl++] = 0;
  memcpy(kd + kl, m.gtk, 16); kl += 16;
  kd[kl++] = 0xdd; while (kl % 8) kd[kl++] = 0;
  wkl = sizeof wk; aes_wrap(a.ptk + 16, 16, kd, kl, wk, &wkl);
  replay[7] = 2;
  n = build_key(f, 2, 2 | KI_PAIRWISE | KI_ACK | KI_MIC | KI_INSTALL | KI_SECURE | KI_ENCRYPTED, replay, m.anonce, wk, (uint16_t)wkl, a.ptk);
  f[K_RSC] = 5; mic_of(2, 2, a.ptk, f, n, f + K_MIC);
  check(on_eapol(m.pmk, &h, f, n, model_send, &m) == 1 && !memcmp(m.tk, a.ptk + 32, 16) && !memcmp(m.gtk_got, m.gtk, 16),
        "WPA2 M3 installs PTK and GTK");
  printf("%s: %d failure(s)\n", gFails ? "FAIL" : "PASS", gFails);
  return gFails ? 1 : 0;
}

int main(int argc, char **argv)
{
  const char *profile = DEFAULT_PROFILE;
  bool once = false;
  for (int i = 1; i < argc; i++) {
    if (!strcmp(argv[i], "--self-test")) return self_test();
    if (!strcmp(argv[i], "--profile") && i + 1 < argc) profile = argv[++i];
    else if (!strcmp(argv[i], "--once")) once = true;
    else { fprintf(stderr, "usage: piano-wifi-supplicant [--profile FILE] [--once] | --self-test\n"); return 64; }
  }
  if (geteuid() != 0) { fprintf(stderr, "piano-wifi-supplicant: run as root\n"); return 1; }
  openlog("piano-wifi-supplicant", LOG_PID, LOG_DAEMON);
  gSyslog = true;
  return run(profile, once);
}
