/*
 * App SVC veneer tables and user-pointer validation.
 * Copyright (C) 2026, Dimitris Panokostas <midwan@gmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef ZZAPP_SVC_H
#define ZZAPP_SVC_H

#include <stdint.h>

#include "aar/app.h"
#include "aar/ext_zz9000.h"
#include "zzapp_as.h"
#include "zzapp_kernel.h"



#ifndef ZZAPP_SVC_PROBES
#define ZZAPP_SVC_PROBES 0
#endif

#if ZZAPP_SVC_PROBES
#define ZZAPP_SVC_PROBE_P0 0x100U
#define ZZAPP_SVC_PROBE_P1 0x101U
#define ZZAPP_SVC_PROBE_P2 0x102U
#define ZZAPP_SVC_PROBE_P3 0x103U
#define ZZAPP_SVC_PROBE_P4 0x104U
#endif

typedef enum {
    ZZAPP_SVC_RETURN_VOID,
    ZZAPP_SVC_RETURN_INT,
    ZZAPP_SVC_RETURN_POINTER,
    ZZAPP_SVC_RETURN_U64
} zzapp_svc_return_t;

typedef enum {
    ZZAPP_SVC_POINTER_IN,
    ZZAPP_SVC_POINTER_OUT,
    ZZAPP_SVC_POINTER_INOUT
} zzapp_svc_pointer_direction_t;

typedef enum {
    ZZAPP_SVC_LENGTH_FIXED,
    ZZAPP_SVC_LENGTH_ARGUMENT,
    ZZAPP_SVC_LENGTH_COUNT,
    ZZAPP_SVC_LENGTH_STRING,
    ZZAPP_SVC_LENGTH_GL_PIXELS,
    ZZAPP_SVC_LENGTH_GL_INDICES,
    ZZAPP_SVC_LENGTH_GL_GET,
    ZZAPP_SVC_LENGTH_GL_VECTOR, /* pname determines the input float count */
    /* A uint64_t byte count in two consecutive words, low word first (the
     * AAPCS register pair or an 8-aligned stack pair). A high word that is
     * not zero is AAR_E_INVAL: the firmware handles no such length. */
    ZZAPP_SVC_LENGTH_ARGUMENT64,
    /* The pointer names a structure whose first uint32_t is its size, as
     * aar_info does. The checked and copied extent is that size clamped to
     * element_bytes; the rest of the caller's size is zero-filled. */
    ZZAPP_SVC_LENGTH_SIZE_FIELD,
    /* An API-specific byte limit; no NUL within it is AAR_E_INVAL. */
    ZZAPP_SVC_LENGTH_BOUNDED_STRING,
    ZZAPP_SVC_LENGTH_GL_LIST_NAMES,
    ZZAPP_SVC_LENGTH_GL_BITMAP,
    ZZAPP_SVC_LENGTH_GL_DRAW_PIXELS,
    /* Like COUNT, for a call whose count is bounded: a count above the limit
     * in type_argument checks no bytes, and the handler refuses it. */
    ZZAPP_SVC_LENGTH_COUNT_LIMIT
} zzapp_svc_length_t;

typedef struct {
    uint8_t argument;
    uint8_t direction;
    uint8_t length;
    uint8_t length_argument;
    uint16_t element_bytes;
    uint8_t copy;
    uint8_t optional;
    uint8_t format_argument;
    uint16_t type_argument; /* COUNT_LIMIT keeps its limit here */
} zzapp_svc_pointer_t;

enum {
    /* No pointers or shared firmware state: dispatch without the API lock. */
    ZZAPP_SVC_FAST_NO_LOCK = 1U,
    /* Count-only or short-buffer results still deliver the full count. */
    ZZAPP_SVC_COPY_OUT_ON_NOSPC = 2U
};

#define ZZAPP_SVC_POINTERS 4U

typedef struct {
    /* AAPCS core words, including stack words after r0-r3. */
    uint8_t arguments;
    /* Consecutive saved VFP words starting at s0; a double takes two. */
    uint8_t vfp_words;
    uint8_t result;
    uint8_t copy_out_on_positive;
    uint8_t flags;
    zzapp_svc_pointer_t pointers[ZZAPP_SVC_POINTERS];
} zzapp_svc_descriptor_t;

#define ZZAPP_SVC_GL_FIRST 128U
/* Veneer number of aar_ext_zz9000.gl_bind_flags: the first number after the
 * aar_api slots. */
#define ZZAPP_SVC_EXT_GL_BIND_FLAGS AAR_API_SLOT_COUNT
const zzapp_svc_descriptor_t *zzapp_svc_api_descriptor(uint32_t slot);
const zzapp_svc_descriptor_t *zzapp_svc_gl_descriptor(uint32_t slot);

uint32_t zzapp_svc_api_count(void);
uint32_t zzapp_svc_gl_count(void);
uintptr_t zzapp_svc_api_veneer(uint32_t slot);
uintptr_t zzapp_svc_gl_veneer(uint32_t slot);
/*
 * Per-app state below is kept in the app's process record (its tables area
 * and svc part). Every `pid` is a record index; a pid outside the record
 * table fails: AAR_E_INVAL, NULL, or no effect.
 */
int zzapp_svc_set_veneer_alias(uint32_t pid, uintptr_t address);
int zzapp_svc_set_table_aliases(uint32_t pid, uintptr_t api_address,
                                uintptr_t gl_address);
