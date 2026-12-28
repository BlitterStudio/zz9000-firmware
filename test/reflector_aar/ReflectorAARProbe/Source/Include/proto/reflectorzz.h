#ifndef _PROTO_REFLECTORZZ_H
#define _PROTO_REFLECTORZZ_H

#ifndef EXEC_TYPES_H
#include <exec/types.h>
#endif
#if !defined(CLIB_REFLECTORZZ_PROTOS_H) && !defined(__GNUC__)
#include <clib/reflectorzz_protos.h>
#endif

#ifndef __NOLIBBASE__
extern struct Library *ReflectorZZBase;
#endif

#ifdef __GNUC__
#ifdef __AROS__
#include <defines/reflectorzz.h>
#else
#include <inline/reflectorzz.h>
#endif
#elif defined(__VBCC__)
#include <inline/reflectorzz_protos.h>
#else
#include <pragma/reflectorzz_lib.h>
#endif

#endif	/*  _PROTO_REFLECTORZZ_H  */
