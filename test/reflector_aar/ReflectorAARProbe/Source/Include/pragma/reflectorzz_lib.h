#ifndef _INCLUDE_PRAGMA_REFLECTORZZ_LIB_H
#define _INCLUDE_PRAGMA_REFLECTORZZ_LIB_H

#ifndef CLIB_REFLECTORZZ_PROTOS_H
#include <clib/reflectorzz_protos.h>
#endif

#if defined(AZTEC_C) || defined(__MAXON__) || defined(__STORM__)
#pragma amicall(ReflectorZZBase,0x01e,RZZ_AvailableTagList(a0))
#pragma amicall(ReflectorZZBase,0x024,RZZ_AllocRendererTagList(a0))
#pragma amicall(ReflectorZZBase,0x02a,RZZ_FreeRenderer(a0))
#pragma amicall(ReflectorZZBase,0x030,RZZ_SetSceneTagList(a0,a1,a2))
#pragma amicall(ReflectorZZBase,0x036,RZZ_StartRenderTagList(a0,a1))
#pragma amicall(ReflectorZZBase,0x03c,RZZ_PollRender(a0,a1,a2))
#pragma amicall(ReflectorZZBase,0x042,RZZ_StopRender(a0))
#pragma amicall(ReflectorZZBase,0x048,RZZ_GetRendererAttr(a0,d0))
#pragma amicall(ReflectorZZBase,0x04e,RZZ_TestTagList(a0,a1))
#endif
#if defined(_DCC) || defined(__SASC)
#pragma  libcall ReflectorZZBase RZZ_AvailableTagList   01e 801
#pragma  libcall ReflectorZZBase RZZ_AllocRendererTagList 024 801
#pragma  libcall ReflectorZZBase RZZ_FreeRenderer       02a 801
#pragma  libcall ReflectorZZBase RZZ_SetSceneTagList    030 a9803
#pragma  libcall ReflectorZZBase RZZ_StartRenderTagList 036 9802
#pragma  libcall ReflectorZZBase RZZ_PollRender         03c a9803
#pragma  libcall ReflectorZZBase RZZ_StopRender         042 801
#pragma  libcall ReflectorZZBase RZZ_GetRendererAttr    048 0802
#pragma  libcall ReflectorZZBase RZZ_TestTagList        04e 9802
#endif
#ifdef __STORM__
#pragma tagcall(ReflectorZZBase,0x01e,RZZ_AvailableTags(a0))
#pragma tagcall(ReflectorZZBase,0x024,RZZ_AllocRendererTags(a0))
#pragma tagcall(ReflectorZZBase,0x030,RZZ_SetSceneTags(a0,a1,a2))
#pragma tagcall(ReflectorZZBase,0x036,RZZ_StartRenderTags(a0,a1))
#pragma tagcall(ReflectorZZBase,0x04e,RZZ_TestTags(a0,a1))
#endif
#ifdef __SASC_60
#pragma  tagcall ReflectorZZBase RZZ_AvailableTags      01e 801
#pragma  tagcall ReflectorZZBase RZZ_AllocRendererTags  024 801
#pragma  tagcall ReflectorZZBase RZZ_SetSceneTags       030 a9803
#pragma  tagcall ReflectorZZBase RZZ_StartRenderTags    036 9802
#pragma  tagcall ReflectorZZBase RZZ_TestTags           04e 9802
#endif

#endif	/*  _INCLUDE_PRAGMA_REFLECTORZZ_LIB_H  */
