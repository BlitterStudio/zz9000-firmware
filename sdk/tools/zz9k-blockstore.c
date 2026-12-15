/*
 * zz9k-blockstore: list, create, delete and protect the AAR block stores
 * on the ZZ9000's SD card (docs/zz9k-blockstore.md).
 *
 * A block store is a preallocated image file in AAR/BLOCK on the SD card's
 * FAT partition. ARM apps with AAR_GROUP_BLOCK open stores by name; this
 * tool is how the user makes them. Every operation runs in the firmware,
 * which owns the card, through the app service's block-store opcodes.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "zz9k/abi.h"
#include "zz9k/host.h"
#include "zz9k/request.h"

#include <dos/dos.h>
#include <dos/rdargs.h>
#include <exec/types.h>
#include <proto/dos.h>
#include <proto/exec.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TEMPLATE "LIST/S,CREATE/K,SIZE/K,DELETE/K,PROTECT/K,UNPROTECT/K"
#define OPT_LIST 0
#define OPT_CREATE 1
#define OPT_SIZE 2
#define OPT_DELETE 3
#define OPT_PROTECT 4
#define OPT_UNPROTECT 5
#define OPT_COUNT 6

/* Wire layout: sdk_mailbox.h in the firmware. */
#define BLOCK_NAME_BYTES 16U
#define BLOCK_SECTOR_BYTES 512UL
#define BLOCK_MAX_SECTORS (0xFFFFFFFFUL / BLOCK_SECTOR_BYTES)
#define BLOCKF_READONLY 1UL
#define BLOCKF_IN_USE 2UL

/* AAR_E_* details the firmware answers with. */
#define E_IO -1L
#define E_INVAL -2L
#define E_NOMEM -3L
#define E_BUSY -4L
#define E_NOENT -5L
#define E_ACCES -6L
#define E_NOSPC -10L
#define E_EXIST -11L

static void usage(void)
{
  printf("usage: zz9k-blockstore [LIST]\n"
         "       zz9k-blockstore CREATE <name> SIZE <bytes>[K|M|G]\n"
         "       zz9k-blockstore DELETE <name>\n"
         "       zz9k-blockstore PROTECT <name>\n"
         "       zz9k-blockstore UNPROTECT <name>\n"
         "Stores are files in AAR/BLOCK on the SD card. A name is an 8.3\n"
         "name of letters, digits, '.', '_' and '-'; a size is whole\n"
         "512-byte sectors, at most 4 GiB less one sector.\n");
}

static const char *detail_text(long detail)
{
  switch (detail) {
  case E_INVAL:
    return "invalid name or size";
  case E_NOENT:
    return "no such store (or no SD card)";
  case E_BUSY:
    return "in use (open by an app, being created, or a firmware update owns "
           "the card)";
  case E_ACCES:
    return "the store is protected";
  case E_EXIST:
    return "a file of that name exists";
  case E_NOSPC:
    return "the SD card is full";
  case E_NOMEM:
    return "the file is too fragmented for the firmware's extent table";
  case E_IO:
    return "SD card error";
  default:
    return "failed";
  }
}

/* An 8.3 name of the characters the AAR standard allows, as the firmware
 * checks it; checked here too so a typo is reported before any I/O. */
static int name_ok(const char *name)
{
  size_t n = strlen(name);
  const char *dot = strchr(name, '.');
  size_t i;

  if (n == 0U || name[0] == '.') {
    return 0;
  }
  for (i = 0; i < n; i++) {
    char c = name[i];
    if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
          (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-')) {
      return 0;
    }
  }
  if (!dot) {
    return n <= 8U;
  }
  return strchr(dot + 1, '.') == NULL && (size_t)(dot - name) <= 8U &&
         dot[1] != '\0' && strlen(dot + 1) <= 3U;
}

/* Bytes with an optional K, M or G suffix, as whole sectors. */
static int parse_size(const char *text, uint32_t *sectors)
{
  char *end = NULL;
  unsigned long value = strtoul(text, &end, 10);
  unsigned long scale = 1UL;
  unsigned long limit;

  if (!end || end == text) {
    return 0;
  }
  if (*end == 'K' || *end == 'k') {
    scale = 1024UL;
    end++;
  } else if (*end == 'M' || *end == 'm') {
    scale = 1024UL * 1024UL;
    end++;
  } else if (*end == 'G' || *end == 'g') {
    scale = 1024UL * 1024UL * 1024UL;
    end++;
  }
  if (*end != '\0' || value == 0UL) {
    return 0;
  }
  /* Count in sectors so 4 GiB-sized inputs do not overflow 32 bits. */
  if (scale >= BLOCK_SECTOR_BYTES) {
    limit = BLOCK_MAX_SECTORS / (scale / BLOCK_SECTOR_BYTES);
    if (value > limit) {
      return 0;
    }
    *sectors = (uint32_t)(value * (scale / BLOCK_SECTOR_BYTES));
    return 1;
  }
  if (value % BLOCK_SECTOR_BYTES != 0UL) {
    return 0;
  }
  *sectors = (uint32_t)(value / BLOCK_SECTOR_BYTES);
  return 1;
}

