/*
 * ZZ9000 OpenSSL provider — hardware offload backend.
 *
 * These helpers marshal a provider operation into ZZ9000 SDK shared buffers,
 * run it through the SDK (zz9k_crypto_kx / _aead / _verify), and copy the
 * result back. They are compiled into the provider only for the Amiga target
 * (where the SDK and an open ZZ9KContext exist); the host build leaves
 * ZZ9K_PROVIDER_OFFLOAD undefined and the provider uses the software reference
 * directly. Each operation returns 1 when the offload ran and produced a
 * result, or -1 when it could not run (allocation/mailbox error) so the caller
 * can fall back to software. Verify helpers set *valid on success.
 *
 * Every operation lays its inputs and output out in one shared buffer (a
 * slab) at 16-byte aligned offsets. The context keeps one persistent slab,
 * allocated at open with room for every key exchange and for ECDSA P-256
 * verification, so unless a timeout retires it (below) those do not allocate
 * after open. An operation that needs more room (AEAD records, RSA
 * verification) differs by bus:
 *
 * - Zorro III: the persistent slab grows to the exact size and stays, so the
 *   warm path touches the mailbox only for the crypto call itself.
 * - Zorro II: the slab comes from the small host-window heap that every
 *   CPU-visible SDK client shares, so the operation allocates a slab of its
 *   own and frees it when it returns. Each AmiSSL task has its own context;
 *   persistent growth there let a few TLS clients hold the whole window.
 *
 * After a timeout the card may still be working on the slab, so it is not
 * used again: it is freed, or kept as stale when the card still pins it.
 * Nothing starts while a stale slab is outstanding; it is retried before
 * each operation and at close.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "zz9k_offload.h"

#include "zz9k/host.h"
#include "zz9k/crypto.h"
#include "zz9k/abi.h"

#include <stdlib.h>
#include <string.h>

/* Debug output for a key exchange the card did not complete. On AmigaOS it
 * goes through debug.lib's KPutStr (RawPutChar), so Sushi, a serial terminal
 * or ZZDebugOut shows it; AmiSSL links debug.lib into every OS3 build. The
 * host test defines ZZ9K_OFFLOAD_DEBUG_PUT to capture the lines. */
#ifndef ZZ9K_OFFLOAD_DEBUG_PUT
#if defined(__amigaos__) || defined(__amiga__) || defined(__AMIGA__)
#include <exec/types.h>
#include <clib/debug_protos.h>
#define ZZ9K_OFFLOAD_DEBUG_PUT(text) KPutStr(text)
#else
#define ZZ9K_OFFLOAD_DEBUG_PUT(text) ((void)(text))
#endif
#endif

#define ZZ9K_OFFLOAD_LOG_BYTES 112U

#define ZZ9K_OFFLOAD_ALIGN 16U

/* Persistent slab size: the largest fixed layout. P-256 derive needs
 * 32 + 80 + 32 = 144 bytes, ECDSA P-256 verification 32 + 64 + 80 = 176. */
#define ZZ9K_OFFLOAD_PERSIST_BYTES 192U

/* AES-GCM and ChaCha20-Poly1305 nonce and tag sizes. */
#define ZZ9K_OFFLOAD_NONCE_BYTES 12U
#define ZZ9K_OFFLOAD_TAG_BYTES 16U

/* The provider-local verify ids mirror the ABI enum so the operation files can
 * stay free of SDK headers; these compile-time checks (portable to gcc 2.95,
 * which builds this file inside amissl.library) keep the two in lockstep. */
typedef char zz9k_offload_assert_ecdsa_id[
    (ZZ9K_OFFLOAD_VERIFY_ECDSA_P256 == ZZ9K_CRYPTO_VERIFY_ECDSA_P256_SHA256)
        ? 1 : -1];
typedef char zz9k_offload_assert_rsa_id[
    (ZZ9K_OFFLOAD_VERIFY_RSA_PKCS1 == ZZ9K_CRYPTO_VERIFY_RSA_PKCS1_2048_SHA256)
        ? 1 : -1];

