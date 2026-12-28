/*
 * Multi-part AEAD messages through the ZZ9000 provider, compared with
 * OpenSSL's default provider: data split over several updates, in place, with
 * the tag set before or after the data, and the calls libssh2 makes for
 * SSH's AES-GCM (SET_IV_FIXED with length -1, IV_GEN, EVP_Cipher).
 *
 * Built twice: as the host provider, where the software reference takes the
 * place of the card, and with ZZ9K_PROVIDER_OFFLOAD and the stand-in card
 * below, which counts what reaches it.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "zz9k_provider.h"

#include <openssl/evp.h>
#include <openssl/provider.h>

#include <stdio.h>
#include <string.h>

#define MAX_MSG 20000

#ifdef ZZ9K_PROVIDER_OFFLOAD
#include "zz9k/abi.h"
#include "zz9k-crypto-soft.h"
#include "zz9k_offload.h"

static int card;
static int card_calls;

void *zz9k_offload_open(unsigned int *service_flags)
{
  *service_flags = ZZ9K_SERVICE_FLAG_CRYPTO_AES_GCM;
  return &card;
}

void zz9k_offload_close(void *ctx) { (void)ctx; }

int zz9k_offload_x25519(void *ctx, unsigned char out[32],
                        const unsigned char scalar[32],
                        const unsigned char point[32])
{
  (void)ctx; (void)out; (void)scalar; (void)point;
  return -1;
}

int zz9k_offload_p256_derive(void *ctx, unsigned char out[32],
                             const unsigned char scalar[32],
                             const unsigned char peer[65])
{
  (void)ctx; (void)out; (void)scalar; (void)peer;
  return -1;
}

int zz9k_offload_p256_keygen(void *ctx, unsigned char pub[65],
                             const unsigned char scalar[32])
{
  (void)ctx; (void)pub; (void)scalar;
  return -1;
}

int zz9k_offload_verify(void *ctx, unsigned int algorithm,
                        const unsigned char *hash, const unsigned char *sig,
                        unsigned int siglen, const unsigned char *key,
                        unsigned int keylen, int *valid)
{
  (void)ctx; (void)algorithm; (void)hash; (void)sig; (void)siglen;
  (void)key; (void)keylen; (void)valid;
  return -1;
}

/* Like the card: the output is written only when the operation succeeds. */
int zz9k_offload_aead(void *ctx, int aes, unsigned int keylen, int decrypt,
                      const unsigned char *key, const unsigned char *iv,
                      const unsigned char *aad, unsigned int aadlen,
                      const unsigned char *in, unsigned int inlen,
                      unsigned char *out, unsigned char *tag)
{
  static unsigned char tmp[MAX_MSG];
  int ok = 1;

  (void)ctx;
  if (inlen > sizeof(tmp)) {
    return -1;
  }
  if (aes && decrypt) {
    ok = zz9k_soft_aes_gcm_decrypt(tmp, in, inlen, aad, aadlen, tag, key,
                                   keylen, iv);
  } else if (aes) {
    ok = zz9k_soft_aes_gcm_encrypt(tmp, tag, in, inlen, aad, aadlen, key,
                                   keylen, iv);
  } else if (decrypt) {
    ok = zz9k_soft_chacha20_poly1305_decrypt(tmp, in, inlen, aad, aadlen, tag,
                                             key, iv);
  } else {
    zz9k_soft_chacha20_poly1305_encrypt(tmp, tag, in, inlen, aad, aadlen, key,
                                        iv);
  }
  if (!ok) {
    return -1;
  }
  memcpy(out, tmp, inlen);
  card_calls++;
  return 1;
}
#endif

static unsigned char plain[MAX_MSG];
static const unsigned char aad[] = "additional data";
static unsigned char key[32], iv[12];
static int failures;

#define CHECK(cond, ...)                      \
  do {                                        \
    if (!(cond)) {                            \
      printf("FAIL %s:%d: ", __FILE__, __LINE__); \
      printf(__VA_ARGS__);                    \
      printf("\n");                           \
      failures++;                             \
    }                                         \
  } while (0)

enum { TAG_FIRST, TAG_LAST };

/* One message in updates of the given sizes, the last size repeating. Works
 * in place in `buf`. Returns whether every step succeeded. */
static int run(EVP_CIPHER_CTX *ctx, int enc, unsigned char *buf, int len,
               const int *split, int nsplit, int tag_when, unsigned char *tag)
{
  int n, done = 0, i = 0;

  if (EVP_CipherInit_ex2(ctx, NULL, NULL, iv, enc, NULL) <= 0) return 0;
  if (!enc && tag_when == TAG_FIRST &&
      EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_AEAD_SET_TAG, 16, tag) <= 0) return 0;
  if (EVP_CipherUpdate(ctx, NULL, &n, aad, 5) <= 0 ||
      EVP_CipherUpdate(ctx, NULL, &n, aad + 5, sizeof(aad) - 5) <= 0) return 0;
  while (done < len) {
    int part = split[i < nsplit ? i : nsplit - 1];
    if (part > len - done) part = len - done;
    if (EVP_CipherUpdate(ctx, buf + done, &n, buf + done, part) <= 0 ||
        n != part) return 0;
    done += part;
    i++;
  }
  if (!enc && tag_when == TAG_LAST &&
      EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_AEAD_SET_TAG, 16, tag) <= 0) return 0;
  if (EVP_CipherFinal_ex(ctx, buf + len, &n) <= 0 || n != 0) return 0;
  return !enc || EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_AEAD_GET_TAG, 16, tag) > 0;
}

