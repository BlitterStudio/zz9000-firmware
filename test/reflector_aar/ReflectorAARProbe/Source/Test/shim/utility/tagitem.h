#ifndef UTILITY_TAGITEM_H
#define UTILITY_TAGITEM_H

/*
 * Host stand-in for <utility/tagitem.h>, for unit tests ONLY: enough for a
 * library's public header (its tag numbers and prototypes) to compile.
 */

#include <exec/types.h>

typedef ULONG Tag;

struct TagItem
{
    Tag   ti_Tag;
    ULONG ti_Data;
};

#define TAG_DONE    0UL
#define TAG_END     0UL
#define TAG_IGNORE  1UL
#define TAG_MORE    2UL
#define TAG_SKIP    3UL
#define TAG_USER    0x80000000UL

#endif