typedef struct {
  ZZ9KContext *sdk;
  int in_use;               /* reentrancy guard; provider contexts are
                               per-task (AmiSSL initialises per task), so a
                               plain flag suffices */
  int release_after_use;    /* Zorro II: free oversize slabs per operation */
  ZZ9KSharedBuffer slab;    /* persistent slab, or empty after a timeout */
  uint32_t stale;           /* handle the card still holds, or 0 */
} ZZ9KOffloadCtx;

/* The slab one operation works in. */
typedef struct {
  ZZ9KSharedBuffer buf;
  int temporary;            /* freed when the operation returns */
  int timed_out;            /* the card may still read or write it */
  int status;               /* why no slab could be had */
} ZZ9KOffloadSlab;

static void zz9k_offload_log_append(char *line, const char *text)
{
  size_t used = strlen(line);
  size_t len = strlen(text);

  if (len > ZZ9K_OFFLOAD_LOG_BYTES - 1U - used) {
    len = ZZ9K_OFFLOAD_LOG_BYTES - 1U - used;
  }
  memcpy(line + used, text, len);
  line[used + len] = '\0';
}

/* One line per failed key exchange: the operation, what went wrong and, when
 * the SDK returned one, the status. The caller then computes the result in
 * software. A status below 0 means none. */
static void zz9k_offload_log_failure(const char *op, const char *reason,
                                     int status)
{
  char line[ZZ9K_OFFLOAD_LOG_BYTES];
  char digits[12];
  char *p;
  unsigned long value;

  line[0] = '\0';
  zz9k_offload_log_append(line, "ZZ9000 AmiSSL: ");
  zz9k_offload_log_append(line, op);
  zz9k_offload_log_append(line, " on the card failed: ");
  zz9k_offload_log_append(line, reason);
  if (status >= 0) {
    value = (unsigned long)status;
    p = digits + sizeof(digits) - 1;
    *p = '\0';
    do {
      *--p = (char)('0' + (int)(value % 10UL));
      value /= 10UL;
    } while (value != 0UL);
    zz9k_offload_log_append(line, " ");
    zz9k_offload_log_append(line, zz9k_status_name(status));
    zz9k_offload_log_append(line, " (");
    zz9k_offload_log_append(line, p);
    zz9k_offload_log_append(line, ")");
  }
  zz9k_offload_log_append(line, ", using software\n");
  ZZ9K_OFFLOAD_DEBUG_PUT(line);
}

/* Reserve `len` bytes at the next aligned offset of a layout whose end is
 * *cursor (always aligned). Returns 0 when the layout would overflow. */
static int zz9k_offload_place(uint32_t *cursor, uint32_t len,
                              uint32_t *offset)
{
  uint32_t start = *cursor;

  if (len > 0xffffffffUL - (ZZ9K_OFFLOAD_ALIGN - 1U) - start) {
    return 0;
  }
  *offset = start;
  *cursor = start + ((len + ZZ9K_OFFLOAD_ALIGN - 1U) &
                     ~(ZZ9K_OFFLOAD_ALIGN - 1U));
  return 1;
}

/* Free a slab. When the card refuses (a timed-out task still pins it) or the
 * free itself times out, the slab is kept as stale and retried later. */
static void zz9k_offload_release(ZZ9KOffloadCtx *o, uint32_t handle)
{
  int status = zz9k_free_shared(o->sdk, handle);

  if (status == ZZ9K_STATUS_BUSY || status == ZZ9K_STATUS_TIMEOUT) {
    o->stale = handle;
  }
}

/* Retry the stale free. BAD_HANDLE means a free that timed out on the host
 * did complete on the card. True when nothing stale is left. */
