/*
 * Provider offload retry policy and scratch slab checks.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "zz9k/host.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_crypto_statuses[4];
static int g_crypto_status_count;
static int g_crypto_calls;
static uint32_t g_env_fallback;
static const char *g_env_name;
static uint32_t g_set_timeout_ms;
static int g_set_timeout_calls;
static uint32_t g_alloc_flags_or;
static uint32_t g_last_alloc_length;
static int g_alloc_calls;

/* Live shared buffers, so the tests see what the context still holds. */
#define MAX_LIVE 8
static struct {
  uint32_t handle;
  uint32_t length;
  void *data;
} g_live[MAX_LIVE];
static int g_live_count;
static uint32_t g_next_handle = 1U;
static int g_free_status = ZZ9K_STATUS_OK;
static int g_free_applies;  /* the card frees even when the host sees an error */
static int g_board_visible = 1;
static ZZ9KCryptoAeadDesc g_last_aead;
static ZZ9KCryptoKxDesc g_last_kx;
static ZZ9KCryptoVerifyDesc g_last_verify;

static int next_crypto_status(void)
{
  int index = g_crypto_calls++;
  if (index >= g_crypto_status_count) {
    index = g_crypto_status_count - 1;
  }
  return g_crypto_statuses[index];
}

int zz9k_crypto_kx(ZZ9KContext *ctx, const ZZ9KCryptoKxDesc *desc,
                   ZZ9KCryptoResult *result)
{
  (void)ctx;
  (void)result;
  g_last_kx = *desc;
  return next_crypto_status();
}

int zz9k_crypto_aead(ZZ9KContext *ctx, const ZZ9KCryptoAeadDesc *desc,
                     ZZ9KCryptoResult *result)
{
  (void)ctx;
  (void)result;
  g_last_aead = *desc;
  return next_crypto_status();
}

int zz9k_crypto_verify(ZZ9KContext *ctx, const ZZ9KCryptoVerifyDesc *desc,
                       int *valid)
{
  (void)ctx;
  g_last_verify = *desc;
  *valid = 1;
  return next_crypto_status();
}

int zz9k_alloc_shared(ZZ9KContext *ctx, uint32_t length, uint32_t alignment,
                      uint32_t flags, ZZ9KSharedBuffer *buffer)
{
  (void)ctx;
  (void)alignment;
  g_alloc_flags_or |= flags;
  g_last_alloc_length = length;
  g_alloc_calls++;
  if (g_live_count >= MAX_LIVE) {
    return ZZ9K_STATUS_NO_MEMORY;
  }
  memset(buffer, 0, sizeof(*buffer));
  buffer->handle = g_next_handle++;
  buffer->length = length;
  buffer->data = malloc(length ? length : 1U);
  if (!buffer->data) {
    return ZZ9K_STATUS_NO_MEMORY;
  }
  g_live[g_live_count].handle = buffer->handle;
  g_live[g_live_count].length = length;
  g_live[g_live_count].data = (void *)buffer->data;
  g_live_count++;
  return ZZ9K_STATUS_OK;
}

int zz9k_free_shared(ZZ9KContext *ctx, uint32_t handle)
{
  int i;

  (void)ctx;
  for (i = 0; i < g_live_count; i++) {
    if (g_live[i].handle == handle) {
      if (g_free_status != ZZ9K_STATUS_OK && !g_free_applies) {
        return g_free_status;
      }
      free(g_live[i].data);
      g_live[i] = g_live[g_live_count - 1];
      g_live_count--;
      return g_free_status;
    }
  }
  return ZZ9K_STATUS_BAD_HANDLE;
}

int zz9k_shared_heap_board_visible(const ZZ9KContext *ctx)
{
  (void)ctx;
  return g_board_visible;
}

static uint32_t live_length(uint32_t handle)
{
  int i;

  for (i = 0; i < g_live_count; i++) {
    if (g_live[i].handle == handle) {
      return g_live[i].length;
    }
  }
  return 0U;
}

int zz9k_open(ZZ9KContext **ctx)
{
  *ctx = (ZZ9KContext *)(uintptr_t)0x1U;
  return ZZ9K_STATUS_OK;
}

void zz9k_close(ZZ9KContext *ctx)
{
  (void)ctx;
}

