#ifndef _INLINE_REFLECTORZZ_H
#define _INLINE_REFLECTORZZ_H

#ifndef CLIB_REFLECTORZZ_PROTOS_H
#define CLIB_REFLECTORZZ_PROTOS_H
#endif

#ifndef __INLINE_MACROS_H
#include <inline/macros.h>
#endif

#ifndef  EXEC_TYPES_H
#include <exec/types.h>
#endif
#ifndef  UTILITY_TAGITEM_H
#include <utility/tagitem.h>
#endif
#ifndef  LIBRARIES_REFLECTORZZ_H
#include <libraries/reflectorzz.h>
#endif

#ifndef REFLECTORZZ_BASE_NAME
#define REFLECTORZZ_BASE_NAME ReflectorZZBase
#endif

#define RZZ_AvailableTagList(tags) \
	LP1(0x1e, LONG, RZZ_AvailableTagList, struct TagItem *, tags, a0, \
	, REFLECTORZZ_BASE_NAME)

#ifndef NO_INLINE_STDARG
#define RZZ_AvailableTags(tags...) \
	({ULONG _tags[] = {tags}; RZZ_AvailableTagList((struct TagItem *) _tags);})
#endif

#define RZZ_AllocRendererTagList(tags) \
	LP1(0x24, struct RZZRenderer *, RZZ_AllocRendererTagList, struct TagItem *, tags, a0, \
	, REFLECTORZZ_BASE_NAME)

#ifndef NO_INLINE_STDARG
#define RZZ_AllocRendererTags(tags...) \
	({ULONG _tags[] = {tags}; RZZ_AllocRendererTagList((struct TagItem *) _tags);})
#endif

#define RZZ_FreeRenderer(renderer) \
	LP1NR(0x2a, RZZ_FreeRenderer, struct RZZRenderer *, renderer, a0, \
	, REFLECTORZZ_BASE_NAME)

#define RZZ_SetSceneTagList(renderer, scene, tags) \
	LP3(0x30, BOOL, RZZ_SetSceneTagList, struct RZZRenderer *, renderer, a0, APTR, scene, a1, struct TagItem *, tags, a2, \
	, REFLECTORZZ_BASE_NAME)

#ifndef NO_INLINE_STDARG
#define RZZ_SetSceneTags(renderer, scene, tags...) \
	({ULONG _tags[] = {tags}; RZZ_SetSceneTagList((renderer), (scene), (struct TagItem *) _tags);})
#endif

#define RZZ_StartRenderTagList(renderer, tags) \
	LP2(0x36, BOOL, RZZ_StartRenderTagList, struct RZZRenderer *, renderer, a0, struct TagItem *, tags, a1, \
	, REFLECTORZZ_BASE_NAME)

#ifndef NO_INLINE_STDARG
#define RZZ_StartRenderTags(renderer, tags...) \
	({ULONG _tags[] = {tags}; RZZ_StartRenderTagList((renderer), (struct TagItem *) _tags);})
#endif

#define RZZ_PollRender(renderer, picture, progress) \
	LP3(0x3c, LONG, RZZ_PollRender, struct RZZRenderer *, renderer, a0, struct Picture *, picture, a1, struct RZZProgress *, progress, a2, \
	, REFLECTORZZ_BASE_NAME)

#define RZZ_StopRender(renderer) \
	LP1NR(0x42, RZZ_StopRender, struct RZZRenderer *, renderer, a0, \
	, REFLECTORZZ_BASE_NAME)

#define RZZ_GetRendererAttr(renderer, attr) \
	LP2(0x48, ULONG, RZZ_GetRendererAttr, struct RZZRenderer *, renderer, a0, ULONG, attr, d0, \
	, REFLECTORZZ_BASE_NAME)

/* diagnostics only (Reflector's card test tools) */
#define RZZ_TestTagList(renderer, tags) \
	LP2(0x4e, LONG, RZZ_TestTagList, struct RZZRenderer *, renderer, a0, struct TagItem *, tags, a1, \
	, REFLECTORZZ_BASE_NAME)

#ifndef NO_INLINE_STDARG
#define RZZ_TestTags(renderer, tags...) \
	({ULONG _tags[] = {tags}; RZZ_TestTagList((renderer), (struct TagItem *) _tags);})
#endif

#endif /*  _INLINE_REFLECTORZZ_H  */
