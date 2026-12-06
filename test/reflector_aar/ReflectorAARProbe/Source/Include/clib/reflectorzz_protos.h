#ifndef CLIB_REFLECTORZZ_PROTOS_H
#define CLIB_REFLECTORZZ_PROTOS_H

/*
 * reflectorzz.library protos
 */

#include <exec/types.h>
#include <utility/tagitem.h>

#include <libraries/reflectorzz.h>

LONG RZZ_AvailableTagList(struct TagItem *tags);
LONG RZZ_AvailableTags(Tag tag1, ...);
struct RZZRenderer *RZZ_AllocRendererTagList(struct TagItem *tags);
struct RZZRenderer *RZZ_AllocRendererTags(Tag tag1, ...);
void RZZ_FreeRenderer(struct RZZRenderer *renderer);
BOOL RZZ_SetSceneTagList(struct RZZRenderer *renderer, APTR scene, struct TagItem *tags);
BOOL RZZ_SetSceneTags(struct RZZRenderer *renderer, APTR scene, Tag tag1, ...);
BOOL RZZ_StartRenderTagList(struct RZZRenderer *renderer, struct TagItem *tags);
BOOL RZZ_StartRenderTags(struct RZZRenderer *renderer, Tag tag1, ...);
LONG RZZ_PollRender(struct RZZRenderer *renderer, struct Picture *picture, struct RZZProgress *progress);
void RZZ_StopRender(struct RZZRenderer *renderer);
ULONG RZZ_GetRendererAttr(struct RZZRenderer *renderer, ULONG attr);
/* diagnostics only (Reflector's card test tools) */
LONG RZZ_TestTagList(struct RZZRenderer *renderer, struct TagItem *tags);
LONG RZZ_TestTags(struct RZZRenderer *renderer, Tag tag1, ...);

#endif