static int zz9k_offload_reap(ZZ9KOffloadCtx *o)
{
  if (o->stale != 0U) {
    int status = zz9k_free_shared(o->sdk, o->stale);

    if (status == ZZ9K_STATUS_OK || status == ZZ9K_STATUS_BAD_HANDLE) {
      o->stale = 0U;
    }
  }
  return o->stale == 0U;
}

/* Point `s` at a slab of at least `need` bytes: the persistent one when it is
 * big enough; otherwise a temporary one on Zorro II, or a persistent one
 * (re)allocated, no smaller than the open size, on Zorro III. Operations
 * start only with nothing stale and release at most one slab, so a single
 * stale slot is enough: a slab whose release fails is never used again. */
static int zz9k_offload_slab(ZZ9KOffloadCtx *o, uint32_t need,
                             ZZ9KOffloadSlab *s)
{
  if (need == 0U) {
    need = ZZ9K_OFFLOAD_ALIGN;
  }
  if (o->slab.handle != 0U && o->slab.length >= need) {
    s->buf = o->slab;
    return 1;
  }
  if (o->release_after_use && need > ZZ9K_OFFLOAD_PERSIST_BYTES) {
    s->status = zz9k_alloc_shared(o->sdk, need, ZZ9K_OFFLOAD_ALIGN,
                                  ZZ9K_ALLOC_HOST_WINDOW, &s->buf);
    if (s->status != ZZ9K_STATUS_OK) {
      memset(&s->buf, 0, sizeof(s->buf));
      return 0;
    }
    s->temporary = 1;
    return 1;
  }
  if (o->slab.handle != 0U) {
    zz9k_offload_release(o, o->slab.handle);
    memset(&o->slab, 0, sizeof(o->slab));
    if (o->stale != 0U) {
      s->status = ZZ9K_STATUS_BUSY;
      return 0;
    }
  }
  if (need < ZZ9K_OFFLOAD_PERSIST_BYTES) {
    need = ZZ9K_OFFLOAD_PERSIST_BYTES;
  }
  s->status = zz9k_alloc_shared(o->sdk, need, ZZ9K_OFFLOAD_ALIGN,
                                ZZ9K_ALLOC_HOST_WINDOW, &o->slab);
  if (s->status != ZZ9K_STATUS_OK) {
    memset(&o->slab, 0, sizeof(o->slab));
    return 0;
  }
  s->buf = o->slab;
  return 1;
}

/* Start an operation. While a stale slab is outstanding the card is still
 * running a timed-out task, so the operation does not start. */
static ZZ9KOffloadCtx *zz9k_offload_acquire(void *vctx, ZZ9KOffloadSlab *s)
{
  ZZ9KOffloadCtx *o = (ZZ9KOffloadCtx *)vctx;
  memset(s, 0, sizeof(*s));
  if (o == NULL || o->in_use || !zz9k_offload_reap(o)) {
    return NULL;
  }
  o->in_use = 1;
  return o;
}

/* End an operation: free a temporary slab, and retire the persistent slab
 * if the card may still write into it after a timeout, because the next
 * operation lays different data over the same bytes. */
static void zz9k_offload_finish(ZZ9KOffloadCtx *o, ZZ9KOffloadSlab *s)
{
  if (s->temporary) {
    zz9k_offload_release(o, s->buf.handle);
  } else if (s->timed_out && s->buf.handle != 0U &&
             s->buf.handle == o->slab.handle) {
    memset(&o->slab, 0, sizeof(o->slab));
    zz9k_offload_release(o, s->buf.handle);
  }
  o->in_use = 0;
}

/* A momentarily busy mailbox is worth a bounded retry: the crypto ops are pure
 * functions of their inputs (same scalar/key/nonce/point -> same output), so
 * re-issuing is safe. A full TIMEOUT is not retried; under bus contention it
 * would just burn another wall-clock budget before falling back to software. */
#define ZZ9K_OFFLOAD_MAX_ATTEMPTS 3

static int zz9k_offload_transient(int status)
{
  return status == ZZ9K_STATUS_BUSY;
}