int zz9k_query_service(ZZ9KContext *ctx, uint32_t service_id,
                       ZZ9KServiceInfo *service)
{
  (void)ctx;
  (void)service_id;
  memset(service, 0, sizeof(*service));
  return ZZ9K_STATUS_OK;
}

uint32_t zz9k_env_u32(const char *name, uint32_t fallback)
{
  g_env_name = name;
  g_env_fallback = fallback;
  return 1234U;
}

void zz9k_set_offload_timeout_ms(ZZ9KContext *ctx, uint32_t timeout_ms)
{
  (void)ctx;
  g_set_timeout_ms = timeout_ms;
  g_set_timeout_calls++;
}

const char *zz9k_status_name(int status)
{
  switch (status) {
  case ZZ9K_STATUS_TIMEOUT: return "TIMEOUT";
  case ZZ9K_STATUS_BUSY: return "BUSY";
  case ZZ9K_STATUS_NO_MEMORY: return "NO_MEMORY";
  default: return "OTHER";
  }
}

/* Debug output from the provider, kept for the assertions below. */
static char g_debug[1024];

static void capture_debug(const char *text)
{
  size_t used = strlen(g_debug);
  size_t len = strlen(text);

  if (len >= sizeof(g_debug) - used) {
    len = sizeof(g_debug) - used - 1U;
  }
  memcpy(g_debug + used, text, len);
  g_debug[used + len] = '\0';
}

#define ZZ9K_OFFLOAD_DEBUG_PUT(text) capture_debug(text)
#include "../amiga/provider/zz9k_offload.c"

static void set_crypto_statuses(int a, int b, int c)
{
  g_crypto_statuses[0] = a;
  g_crypto_statuses[1] = b;
  g_crypto_statuses[2] = c;
  g_crypto_status_count = 3;
  g_crypto_calls = 0;
}

static int test_timeout_is_not_retried(void)
{
  ZZ9KCryptoKxDesc desc;
  ZZ9KCryptoResult result;
  int status;

  memset(&desc, 0, sizeof(desc));
  memset(&result, 0, sizeof(result));
  set_crypto_statuses(ZZ9K_STATUS_TIMEOUT, ZZ9K_STATUS_TIMEOUT,
                      ZZ9K_STATUS_TIMEOUT);
  status = zz9k_offload_run_kx((ZZ9KContext *)(uintptr_t)0x1U, &desc, &result);

  if (status != ZZ9K_STATUS_TIMEOUT) return 1;
  if (g_crypto_calls != 1) return 2;
  return 0;
}

static int test_busy_is_still_retried(void)
{
  ZZ9KCryptoKxDesc desc;
  ZZ9KCryptoResult result;
  int status;

  memset(&desc, 0, sizeof(desc));
  memset(&result, 0, sizeof(result));
  set_crypto_statuses(ZZ9K_STATUS_BUSY, ZZ9K_STATUS_BUSY, ZZ9K_STATUS_OK);
  status = zz9k_offload_run_kx((ZZ9KContext *)(uintptr_t)0x1U, &desc, &result);

  if (status != ZZ9K_STATUS_OK) return 1;
  if (g_crypto_calls != 3) return 2;
  return 0;
}

static int test_open_sets_timeout_from_env_parser(void)
{
  void *ctx;

  g_env_name = 0;
  g_env_fallback = 0U;
  g_set_timeout_ms = 0U;
  g_set_timeout_calls = 0;
  g_alloc_flags_or = 0U;
  g_last_alloc_length = 0U;
  g_alloc_calls = 0;

  ctx = zz9k_offload_open(0);
  if (!ctx) return 1;
  if (!g_env_name || strcmp(g_env_name, "ZZ9K_OFFLOAD_TIMEOUT_MS") != 0) {
    zz9k_offload_close(ctx);
    return 2;
  }
  if (g_env_fallback != 250U) {
    zz9k_offload_close(ctx);
    return 3;
  }
  if (g_set_timeout_calls != 1 || g_set_timeout_ms != 1234U) {
    zz9k_offload_close(ctx);
    return 4;
  }
  if (g_alloc_calls != 1 ||
      (g_alloc_flags_or & ZZ9K_ALLOC_HOST_WINDOW) == 0U ||
      g_last_alloc_length != ZZ9K_OFFLOAD_PERSIST_BYTES || g_live_count != 1) {
    zz9k_offload_close(ctx);
    return 5;
  }

  zz9k_offload_close(ctx);
  if (g_live_count != 0) return 6;
  return 0;
}