static EVP_CIPHER_CTX *new_ctx(OSSL_LIB_CTX *lib, const char *name,
                               const char *prop, int enc)
{
  EVP_CIPHER *c = EVP_CIPHER_fetch(lib, name, prop);
  EVP_CIPHER_CTX *ctx = EVP_CIPHER_CTX_new();

  if (c == NULL || EVP_CipherInit_ex2(ctx, c, key, NULL, enc, NULL) <= 0) {
    printf("FAIL: no %s with %s\n", name, prop);
    EVP_CIPHER_CTX_free(ctx);
    ctx = NULL;
    failures++;
  }
  EVP_CIPHER_free(c);
  return ctx;
}

static void test_splits(OSSL_LIB_CTX *lib, const char *name)
{
  static const int splits[][3] = {
    { MAX_MSG }, { 16 }, { 1, 15, 17 }, { 4096, 1, 4096 }, { 2048, 16, 5000 },
    { 5, 8192, 3 }
  };
  static const int lens[] = { 0, 1, 16, 2047, 2048, 2049, 4097, MAX_MSG };
  static unsigned char want[MAX_MSG + 16], buf[MAX_MSG + 16];
  unsigned char want_tag[16], tag[16];
  EVP_CIPHER_CTX *ref = new_ctx(lib, name, "provider=default", 1);
  EVP_CIPHER_CTX *e = new_ctx(lib, name, "provider=zz9000", 1);
  EVP_CIPHER_CTX *d = new_ctx(lib, name, "provider=zz9000", 0);
  size_t s, l;
  int when;

  for (s = 0; ref && e && d && s < sizeof(splits) / sizeof(splits[0]); s++) {
    int nsplit = splits[s][1] ? 3 : 1;
    for (l = 0; l < sizeof(lens) / sizeof(lens[0]); l++) {
      int len = lens[l];
      iv[3]++;                       /* contexts are reused, nonces are not */
      memcpy(want, plain, len);
      CHECK(run(ref, 1, want, len, splits[0], 1, 0, want_tag), "reference");
      memcpy(buf, plain, len);
      CHECK(run(e, 1, buf, len, splits[s], nsplit, 0, tag) &&
            !memcmp(buf, want, len) && !memcmp(tag, want_tag, 16),
            "%s encrypt, split %d, %d bytes", name, (int)s, len);
      for (when = TAG_FIRST; when <= TAG_LAST; when++) {
        memcpy(buf, want, len);
        memcpy(tag, want_tag, 16);
        CHECK(run(d, 0, buf, len, splits[s], nsplit, when, tag) &&
              !memcmp(buf, plain, len),
              "%s decrypt, split %d, %d bytes, tag %d", name, (int)s, len,
              when);
        memcpy(buf, want, len);
        tag[7] ^= 1;
        CHECK(!run(d, 0, buf, len, splits[s], nsplit, when, tag),
              "%s bad tag accepted, split %d, %d bytes", name, (int)s, len);
        if (len > 0) {
          memcpy(buf, want, len);
          memcpy(tag, want_tag, 16);
          buf[len - 1] ^= 1;
          CHECK(!run(d, 0, buf, len, splits[s], nsplit, when, tag),
                "%s changed data accepted, split %d, %d bytes", name, (int)s,
                len);
        }
      }
    }
  }
  /* Data after a message whose tag already matched. */
  if (ref && d) {
    int two[2] = { 4096, 16 };
    memcpy(want, plain, 4112);
    CHECK(run(ref, 1, want, 4096, splits[0], 1, 0, want_tag), "reference");
    CHECK(!run(d, 0, want, 4112, two, 2, TAG_FIRST, want_tag),
          "%s accepted data after the message", name);
  }
  EVP_CIPHER_CTX_free(ref);
  EVP_CIPHER_CTX_free(e);
  EVP_CIPHER_CTX_free(d);
}

/* One SSH packet the way libssh2 1.11 does it: 4 bytes of AAD, 16-byte
 * blocks, success judged by EVP_Cipher() != -1. */