static int zz9k_offload_run_kx(ZZ9KContext *sdk, const ZZ9KCryptoKxDesc *desc,
                               ZZ9KCryptoResult *result)
{
  int attempts = ZZ9K_OFFLOAD_MAX_ATTEMPTS;
  int st;
  do {
    st = zz9k_crypto_kx(sdk, desc, result);
  } while (st != ZZ9K_STATUS_OK && zz9k_offload_transient(st) && --attempts > 0);
  return st;
}

static int zz9k_offload_run_aead(ZZ9KContext *sdk,
                                 const ZZ9KCryptoAeadDesc *desc,
                                 ZZ9KCryptoResult *result)
{
  int attempts = ZZ9K_OFFLOAD_MAX_ATTEMPTS;
  int st;
  do {
    st = zz9k_crypto_aead(sdk, desc, result);
  } while (st != ZZ9K_STATUS_OK && zz9k_offload_transient(st) && --attempts > 0);
  return st;
}

static int zz9k_offload_run_verify(ZZ9KContext *sdk,
                                   const ZZ9KCryptoVerifyDesc *desc, int *valid)
{
  int attempts = ZZ9K_OFFLOAD_MAX_ATTEMPTS;
  int st;
  do {
    st = zz9k_crypto_verify(sdk, desc, valid);
  } while (st != ZZ9K_STATUS_OK && zz9k_offload_transient(st) && --attempts > 0);
  return st;
}

void *zz9k_offload_open(unsigned int *service_flags)
{
  ZZ9KContext *sdk = NULL;
  ZZ9KServiceInfo svc;
  ZZ9KOffloadCtx *o;

  if (service_flags != NULL) {
    *service_flags = 0U;
  }
  /* Diagnostic kill switch: with ENV:ZZ9K_DISABLE_OFFLOAD set, the provider
   * still loads and is preferred, but never touches the board — every
   * operation runs in the portable software reference. Lets a failure be
   * bisected on hardware between the firmware-offload marshalling and the
   * provider/software glue without rebuilding. */
  if (getenv("ZZ9K_DISABLE_OFFLOAD") != NULL) {
    return NULL;
  }
  if (zz9k_open(&sdk) != ZZ9K_STATUS_OK) {
    return NULL;
  }
  /* A board without the crypto service must behave exactly like an absent
   * board, or every operation would pay a failing mailbox round trip before
   * its software fallback. */
  if (zz9k_query_service(sdk, ZZ9K_SERVICE_CRYPTO, &svc) != ZZ9K_STATUS_OK) {
    zz9k_close(sdk);
    return NULL;
  }
  o = (ZZ9KOffloadCtx *)malloc(sizeof(*o));
  if (o == NULL) {
    zz9k_close(sdk);
    return NULL;
  }
  memset(o, 0, sizeof(*o));
  o->sdk = sdk;
  o->release_after_use = !zz9k_shared_heap_board_visible(sdk);
  zz9k_set_offload_timeout_ms(
      sdk, zz9k_env_u32("ZZ9K_OFFLOAD_TIMEOUT_MS", ZZ9K_OFFLOAD_TIMEOUT_MS));
  /* Do not advertise hardware-owned algorithms until a CPU-visible scratch
   * allocation has proved that this SDK/driver/firmware layout is usable.
   * The same allocation is the persistent slab, so key exchanges need no
   * other allocation unless a timeout retires that slab. */
  if (zz9k_alloc_shared(sdk, ZZ9K_OFFLOAD_PERSIST_BYTES, ZZ9K_OFFLOAD_ALIGN,
                        ZZ9K_ALLOC_HOST_WINDOW, &o->slab) != ZZ9K_STATUS_OK) {
    memset(&o->slab, 0, sizeof(o->slab));
    zz9k_offload_close(o);
    return NULL;
  }
  if (service_flags != NULL) {
    *service_flags = svc.flags;
  }
  return o;
}