static unsigned char g_in[4096];
static unsigned char g_out[4096];
static unsigned char g_bytes[600];

static int aligned(uint32_t value)
{
  return (value % ZZ9K_OFFLOAD_ALIGN) == 0U;
}

static void *open_on_bus(int board_visible)
{
  g_board_visible = board_visible;
  g_free_status = ZZ9K_STATUS_OK;
  set_crypto_statuses(ZZ9K_STATUS_OK, ZZ9K_STATUS_OK, ZZ9K_STATUS_OK);
  return zz9k_offload_open(0);
}

static int run_aead(void *ctx)
{
  unsigned char tag[16];

  return zz9k_offload_aead(ctx, 1, 16U, 0, g_bytes, g_bytes, g_bytes, 13U,
                           g_in, sizeof(g_in), g_out, tag);
}

/* Key exchange and ECDSA verification fit the slab allocated at open, so a
 * key exchange never allocates later. */
static int test_fixed_layouts_use_the_open_slab(void)
{
  void *ctx = open_on_bus(0);
  uint32_t slab;
  int valid = 0;

  if (!ctx || g_live_count != 1) return 1;
  slab = g_live[0].handle;
  g_alloc_calls = 0;
  if (zz9k_offload_x25519(ctx, g_out, g_bytes, g_bytes) != 1) return 2;
  if (g_last_kx.scalar_handle != slab || g_last_kx.point_handle != slab ||
      g_last_kx.dst_handle != slab ||
      g_last_kx.point_offset < g_last_kx.scalar_offset + 32U ||
      g_last_kx.dst_offset < g_last_kx.point_offset + 32U) return 3;
  if (zz9k_offload_p256_derive(ctx, g_out, g_bytes, g_bytes) != 1) return 4;
  if (g_last_kx.dst_offset < g_last_kx.point_offset + 65U ||
      g_last_kx.dst_offset + 32U > ZZ9K_OFFLOAD_PERSIST_BYTES) return 5;
  if (zz9k_offload_p256_keygen(ctx, g_out, g_bytes) != 1) return 6;
  if (g_last_kx.dst_offset + 65U > ZZ9K_OFFLOAD_PERSIST_BYTES) return 7;
  if (zz9k_offload_verify(ctx, ZZ9K_OFFLOAD_VERIFY_ECDSA_P256, g_bytes,
                          g_bytes, 64U, g_bytes, 65U, &valid) != 1) return 8;
  if (g_last_verify.key_offset + 65U > ZZ9K_OFFLOAD_PERSIST_BYTES) return 9;
  if (g_alloc_calls != 0 || g_live_count != 1) return 10;
  zz9k_offload_close(ctx);
  return g_live_count != 0 ? 11 : 0;
}

/* A key exchange the card does not finish writes one line to the debug
 * output, with the status, so a user's log shows why TLS ran in software. */
static int test_failed_key_exchange_is_logged(void)
{
  void *ctx = open_on_bus(1);

  if (!ctx) return 1;
  g_debug[0] = '\0';
  if (zz9k_offload_x25519(ctx, g_out, g_bytes, g_bytes) != 1) return 2;
  if (g_debug[0] != '\0') return 3;
  set_crypto_statuses(ZZ9K_STATUS_TIMEOUT, ZZ9K_STATUS_TIMEOUT,
                      ZZ9K_STATUS_TIMEOUT);
  g_free_status = ZZ9K_STATUS_BUSY;
  if (zz9k_offload_x25519(ctx, g_out, g_bytes, g_bytes) != -1) return 4;
  if (strcmp(g_debug, "ZZ9000 AmiSSL: X25519 on the card failed: status "
                      "TIMEOUT (7), using software\n") != 0)
    return 5;
  /* The card still holds the timed-out buffer: the next one does not start,
   * and says so. */
  g_debug[0] = '\0';
  if (zz9k_offload_p256_keygen(ctx, g_out, g_bytes) != -1) return 6;
  if (strcmp(g_debug, "ZZ9000 AmiSSL: P-256 key generation on the card "
                      "failed: earlier request still running, using "
                      "software\n") != 0)
    return 7;
  g_free_status = ZZ9K_STATUS_OK;
  zz9k_offload_close(ctx);
  return g_live_count != 0 ? 8 : 0;
}