int zzapp_svc_is_veneer(uintptr_t address);
int zzapp_svc_copy_api(aar_api *destination, const aar_api *source);
/* Fill the API table page of record `pid` and return it. */
const aar_api *zzapp_svc_api_for_slot(uint32_t pid,
                                        const aar_api *source);
/* The GL table page of record `pid`. */
aar_gl *zzapp_svc_gl_for_slot(uint32_t pid);
int zzapp_svc_copy_gl(aar_gl *destination, const aar_gl *source);
/* The record's aar_ext_zz9000 as the app sees it (valid after
 * zzapp_svc_api_for_slot), or NULL when the runtime has none. */
const aar_ext_zz9000 *zzapp_svc_ext_for_slot(uint32_t pid);
void zzapp_svc_gl_release(uint32_t pid, uint32_t generation);

/* A zero-length range is valid; all nonempty ranges must be fully mapped for
 * the requested user access. */
int zzapp_svc_check_user(const zzapp_as_t *as, uint32_t address,
                         uint32_t bytes, int write);

/*
 * Compact user-call state built by the SVC vector on the current app's
 * kernel stack.  VFP holds s0-s15, the only VFP argument registers an app
 * call can present to the dispatcher.
 */
typedef struct {
    uint32_t user_sp;
    uint32_t user_lr;
    uint32_t spsr;
    uint32_t vfp[16];
    uint32_t r[13];
    uint32_t exception_lr;
} zzapp_svc_frame_t;
/* zzapp_kernel_asm.S builds this frame by offset (SVC_FRAME_BYTES = 136). */
_Static_assert(__builtin_offsetof(zzapp_svc_frame_t, vfp) == 12, "svc vfp");
_Static_assert(__builtin_offsetof(zzapp_svc_frame_t, r) == 76, "svc r0");
_Static_assert(__builtin_offsetof(zzapp_svc_frame_t, exception_lr) == 128,
               "svc return address");
_Static_assert(sizeof(zzapp_svc_frame_t) <= 136, "svc frame size");

#define ZZAPP_GL_TELEMETRY_TOP 8U
typedef struct {
    uint32_t frames;
    uint32_t gl_calls;
    uint32_t gl_calls_per_frame;
    uint32_t max_gl_calls;
    uint32_t lock_acquisitions;
    uint32_t lock_contention;
    uint32_t descriptor_failures;
    uint32_t pointer_failures;
    /* Draw validation counts: spans attempted and sparse-span fallbacks. */
    uint32_t array_span_checks;
    uint32_t array_span_fallbacks;
    uint32_t average_boundary_cycles;
    uint32_t average_descriptor_cycles;
    uint32_t average_lock_cycles;
    uint32_t average_frontend_cycles;
    uint32_t boundary_share_percent;
    uint32_t descriptor_share_percent;
    uint32_t lock_share_percent;
    uint32_t top_slots[ZZAPP_GL_TELEMETRY_TOP];
    uint32_t top_counts[ZZAPP_GL_TELEMETRY_TOP];
} zzapp_gl_telemetry_snapshot_t;

#if ZZAPP_PERF_COUNTERS
void zzapp_svc_gl_telemetry_reset(uint32_t pid);
int zzapp_svc_gl_telemetry_swap(uint32_t pid, uint64_t now_us,
                                 zzapp_gl_telemetry_snapshot_t *snapshot);
void zzapp_svc_gl_telemetry_report(uint32_t pid,
                                    const zzapp_gl_telemetry_snapshot_t *snapshot);
void zzapp_svc_gl_telemetry_lock_begin(uint32_t pid);
void zzapp_svc_gl_telemetry_lock_end(uint32_t pid, int contended);

/* Reset and print the core-1 PMU breakdown for one app lifecycle. The
 * counters themselves live in the record; the SVC vector reaches them
 * through zzapp_svc_counter_block (zzapp_kernel.h). */
void zzapp_svc_counters_reset(uint32_t pid);
void zzapp_svc_counters_report(uint32_t pid);
int zzapp_svc_counters_sampled(uint32_t pid);
#else
static inline void zzapp_svc_gl_telemetry_reset(uint32_t pid)
{ (void)pid; }
static inline int zzapp_svc_gl_telemetry_swap(
    uint32_t pid, uint64_t now_us, zzapp_gl_telemetry_snapshot_t *snapshot)
{ (void)pid; (void)now_us; (void)snapshot; return 0; }
static inline void zzapp_svc_gl_telemetry_report(
    uint32_t pid, const zzapp_gl_telemetry_snapshot_t *snapshot)
{ (void)pid; (void)snapshot; }
static inline void zzapp_svc_gl_telemetry_lock_begin(uint32_t pid)
{ (void)pid; }
static inline void zzapp_svc_gl_telemetry_lock_end(uint32_t pid, int contended)
{ (void)pid; (void)contended; }
static inline void zzapp_svc_counters_reset(uint32_t pid)
{ (void)pid; }
static inline void zzapp_svc_counters_report(uint32_t pid)
{ (void)pid; }
static inline int zzapp_svc_counters_sampled(uint32_t pid)
{ (void)pid; return 0; }
#endif

/* Called by the SVC vector after it has saved the user-call state. */
void zzapp_svc_dispatch(zzapp_svc_frame_t *frame);
/* Veneer number of the latest SVC of record `pid` (GL calls are 128 and
 * up), for the stop report; 0 for a pid outside the table. */
uint32_t zzapp_svc_last_number_for(uint32_t pid);

#endif