static int ssh_packet(EVP_CIPHER_CTX *ctx, int enc, unsigned char *buf,
                      int len, unsigned char *tag)
{
  unsigned char last_iv[1];
  int i;

  if (EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_IV_GEN, 1, last_iv) <= 0) return 0;
  if (!enc &&
      EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_TAG, 16, tag) <= 0) return 0;
  if (EVP_Cipher(ctx, NULL, buf, 4) == -1) return 0;
  for (i = 4; i < len; i += 16) {
    if (EVP_Cipher(ctx, buf + i, buf + i, 16) != 16) return 0;
  }
  if (EVP_Cipher(ctx, NULL, NULL, 0) == -1) return 0;
  return !enc || EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_GET_TAG, 16, tag) > 0;
}

static void test_ssh(OSSL_LIB_CTX *lib, const char *name)
{
  static unsigned char want[MAX_MSG], buf[MAX_MSG];
  unsigned char start[12], want_tag[16], tag[16];
  EVP_CIPHER_CTX *ref = new_ctx(lib, name, "provider=default", 1);
  EVP_CIPHER_CTX *e = new_ctx(lib, name, "provider=zz9000", 1);
  EVP_CIPHER_CTX *d = new_ctx(lib, name, "provider=zz9000", 0);
  int i;

  memset(start, 0xff, sizeof(start));   /* the counter wraps on the way */
  if (ref && e && d) {
    CHECK(EVP_CIPHER_CTX_ctrl(ref, EVP_CTRL_GCM_SET_IV_FIXED, -1, start) > 0 &&
          EVP_CIPHER_CTX_ctrl(e, EVP_CTRL_GCM_SET_IV_FIXED, -1, start) > 0 &&
          EVP_CIPHER_CTX_ctrl(d, EVP_CTRL_GCM_SET_IV_FIXED, -1, start) > 0,
          "%s SET_IV_FIXED -1", name);
    for (i = 1; i <= 5; i++) {
      int len = 4 + i * 1024;
      memcpy(want, plain, len);
      memcpy(buf, plain, len);
      CHECK(ssh_packet(ref, 1, want, len, want_tag), "reference packet");
      CHECK(ssh_packet(e, 1, buf, len, tag) && !memcmp(buf, want, len) &&
            !memcmp(tag, want_tag, 16), "%s packet %d encrypt", name, i);
      if (i == 5) tag[0] ^= 1;
      CHECK(ssh_packet(d, 0, buf, len, tag) == (i != 5),
            "%s packet %d decrypt", name, i);
      CHECK(i == 5 || !memcmp(buf, plain, len), "%s packet %d data", name, i);
    }
  }
  EVP_CIPHER_CTX_free(ref);
  EVP_CIPHER_CTX_free(e);
  EVP_CIPHER_CTX_free(d);
}

int main(void)
{
  static const char *const names[] = { "AES-128-GCM", "AES-256-GCM",
                                       "ChaCha20-Poly1305" };
  OSSL_LIB_CTX *lib = OSSL_LIB_CTX_new();
  size_t i;

  if (lib == NULL ||
      !OSSL_PROVIDER_add_builtin(lib, ZZ9K_PROVIDER_NAME, zz9k_provider_init) ||
      OSSL_PROVIDER_load(lib, ZZ9K_PROVIDER_NAME) == NULL ||
      OSSL_PROVIDER_load(lib, "default") == NULL) {
    printf("FAIL: provider registration\n");
    return 1;
  }
  for (i = 0; i < sizeof(plain); i++) plain[i] = (unsigned char)(i * 131 >> 3);
  for (i = 0; i < sizeof(key); i++) key[i] = (unsigned char)(i * 7 + 1);

  for (i = 0; i < 3; i++) test_splits(lib, names[i]);
  for (i = 0; i < 2; i++) test_ssh(lib, names[i]);

#ifdef ZZ9K_PROVIDER_OFFLOAD
  /* Whole messages at the threshold go to the card, smaller ones do not. */
  {
    static unsigned char buf[2048 + 16];
    EVP_CIPHER_CTX *e = new_ctx(lib, names[0], "provider=zz9000", 1);
    EVP_CIPHER_CTX *d = new_ctx(lib, names[0], "provider=zz9000", 0);
    unsigned char tag[16];
    int whole = MAX_MSG;

    CHECK(card_calls > 0, "nothing reached the card");
    iv[4]++;
    card_calls = 0;
    CHECK(run(e, 1, buf, 2047, &whole, 1, 0, tag) && card_calls == 0,
          "2047 bytes: %d card calls", card_calls);
    iv[4]++;
    CHECK(run(e, 1, buf, 2048, &whole, 1, 0, tag) && card_calls == 1,
          "2048 bytes: %d card calls", card_calls);
    CHECK(run(d, 0, buf, 2048, &whole, 1, TAG_FIRST, tag) && card_calls == 2,
          "2048 bytes back: %d card calls", card_calls);
    EVP_CIPHER_CTX_free(e);
    EVP_CIPHER_CTX_free(d);
  }
#endif

  OSSL_LIB_CTX_free(lib);
  if (failures == 0) printf("provider_aead_stream_test: passed\n");
  return failures != 0;
}