/* Zorro II: an AEAD record gets a slab of its own, laid out with the nonce
 * at offset 0, and the slab is gone when the call returns. */
static int test_zorro2_aead_slab_is_freed(void)
{
  void *ctx = open_on_bus(0);
  uint32_t length;

  if (!ctx) return 1;
  g_alloc_calls = 0;
  g_alloc_flags_or = 0U;
  if (run_aead(ctx) != 1) return 2;
  if (g_alloc_calls != 1 ||
      (g_alloc_flags_or & ZZ9K_ALLOC_HOST_WINDOW) == 0U) return 3;
  length = g_last_alloc_length;
  if (g_last_aead.src_handle != g_last_aead.nonce_handle ||
      g_last_aead.dst_handle != g_last_aead.nonce_handle ||
      g_last_aead.key_handle != g_last_aead.nonce_handle ||
      g_last_aead.aad_handle != g_last_aead.nonce_handle) return 4;
  if (g_last_aead.key_offset < 12U ||
      g_last_aead.aad_offset < g_last_aead.key_offset + 16U ||
      g_last_aead.src_offset < g_last_aead.aad_offset + 13U ||
      g_last_aead.dst_offset < g_last_aead.src_offset + sizeof(g_in) ||
      g_last_aead.dst_offset + sizeof(g_in) + 16U > length) return 5;
  if (!aligned(g_last_aead.key_offset) || !aligned(g_last_aead.aad_offset) ||
      !aligned(g_last_aead.src_offset) || !aligned(g_last_aead.dst_offset))
    return 6;
  if (g_live_count != 1) return 7;
  if (run_aead(ctx) != 1 || g_alloc_calls != 2 || g_live_count != 1) return 8;
  zz9k_offload_close(ctx);
  return g_live_count != 0 ? 9 : 0;
}

/* Zorro II: a slab the card still pins after a timeout is kept, nothing
 * starts while it is outstanding, and it is freed once the card lets go. */
static int test_zorro2_pinned_slab_is_retried(void)
{
  void *ctx = open_on_bus(0);
  int calls;

  if (!ctx) return 1;
  set_crypto_statuses(ZZ9K_STATUS_TIMEOUT, ZZ9K_STATUS_TIMEOUT,
                      ZZ9K_STATUS_TIMEOUT);
  g_free_status = ZZ9K_STATUS_BUSY;
  if (run_aead(ctx) != -1) return 2;
  if (g_live_count != 2) return 3;
  set_crypto_statuses(ZZ9K_STATUS_OK, ZZ9K_STATUS_OK, ZZ9K_STATUS_OK);
  g_alloc_calls = 0;
  if (run_aead(ctx) != -1 || g_alloc_calls != 0 || g_live_count != 2)
    return 4;
  calls = g_crypto_calls;
  if (zz9k_offload_x25519(ctx, g_out, g_bytes, g_bytes) != -1 ||
      g_crypto_calls != calls) return 5;
  g_free_status = ZZ9K_STATUS_OK;
  if (zz9k_offload_x25519(ctx, g_out, g_bytes, g_bytes) != 1) return 6;
  if (run_aead(ctx) != 1 || g_alloc_calls != 1 || g_live_count != 1)
    return 7;
  zz9k_offload_close(ctx);
  return g_live_count != 0 ? 8 : 0;
}

/* A timeout on the open slab retires it: the next key exchange gets a new
 * slab instead of laying its data over bytes the card may still write. */