static void put_name(uint8_t *p, const char *name)
{
  memset(p, 0, BLOCK_NAME_BYTES);
  memcpy(p, name, strlen(name));
}

static void print_size(uint32_t sectors)
{
  unsigned long kib = (unsigned long)(sectors / 2U);

  if (kib >= 1024UL * 1024UL) {
    printf("%lu.%02lu GiB", kib / (1024UL * 1024UL),
           (kib % (1024UL * 1024UL)) * 100UL / (1024UL * 1024UL));
  } else if (kib >= 1024UL) {
    printf("%lu.%02lu MiB", kib / 1024UL, (kib % 1024UL) * 100UL / 1024UL);
  } else {
    printf("%lu KiB", kib);
  }
}

static int call(ZZ9KContext *ctx, uint16_t opcode, const uint8_t *payload,
                uint16_t len, ZZ9KMailboxEntry *reply)
{
  ZZ9KRequest request;

  zz9k_request_init(&request, opcode);
  request.entry.payload_len = len;
  if (len != 0U) {
    memcpy(request.entry.payload.inline_data, payload, len);
  }
  memset(reply, 0, sizeof(*reply));
  return zz9k_call(ctx, &request, reply, ZZ9K_DEFAULT_TIMEOUT_TICKS);
}

/* Prints why an administration op failed; 0 on success. */
static int report(const char *what, int status, const ZZ9KMailboxEntry *reply)
{
  long detail;

  if (status == ZZ9K_STATUS_OK) {
    return 0;
  }
  if (status == ZZ9K_STATUS_UNSUPPORTED) {
    printf("zz9k-blockstore: this firmware has no block stores\n");
    return 1;
  }
  if (reply->payload_len >= 4U) {
    detail = (long)(int32_t)zz9k_get_be32(reply->payload.inline_data);
    printf("zz9k-blockstore: %s: %s\n", what, detail_text(detail));
  } else {
    printf("zz9k-blockstore: %s: %s (%d)\n", what, zz9k_status_name(status),
           status);
  }
  return 1;
}

static int do_list(ZZ9KContext *ctx)
{
  uint32_t index = 0U;
  uint32_t total = 0U;

  for (;;) {
    ZZ9KMailboxEntry reply;
    uint8_t payload[4];
    const uint8_t *r;
    char name[BLOCK_NAME_BYTES + 1U];
    uint32_t flags;
    int status;

    zz9k_put_be32(payload, index);
    status = call(ctx, ZZ9K_OP_APP_BLOCK_LIST, payload, sizeof(payload),
                  &reply);
    r = reply.payload.inline_data;
    if (status == ZZ9K_STATUS_NOT_FOUND) {
      total = zz9k_get_be32(r);
      break;
    }
    if (report("list", status, &reply)) {
      return 1;
    }
    memcpy(name, r + 16, BLOCK_NAME_BYTES);
    name[BLOCK_NAME_BYTES] = '\0';
    flags = zz9k_get_be32(r + 8);
    printf("%-13s ", name);
    print_size(zz9k_get_be32(r + 4));
    printf("%s%s\n", (flags & BLOCKF_READONLY) ? "  protected" : "",
           (flags & BLOCKF_IN_USE) ? "  in use" : "");
    index++;
  }
  printf("%lu store%s in AAR/BLOCK\n", (unsigned long)total,
         total == 1U ? "" : "s");
  return 0;
}