void zz9k_offload_close(void *vctx)
{
  ZZ9KOffloadCtx *o = (ZZ9KOffloadCtx *)vctx;
  if (o == NULL) {
    return;
  }
  if (o->slab.handle) {
    zz9k_free_shared(o->sdk, o->slab.handle);
  }
  (void)zz9k_offload_reap(o);
  zz9k_close(o->sdk);
  free(o);
}

int zz9k_offload_x25519(void *vctx, unsigned char out[32],
                        const unsigned char scalar[32],
                        const unsigned char point[32])
{
  ZZ9KOffloadSlab s;
  ZZ9KOffloadCtx *o = zz9k_offload_acquire(vctx, &s);
  ZZ9KCryptoKxDesc desc;
  ZZ9KCryptoResult result;
  uint32_t end = 0U;
  uint32_t scalar_off, point_off, dst_off;
  unsigned char *data;
  int status;
  int rc = -1;

  if (o == NULL) {
    if (vctx != NULL) {
      zz9k_offload_log_failure("X25519", "earlier request still running", -1);
    }
    return -1;
  }
  if (!zz9k_offload_place(&end, 32U, &scalar_off) ||
      !zz9k_offload_place(&end, 32U, &point_off) ||
      !zz9k_offload_place(&end, 32U, &dst_off) ||
      !zz9k_offload_slab(o, end, &s)) {
    zz9k_offload_log_failure("X25519", "no shared buffer", s.status);
    goto out;
  }
  data = (unsigned char *)s.buf.data;
  memcpy(data + scalar_off, scalar, 32);
  memcpy(data + point_off, point, 32);
  if (!zz9k_crypto_build_x25519_desc(&desc, s.buf.handle, scalar_off,
                                     s.buf.handle, point_off, s.buf.handle,
                                     dst_off)) {
    zz9k_offload_log_failure("X25519", "bad descriptor", -1);
    goto out;
  }
  memset(&result, 0, sizeof(result));
  status = zz9k_offload_run_kx(o->sdk, &desc, &result);
  s.timed_out = status == ZZ9K_STATUS_TIMEOUT;
  if (status == ZZ9K_STATUS_OK) {
    memcpy(out, data + dst_off, 32);
    rc = 1;
  } else {
    zz9k_offload_log_failure("X25519", "status", status);
  }

out:
  zz9k_offload_finish(o, &s);
  return rc;
}

int zz9k_offload_p256_derive(void *vctx, unsigned char out[32],
                             const unsigned char scalar[32],
                             const unsigned char peer[65])
{
  ZZ9KOffloadSlab s;
  ZZ9KOffloadCtx *o = zz9k_offload_acquire(vctx, &s);
  ZZ9KCryptoKxDesc desc;
  ZZ9KCryptoResult result;
  uint32_t end = 0U;
  uint32_t scalar_off, peer_off, dst_off;
  unsigned char *data;
  int status;
  int rc = -1;

  if (o == NULL) {
    if (vctx != NULL) {
      zz9k_offload_log_failure("P-256 ECDH", "earlier request still running",
                               -1);
    }
    return -1;
  }
  if (!zz9k_offload_place(&end, 32U, &scalar_off) ||
      !zz9k_offload_place(&end, 65U, &peer_off) ||
      !zz9k_offload_place(&end, 32U, &dst_off) ||
      !zz9k_offload_slab(o, end, &s)) {
    zz9k_offload_log_failure("P-256 ECDH", "no shared buffer", s.status);
    goto out;
  }
  data = (unsigned char *)s.buf.data;
  memcpy(data + scalar_off, scalar, 32);
  memcpy(data + peer_off, peer, 65);
  if (!zz9k_crypto_build_p256_desc(&desc, s.buf.handle, scalar_off,
                                   s.buf.handle, peer_off, s.buf.handle,
                                   dst_off)) {
    zz9k_offload_log_failure("P-256 ECDH", "bad descriptor", -1);
    goto out;
  }
  memset(&result, 0, sizeof(result));
  status = zz9k_offload_run_kx(o->sdk, &desc, &result);
  s.timed_out = status == ZZ9K_STATUS_TIMEOUT;
  if (status == ZZ9K_STATUS_OK) {
    memcpy(out, data + dst_off, 32);
    rc = 1;
  } else {
    zz9k_offload_log_failure("P-256 ECDH", "status", status);
  }

out:
  zz9k_offload_finish(o, &s);
  return rc;
}