static int test_timed_out_open_slab_is_not_reused(void)
{
  void *ctx = open_on_bus(0);
  uint32_t first;
  int valid = 0;

  if (!ctx || g_live_count != 1) return 1;
  first = g_live[0].handle;
  set_crypto_statuses(ZZ9K_STATUS_TIMEOUT, ZZ9K_STATUS_TIMEOUT,
                      ZZ9K_STATUS_TIMEOUT);
  g_free_status = ZZ9K_STATUS_BUSY;
  if (zz9k_offload_p256_keygen(ctx, g_out, g_bytes) != -1) return 2;
  set_crypto_statuses(ZZ9K_STATUS_OK, ZZ9K_STATUS_OK, ZZ9K_STATUS_OK);
  if (zz9k_offload_verify(ctx, ZZ9K_OFFLOAD_VERIFY_ECDSA_P256, g_bytes,
                          g_bytes, 64U, g_bytes, 65U, &valid) != -1) return 3;
  if (g_crypto_calls != 0) return 4;
  g_free_status = ZZ9K_STATUS_OK;
  if (zz9k_offload_verify(ctx, ZZ9K_OFFLOAD_VERIFY_ECDSA_P256, g_bytes,
                          g_bytes, 64U, g_bytes, 65U, &valid) != 1) return 5;
  if (g_last_verify.key_handle == first || g_live_count != 1) return 6;
  zz9k_offload_close(ctx);
  return g_live_count != 0 ? 7 : 0;
}

/* A free that timed out on the host but completed on the card leaves no
 * buffer behind; the retry's BAD_HANDLE clears the stale slot. */
static int test_free_completed_after_timeout(void)
{
  void *ctx = open_on_bus(0);

  if (!ctx) return 1;
  g_free_status = ZZ9K_STATUS_TIMEOUT;
  g_free_applies = 1;
  if (run_aead(ctx) != 1 || g_live_count != 1) return 2;
  g_free_status = ZZ9K_STATUS_OK;
  g_free_applies = 0;
  if (run_aead(ctx) != 1 || g_live_count != 1) return 3;
  zz9k_offload_close(ctx);
  return g_live_count != 0 ? 4 : 0;
}

/* Zorro III: the open slab grows to the record size once and then stays, so
 * repeated records do not allocate. */
static int test_zorro3_slab_grows_and_stays(void)
{
  void *ctx = open_on_bus(1);
  uint32_t slab;

  if (!ctx) return 1;
  g_alloc_calls = 0;
  if (run_aead(ctx) != 1 || g_alloc_calls != 1 || g_live_count != 1)
    return 2;
  slab = g_live[0].handle;
  if (live_length(slab) < g_last_aead.dst_offset + sizeof(g_in) + 16U)
    return 3;
  if (run_aead(ctx) != 1 || g_alloc_calls != 1) return 4;
  if (zz9k_offload_x25519(ctx, g_out, g_bytes, g_bytes) != 1 ||
      g_alloc_calls != 1 || g_last_kx.dst_handle != slab) return 5;
  zz9k_offload_close(ctx);
  return g_live_count != 0 ? 6 : 0;
}

int main(void)
{
  int result;

  result = test_timeout_is_not_retried();
  if (result) {
    printf("timeout retry policy failed: %d\n", result);
    return 10 + result;
  }

  result = test_busy_is_still_retried();
  if (result) {
    printf("busy retry policy failed: %d\n", result);
    return 20 + result;
  }

  result = test_open_sets_timeout_from_env_parser();
  if (result) {
    printf("offload timeout env setup failed: %d\n", result);
    return 30 + result;
  }

  result = test_fixed_layouts_use_the_open_slab();
  if (result) {
    printf("fixed layouts in open slab failed: %d\n", result);
    return 40 + result;
  }

  result = test_zorro2_aead_slab_is_freed();
  if (result) {
    printf("zorro2 aead slab failed: %d\n", result);
    return 50 + result;
  }

  result = test_zorro2_pinned_slab_is_retried();
  if (result) {
    printf("zorro2 pinned slab failed: %d\n", result);
    return 60 + result;
  }

  result = test_zorro3_slab_grows_and_stays();
  if (result) {
    printf("zorro3 slab growth failed: %d\n", result);
    return 70 + result;
  }

  result = test_timed_out_open_slab_is_not_reused();
  if (result) {
    printf("timed-out open slab reuse failed: %d\n", result);
    return 80 + result;
  }

  result = test_free_completed_after_timeout();
  if (result) {
    printf("free completed after timeout failed: %d\n", result);
    return 90 + result;
  }

  result = test_failed_key_exchange_is_logged();
  if (result) {
    printf("failed key exchange logging failed: %d\n", result);
    return 100 + result;
  }

  printf("offload_retry_policy_test: passed\n");
  return 0;
}