static int do_create(ZZ9KContext *ctx, const char *name, uint32_t sectors)
{
  ZZ9KMailboxEntry reply;
  uint8_t payload[4U + BLOCK_NAME_BYTES];
  uint32_t shown = 0xffffffffUL;
  int status;

  zz9k_put_be32(payload, sectors);
  put_name(payload + 4, name);
  status = call(ctx, ZZ9K_OP_APP_BLOCK_CREATE, payload, sizeof(payload),
                &reply);
  if (report("create", status, &reply)) {
    return 1;
  }
  /* The firmware writes the zeros between its other work; follow it. */
  for (;;) {
    const uint8_t *r;
    uint32_t state;
    uint32_t done;
    uint32_t total;
    uint32_t percent;

    status = call(ctx, ZZ9K_OP_APP_BLOCK_CREATE_STATUS, NULL, 0U, &reply);
    if (report("create", status, &reply)) {
      return 1;
    }
    r = reply.payload.inline_data;
    state = zz9k_get_be32(r);
    done = zz9k_get_be32(r + 4);
    total = zz9k_get_be32(r + 8);
    if (state == 2U) {
      long result = (long)(int32_t)zz9k_get_be32(r + 12);

      if (result != 0L) {
        printf("\nzz9k-blockstore: create: %s\n", detail_text(result));
        return 1;
      }
      printf("\rCreated %s, ", name);
      print_size(total);
      printf("\n");
      return 0;
    }
    percent = total ? (uint32_t)(((uint64_t)done * 100U) / total) : 0U;
    if (percent != shown) {
      printf("\rWriting %s: %lu%%", name, (unsigned long)percent);
      fflush(stdout);
      shown = percent;
    }
    if (SetSignal(0L, SIGBREAKF_CTRL_C) & SIGBREAKF_CTRL_C) {
      printf("\n*** Break: the card finishes the store on its own\n");
      return 5;
    }
    Delay(25);
  }
}

static int do_simple(ZZ9KContext *ctx, uint16_t opcode, const char *what,
                     const char *done, const char *name, int has_flag,
                     uint32_t flag)
{
  ZZ9KMailboxEntry reply;
  uint8_t payload[4U + BLOCK_NAME_BYTES];
  uint16_t len = 0U;
  int status;

  if (has_flag) {
    zz9k_put_be32(payload, flag);
    len = 4U;
  }
  put_name(payload + len, name);
  len = (uint16_t)(len + BLOCK_NAME_BYTES);
  status = call(ctx, opcode, payload, len, &reply);
  if (report(what, status, &reply)) {
    return 1;
  }
  printf("%s: %s\n", name, done);
  return 0;
}

int main(void)
{
  LONG options[OPT_COUNT];
  struct RDArgs *rdargs;
  ZZ9KContext *ctx = NULL;
  const char *name = NULL;
  uint32_t sectors = 0U;
  int actions;
  int status;
  int rc;

  memset(options, 0, sizeof(options));
  rdargs = ReadArgs((CONST_STRPTR)TEMPLATE, options, NULL);
  if (!rdargs) {
    PrintFault(IoErr(), (CONST_STRPTR)"zz9k-blockstore");
    usage();
    return 10;
  }
  actions = (options[OPT_LIST] != 0) + (options[OPT_CREATE] != 0) +
            (options[OPT_DELETE] != 0) + (options[OPT_PROTECT] != 0) +
            (options[OPT_UNPROTECT] != 0);
  if (actions > 1 || (options[OPT_SIZE] && !options[OPT_CREATE]) ||
      (options[OPT_CREATE] && !options[OPT_SIZE])) {
    usage();
    FreeArgs(rdargs);
    return 10;
  }
  if (options[OPT_CREATE]) {
    name = (const char *)options[OPT_CREATE];
    if (!parse_size((const char *)options[OPT_SIZE], &sectors)) {
      printf("zz9k-blockstore: SIZE must be whole 512-byte sectors, at most "
             "4 GiB less one sector\n");
      FreeArgs(rdargs);
      return 10;
    }
  } else if (options[OPT_DELETE]) {
    name = (const char *)options[OPT_DELETE];
  } else if (options[OPT_PROTECT]) {
    name = (const char *)options[OPT_PROTECT];
  } else if (options[OPT_UNPROTECT]) {
    name = (const char *)options[OPT_UNPROTECT];
  }
  if (name && !name_ok(name)) {
    printf("zz9k-blockstore: \"%s\" is not an 8.3 store name\n", name);
    FreeArgs(rdargs);
    return 10;
  }

  status = zz9k_open(&ctx);
  if (status != ZZ9K_STATUS_OK) {
    printf("zz9k-blockstore: open failed: %s (%d)\n",
           zz9k_status_name(status), status);
    FreeArgs(rdargs);
    return 20;
  }
  if (options[OPT_CREATE]) {
    rc = do_create(ctx, name, sectors);
  } else if (options[OPT_DELETE]) {
    rc = do_simple(ctx, ZZ9K_OP_APP_BLOCK_DELETE, "delete", "deleted", name,
                   0, 0U);
  } else if (options[OPT_PROTECT]) {
    rc = do_simple(ctx, ZZ9K_OP_APP_BLOCK_PROTECT, "protect", "protected",
                   name, 1, 1U);
  } else if (options[OPT_UNPROTECT]) {
    rc = do_simple(ctx, ZZ9K_OP_APP_BLOCK_PROTECT, "unprotect", "unprotected",
                   name, 1, 0U);
  } else {
    rc = do_list(ctx);
  }
  zz9k_close(ctx);
  FreeArgs(rdargs);
  return rc == 0 ? 0 : (rc == 5 ? 5 : 10);
}