int zz9k_offload_p256_keygen(void *vctx, unsigned char pub[65],
                             const unsigned char scalar[32])
{
  ZZ9KOffloadSlab s;
  ZZ9KOffloadCtx *o = zz9k_offload_acquire(vctx, &s);
  ZZ9KCryptoKxDesc desc;
  ZZ9KCryptoResult result;
  uint32_t end = 0U;
  uint32_t scalar_off, dst_off;
  unsigned char *data;
  int status;
  int rc = -1;

  if (o == NULL) {
    if (vctx != NULL) {
      zz9k_offload_log_failure("P-256 key generation",
                               "earlier request still running", -1);
    }
    return -1;
  }
  if (!zz9k_offload_place(&end, 32U, &scalar_off) ||
      !zz9k_offload_place(&end, 65U, &dst_off) ||
      !zz9k_offload_slab(o, end, &s)) {
    zz9k_offload_log_failure("P-256 key generation", "no shared buffer",
                             s.status);
    goto out;
  }
  data = (unsigned char *)s.buf.data;
  memcpy(data + scalar_off, scalar, 32);
  if (!zz9k_crypto_build_p256_keygen_desc(&desc, s.buf.handle, scalar_off,
                                          s.buf.handle, dst_off)) {
    zz9k_offload_log_failure("P-256 key generation", "bad descriptor", -1);
    goto out;
  }
  memset(&result, 0, sizeof(result));
  status = zz9k_offload_run_kx(o->sdk, &desc, &result);
  s.timed_out = status == ZZ9K_STATUS_TIMEOUT;
  if (status == ZZ9K_STATUS_OK) {
    memcpy(pub, data + dst_off, 65);
    rc = 1;
  } else {
    zz9k_offload_log_failure("P-256 key generation", "status", status);
  }

out:
  zz9k_offload_finish(o, &s);
  return rc;
}

