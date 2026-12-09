/*
 * probescene.h -- ReflectorAARProbe's fixed scene (probescene.c, made by
 * zz/tools/probe_scene.sh): the RZZT stream, the core it was made for,
 * what its picture must be, and the tone map for a PPM of it.
 *
 * Copyright (c) 2026 Marcus Gerards. MIT licence: see probecore.h.
 */

#ifndef PROBESCENE_H
#define PROBESCENE_H

#include <exec/types.h>
#include "probecore.h"

extern const char  probe_scene_name[];      /* "Showcase" */
extern const char  probe_scene_desc[];      /* what it is, its size and quality */
extern const ULONG probe_core_id;           /* the RZZ_CORE_ID it was made for */
extern const ULONG probe_ref_sum;           /* FNV-1a over the reference's RGBE */
extern const ULONG probe_ref_ppm_sum;       /* ... over its PPM's pixel bytes */
extern const ULONG probe_ref_rays;          /* the rays the host's render cast */
extern const ULONG probe_rzzt_words;
extern const ULONG probe_rzzt[];
extern const UBYTE probe_tone[];            /* PROBE_TONE_ROWS * 256 */

#endif /* PROBESCENE_H */