int zz9k_offload_aead(void *vctx, int aes, unsigned int keylen, int decrypt,
                      const unsigned char *key, const unsigned char *iv,
                      const unsigned char *aad, unsigned int aadlen,
                      const unsigned char *in, unsigned int inlen,
                      unsigned char *out, unsigned char *tag)
{
  ZZ9KOffloadSlab s;
  ZZ9KOffloadCtx *o = zz9k_offload_acquire(vctx, &s);
  ZZ9KCryptoAeadDesc desc;
  ZZ9KCryptoResult result;
  uint32_t end = 0U;
  uint32_t nonce_off, key_off, aad_off = 0U, src_off, dst_off;
  uint32_t flags = decrypt ? ZZ9K_CRYPTO_AEAD_FLAG_DECRYPT : 0U;
  unsigned char *data;
  int built;
  int status;
  int rc = -1;

  if (o == NULL) {
    return -1;
  }
  if (inlen > 0xffffffffUL - ZZ9K_OFFLOAD_TAG_BYTES) {
    goto out;
  }
  /* The nonce goes first: the AEAD request has no nonce offset, and the card
   * reads the nonce from offset 0 of its buffer. The source carries the tag
   * after the ciphertext when decrypting; the destination receives it after
   * the ciphertext when encrypting. */
  if (!zz9k_offload_place(&end, ZZ9K_OFFLOAD_NONCE_BYTES, &nonce_off) ||
      !zz9k_offload_place(&end, keylen, &key_off) ||
      (aadlen > 0U && !zz9k_offload_place(&end, aadlen, &aad_off)) ||
      !zz9k_offload_place(&end, inlen + (decrypt ? ZZ9K_OFFLOAD_TAG_BYTES : 0U),
                          &src_off) ||
      !zz9k_offload_place(&end, inlen + (decrypt ? 0U : ZZ9K_OFFLOAD_TAG_BYTES),
                          &dst_off) ||
      !zz9k_offload_slab(o, end, &s)) {
    goto out;
  }
  data = (unsigned char *)s.buf.data;
  memcpy(data + nonce_off, iv, ZZ9K_OFFLOAD_NONCE_BYTES);
  memcpy(data + key_off, key, keylen);
  if (aadlen > 0U) {
    memcpy(data + aad_off, aad, aadlen);
  }
  memcpy(data + src_off, in, inlen);
  if (decrypt) {
    memcpy(data + src_off + inlen, tag, ZZ9K_OFFLOAD_TAG_BYTES);
  }

  if (aes) {
    built = zz9k_crypto_build_aes_gcm_desc(
        &desc, s.buf.handle, src_off, inlen, s.buf.handle, dst_off,
        aadlen ? s.buf.handle : ZZ9K_INVALID_HANDLE, aad_off, aadlen,
        s.buf.handle, key_off, keylen, s.buf.handle, flags);
  } else {
    built = zz9k_crypto_build_chacha20_poly1305_desc(
        &desc, s.buf.handle, src_off, inlen, s.buf.handle, dst_off,
        aadlen ? s.buf.handle : ZZ9K_INVALID_HANDLE, aad_off, aadlen,
        s.buf.handle, key_off, s.buf.handle, flags);
  }
  if (!built) {
    goto out;
  }
  memset(&result, 0, sizeof(result));
  status = zz9k_offload_run_aead(o->sdk, &desc, &result);
  s.timed_out = status == ZZ9K_STATUS_TIMEOUT;
  if (status == ZZ9K_STATUS_OK) {
    memcpy(out, data + dst_off, inlen);
    if (!decrypt) {
      memcpy(tag, data + dst_off + inlen, ZZ9K_OFFLOAD_TAG_BYTES);
    }
    rc = 1;
  }

out:
  zz9k_offload_finish(o, &s);
  return rc;
}

int zz9k_offload_verify(void *vctx, unsigned int algorithm,
                        const unsigned char *hash, const unsigned char *sig,
                        unsigned int siglen, const unsigned char *key,
                        unsigned int keylen, int *valid)
{
  ZZ9KOffloadSlab s;
  ZZ9KOffloadCtx *o = zz9k_offload_acquire(vctx, &s);
  ZZ9KCryptoVerifyDesc desc;
  uint32_t end = 0U;
  uint32_t hash_off, sig_off, key_off;
  unsigned char *data;
  int status;
  int rc = -1;

  if (o == NULL) {
    return -1;
  }
  if (!zz9k_offload_place(&end, 32U, &hash_off) ||
      !zz9k_offload_place(&end, siglen, &sig_off) ||
      !zz9k_offload_place(&end, keylen, &key_off) ||
      !zz9k_offload_slab(o, end, &s)) {
    goto out;
  }
  data = (unsigned char *)s.buf.data;
  memcpy(data + hash_off, hash, 32);
  memcpy(data + sig_off, sig, siglen);
  memcpy(data + key_off, key, keylen);
  if (!zz9k_crypto_build_verify_desc(&desc, algorithm, s.buf.handle, hash_off,
                                     32U, s.buf.handle, sig_off, siglen,
                                     s.buf.handle, key_off, keylen)) {
    goto out;
  }
  status = zz9k_offload_run_verify(o->sdk, &desc, valid);
  s.timed_out = status == ZZ9K_STATUS_TIMEOUT;
  if (status == ZZ9K_STATUS_OK) {
    rc = 1;
  }

out:
  zz9k_offload_finish(o, &s);
  return rc;
}
