/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Private to zzapp_gl.c. Native MiniGL has its own list implementation. */
#ifndef ZZAPP_GL_LISTS_H
#define ZZAPP_GL_LISTS_H

#define APP_LIST_MAX_NESTING 64U
#define APP_LIST_BLOCK_BYTES 4096U
#define APP_GL_LIST_MODE 0x0b30U
#define APP_GL_MAX_LIST_NESTING 0x0b31U
#define APP_GL_LIST_BASE 0x0b32U
#define APP_GL_LIST_INDEX 0x0b33U

enum list_kind {
    LIST_OUTSIDE, LIST_ANYWHERE, LIST_BEGIN, LIST_END, LIST_CALL, LIST_CALLS
};

typedef void (*list_exec_fn)(const void *);

struct list_cmd {
    list_exec_fn execute;
    uint32_t bytes;
    enum list_kind kind;
    _Alignas(double) uint8_t payload[];
};

struct list_block {
    struct list_block *next;
    uint32_t used, capacity;
    _Alignas(double) uint8_t data[];
};

struct list_entry {
    uint32_t name;
    uint8_t defined;
    struct list_block *first;
};

struct list_frame {
    const struct list_block *block;
    uint32_t at;
    const uint32_t *offsets;
    uint32_t remaining;
    unsigned skip_end;
};

/* The module admits one app context at a time. All buffers are charged to
 * its typed allocation owner and reclaimed before that owner closes. The
 * replay stack belongs here as well: the host can discard a parked SVC. */
static struct {
    struct list_entry *entries;
    uint32_t count, capacity;
    uint32_t compiling, mode, base;
    unsigned enabled, in_begin, failed, depth;
    struct list_block *first, *last;
    struct list_frame frames[APP_LIST_MAX_NESTING];
} app_lists;

static void list_free_blocks(struct list_block *block)
{
    while (block) {
        struct list_block *next = block->next;

        free(block);
        block = next;
    }
}

static void list_reset(void)
{
    for (uint32_t i = 0; i < app_lists.count; ++i)
        list_free_blocks(app_lists.entries[i].first);
    list_free_blocks(app_lists.first);
    free(app_lists.entries);
    memset(&app_lists, 0, sizeof(app_lists));
}

static uint32_t list_lower_bound(uint32_t name)
{
    uint32_t lo = 0, hi = app_lists.count;

    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2U;

        if (app_lists.entries[mid].name < name)
            lo = mid + 1U;
        else
            hi = mid;
    }
    return lo;
}

/* Caller fills the new entries and their names on success. */
static int list_insert(uint32_t at, uint32_t count)
{
    const uint32_t limit = MINIGL_CARD_POOL_LIMIT_BYTES / sizeof(struct list_entry);
    uint32_t needed;

    if (count > limit - app_lists.count)
        return 0;
    needed = app_lists.count + count;
    if (needed > app_lists.capacity) {
        uint32_t capacity = app_lists.capacity ? app_lists.capacity * 2U : 16U;
        struct list_entry *entries;

        if (capacity < needed)
            capacity = needed;
        if (capacity > limit)
            capacity = limit;
        entries = realloc(app_lists.entries, capacity * sizeof(*entries));
        if (!entries)
            return 0;
        app_lists.entries = entries;
        app_lists.capacity = capacity;
    }
    if (at < app_lists.count)
        memmove(app_lists.entries + at + count, app_lists.entries + at,
                (app_lists.count - at) * sizeof(*app_lists.entries));
    app_lists.count = needed;
    return 1;
}

static int list_outside(struct AmiberryContext *c)
{
    if (!c)
        return 0;
    if (app_lists.in_begin || c->in_begin) {
        amiberry_error(c, GL_INVALID_OPERATION);
        return 0;
    }
    return 1;
}

/* This branch in the typed wrappers is the only list work on scalar
 * immediate calls. The interpreter calls their execution bodies directly. */
static inline int list_compiling(void)
{
    return __builtin_expect(app_lists.compiling != 0U, 0);
}

static void *list_append(enum list_kind kind, list_exec_fn execute, uint64_t payload)
{
    const uint32_t align = _Alignof(struct list_cmd);
    struct list_block *block = app_lists.last;
    struct list_cmd *cmd;
    uint32_t bytes;

    if (app_lists.failed)
        return NULL;
    if (payload > MINIGL_CARD_POOL_LIMIT_BYTES - sizeof(*block) - sizeof(*cmd) - align)
        goto oom;
    bytes = (uint32_t)((sizeof(*cmd) + payload + align - 1U) & ~(uint64_t)(align - 1U));
    if (!block || bytes > block->capacity - block->used) {
        uint32_t capacity = bytes > APP_LIST_BLOCK_BYTES ? bytes : APP_LIST_BLOCK_BYTES;
        struct list_block *next = memalign(_Alignof(struct list_block),
                                           sizeof(*block) + capacity);

        if (!next)
            goto oom;
        *next = (struct list_block){ .capacity = capacity };
        if (block)
            block->next = next;
        else
            app_lists.first = next;
        app_lists.last = block = next;
    }
    cmd = (struct list_cmd *)(void *)(block->data + block->used);
    cmd->bytes = bytes;
    cmd->kind = kind;
    cmd->execute = execute;
    block->used += bytes;
    return cmd->payload;

oom:
    /* Keep the previous definition; report failure from EndList. */
    app_lists.failed = 1U;
    return NULL;
}

static int list_save(enum list_kind kind, list_exec_fn exec,
                     const void *data, uint32_t bytes)
{
    struct AmiberryContext *c = amiberry_context(CTX);
    void *dest;

    if ((kind == LIST_OUTSIDE && !list_outside(c)) || !c)
        return 0;
    if (kind == LIST_BEGIN) {
        if (app_lists.in_begin || c->in_begin) {
            amiberry_error(c, GL_INVALID_OPERATION);
            return 0;
        }
        if (*(const uint32_t *)data > ZZAPP_GL_LAST_PRIMITIVE) {
            amiberry_error(c, GL_INVALID_ENUM);
            return 0;
        }
        app_lists.in_begin = 1U;
    } else if (kind == LIST_END) {
        if (!app_lists.in_begin) {
            amiberry_error(c, GL_INVALID_OPERATION);
            return 0;
        }
        app_lists.in_begin = 0U;
    }
    dest = list_append(kind, exec, bytes);
    if (dest && bytes)
        memcpy(dest, data, bytes);
    return app_lists.mode == ZZAPP_GL_COMPILE_AND_EXECUTE;
}

static uint32_t w_GenLists(int32_t range)
{
    struct AmiberryContext *c;
    uint64_t name = 1U;
    uint32_t at = 0U, result = 0U;

    ENTER();
    c = amiberry_context(CTX);
    if (list_outside(c)) {
        if (range < 0)
            amiberry_error(c, GL_INVALID_VALUE);
        else if (range) {
            while (at < app_lists.count && name + (uint32_t)range > app_lists.entries[at].name)
                name = (uint64_t)app_lists.entries[at++].name + 1U;
            if (name + (uint32_t)range <= UINT64_C(0x100000000) &&
                list_insert(at, (uint32_t)range)) {
                result = (uint32_t)name;
                for (uint32_t i = 0U; i < (uint32_t)range; ++i)
                    app_lists.entries[at + i] = (struct list_entry){ .name = result + i };
            }
        }
    }
    LEAVE();
    return result;
}

static void w_DeleteLists(uint32_t name, int32_t range)
{
    struct AmiberryContext *c;

    ENTER();
    c = amiberry_context(CTX);
    if (list_outside(c)) {
        if (range < 0)
            amiberry_error(c, GL_INVALID_VALUE);
        else if (range) {
            uint32_t at = list_lower_bound(name), end = at;
            uint64_t limit = (uint64_t)name + (uint32_t)range;

            while (end < app_lists.count && app_lists.entries[end].name < limit)
                list_free_blocks(app_lists.entries[end++].first);
            if (end != at) {
                memmove(app_lists.entries + at, app_lists.entries + end,
                        (app_lists.count - end) * sizeof(*app_lists.entries));
                app_lists.count -= end - at;
                if (!app_lists.count) {
                    free(app_lists.entries);
                    app_lists.entries = NULL;
                    app_lists.capacity = 0U;
                }
            }
        }
    }
    LEAVE();
}

static void w_NewList(uint32_t name, uint32_t mode)
{
    struct AmiberryContext *c;

    ENTER();
    c = amiberry_context(CTX);
    if (list_outside(c)) {
        if (app_lists.compiling)
            amiberry_error(c, GL_INVALID_OPERATION);
        else if (!name)
            amiberry_error(c, GL_INVALID_VALUE);
        else if (mode != ZZAPP_GL_COMPILE && mode != ZZAPP_GL_COMPILE_AND_EXECUTE)
            amiberry_error(c, GL_INVALID_ENUM);
        else {
            /* Allocation starts with the first command; SVC can mirror this
             * transition without probing the context or consuming errors. */
            app_lists.compiling = name;
            app_lists.mode = mode;
        }
    }
    LEAVE();
}

static void w_EndList(void)
{
    struct AmiberryContext *c;

    ENTER();
    c = amiberry_context(CTX);
    if (list_outside(c)) {
        uint32_t name = app_lists.compiling;

        if (!name)
            amiberry_error(c, GL_INVALID_OPERATION);
        else {
            uint32_t at = list_lower_bound(name);
            int exists = at < app_lists.count && app_lists.entries[at].name == name;

            if (app_lists.failed || (!exists && !list_insert(at, 1U))) {
                list_free_blocks(app_lists.first);
                amiberry_error(c, GL_OUT_OF_MEMORY);
            } else {
                if (exists)
                    list_free_blocks(app_lists.entries[at].first);
                app_lists.entries[at] = (struct list_entry){
                    .name = name, .defined = 1U, .first = app_lists.first
                };
            }
            app_lists.first = app_lists.last = NULL;
            app_lists.compiling = app_lists.mode = app_lists.failed = 0U;
        }
    }
    LEAVE();
}

static void list_push(uint32_t name)
{
    uint32_t at;

    if (!name || app_lists.depth == APP_LIST_MAX_NESTING)
        return;
    at = list_lower_bound(name);
    if (at < app_lists.count && app_lists.entries[at].name == name && app_lists.entries[at].first)
        app_lists.frames[app_lists.depth++] = (struct list_frame){ .block = app_lists.entries[at].first };
}

static void list_run(struct AmiberryContext *c, uint32_t name)
{
    unsigned budget = 1U;
    GLboolean enclosing_begin = c->in_begin;

    list_push(name);
    while (app_lists.depth) {
        struct list_frame *frame = &app_lists.frames[app_lists.depth - 1U];
        const struct list_cmd *cmd;

        if (--budget == 0U) {
            if (zzapp_services_stop_requested())
                break;
            budget = 64U;
        }
        if (frame->remaining) {
            --frame->remaining;
            list_push(app_lists.base + *frame->offsets++);
            continue;
        }
        if (!frame->block) {
            --app_lists.depth;
            continue;
        }
        if (frame->at == frame->block->used) {
            frame->block = frame->block->next;
            frame->at = 0U;
            continue;
        }
        cmd = (const struct list_cmd *)(const void *)(frame->block->data + frame->at);
        frame->at += cmd->bytes;
        switch (cmd->kind) {
        case LIST_CALL:
            list_push(*(const uint32_t *)(const void *)cmd->payload);
            continue;
        case LIST_CALLS: {
            const uint32_t *offsets = (const uint32_t *)(const void *)cmd->payload;

            frame->remaining = *offsets++;
            frame->offsets = offsets;
            continue;
        }
        case LIST_BEGIN:
            if (c->in_begin) {
                /* Leave the caller's primitive open at the matching End. */
                frame->skip_end = 1U;
                amiberry_error(c, GL_INVALID_OPERATION);
                continue;
            }
            break;
        case LIST_END:
            if (frame->skip_end) {
                frame->skip_end = 0U;
                continue;
            }
            break;
        case LIST_OUTSIDE:
            if (c->in_begin) {
                amiberry_error(c, GL_INVALID_OPERATION);
                continue;
            }
            break;
        case LIST_ANYWHERE:
            break;
        }
        cmd->execute(cmd->payload);
    }
    if (app_lists.depth) {
        if (!enclosing_begin && c->in_begin) {
            c->discard_begin = GL_TRUE;
            GLEnd(CTX);
        }
        app_lists.depth = 0U;
    }
}

static void w_CallList(uint32_t name)
{
    struct AmiberryContext *c;

    ENTER();
    c = amiberry_context(CTX);
    if (c && name && (!list_compiling() || list_save(LIST_CALL, NULL, &name, sizeof(name))))
        list_run(c, name);
    LEAVE();
}

/* Convert the integer part of an IEEE float to a name offset modulo 2^32,
 * without undefined out-of-range casts (including NaN and infinity). */
static uint32_t list_float_offset(const void *src)
{
    uint32_t bits, integer;
    int exponent;

    memcpy(&bits, src, sizeof(bits));
    exponent = (int)((bits >> 23) & 0xffU) - 127;
    if (exponent < 0 || exponent >= 55)
        return 0U;
    integer = (bits & 0x7fffffU) | 0x800000U;
    integer = exponent < 23 ? integer >> (23 - exponent) : integer << (exponent - 23);
    return bits >> 31 ? 0U - integer : integer;
}

static uint32_t list_offset(uint32_t type, const uint8_t *src, uint32_t bytes)
{
    switch (type) {
    case GL_BYTE: {
        int8_t value;
        memcpy(&value, src, sizeof(value));
        return (uint32_t)value;
    }
    case GL_UNSIGNED_BYTE:
        return *src;
    case GL_SHORT: {
        int16_t value;
        memcpy(&value, src, sizeof(value));
        return (uint32_t)value;
    }
    case GL_UNSIGNED_SHORT: {
        uint16_t value;
        memcpy(&value, src, sizeof(value));
        return value;
    }
    case GL_INT: case GL_UNSIGNED_INT: {
        uint32_t value;
        memcpy(&value, src, sizeof(value));
        return value;
    }
    case GL_FLOAT:
        return list_float_offset(src);
    default: { /* GL_2_BYTES, GL_3_BYTES, GL_4_BYTES: most significant first. */
        uint32_t value = 0U;
        for (uint32_t i = 0U; i < bytes; ++i)
            value = (value << 8) | src[i];
        return value;
    }
    }
}

static void w_CallLists(int32_t count, uint32_t type, const void *data)
{
    struct AmiberryContext *c;
    const uint8_t *src = data;
    uint32_t bytes = zzapp_gl_list_element_bytes(type);
    uint32_t *saved = NULL;

    ENTER();
    c = amiberry_context(CTX);
    if (!c)
        goto done;
    if (!bytes) {
        amiberry_error(c, GL_INVALID_ENUM);
        goto done;
    }
    if (count < 0 || (count && !src)) {
        amiberry_error(c, GL_INVALID_VALUE);
        goto done;
    }
    if (!count)
        goto done;
    if (list_compiling()) {
        saved = list_append(LIST_CALLS, NULL, ((uint64_t)(uint32_t)count + 1U) * sizeof(*saved));
        if (saved) {
            *saved++ = (uint32_t)count;
            for (uint32_t i = 0U; i < (uint32_t)count; ++i)
                saved[i] = list_offset(type, src + (size_t)i * bytes, bytes);
        }
        if (app_lists.mode == ZZAPP_GL_COMPILE)
            goto done;
    }
    for (uint32_t i = 0U; i < (uint32_t)count && !zzapp_services_stop_requested(); ++i)
        list_run(c, app_lists.base + (saved ? saved[i] : list_offset(type, src + (size_t)i * bytes, bytes)));

done:
    LEAVE();
}

static void d_ListBase(uint32_t base) { app_lists.base = base; }

/* Generate typed payloads and replay functions from the same declarations
 * as the immediate wrappers. Parameters are only packed during compilation. */
#define LIST_FIELDS(...) __VA_ARGS__
#define LIST_TYPED(kind, name, params, fields, args, call, replay)                \
    struct list_##name { LIST_FIELDS fields };                                   \
    static void r_##name(const void *data)                                        \
    {                                                                           \
        const struct list_##name *p = data;                                       \
        d_##name replay;                                                         \
    }                                                                           \
    static void w_##name params                                                  \
    {                                                                           \
        ENTER();                                                                 \
        if (!list_compiling() || list_save(kind, r_##name,                         \
            &(const struct list_##name){ LIST_FIELDS args }, sizeof(struct list_##name))) \
            d_##name call;                                                       \
        LEAVE();                                                                 \
    }

#define LIST_VOID(kind, name, body)                                               \
    static inline void d_##name(void) { body; }                                   \
    static void r_##name(const void *data) { (void)data; d_##name(); }             \
    static void w_##name(void)                                                    \
    {                                                                            \
        ENTER();                                                                 \
        if (!list_compiling() || list_save(kind, r_##name, NULL, 0U))              \
            d_##name();                                                          \
        LEAVE();                                                                 \
    }

#define LIST_1(kind, name, T0, body)                                              \
    static inline void d_##name(T0 a) { body; }                                  \
    LIST_TYPED(kind, name, (T0 a), (T0 a;), (a), (a), (p->a))
#define LIST_2(kind, name, T0, T1, body)                                          \
    static inline void d_##name(T0 a, T1 b) { body; }                             \
    LIST_TYPED(kind, name, (T0 a, T1 b), (T0 a; T1 b;), (a, b), (a, b), (p->a, p->b))
#define LIST_3(kind, name, T0, T1, T2, body)                                      \
    static inline void d_##name(T0 a, T1 b, T2 c) { body; }                        \
    LIST_TYPED(kind, name, (T0 a, T1 b, T2 c), (T0 a; T1 b; T2 c;),                 \
               (a, b, c), (a, b, c), (p->a, p->b, p->c))
#define LIST_4(kind, name, T0, T1, T2, T3, body)                                  \
    static inline void d_##name(T0 a, T1 b, T2 c, T3 d) { body; }                  \
    LIST_TYPED(kind, name, (T0 a, T1 b, T2 c, T3 d), (T0 a; T1 b; T2 c; T3 d;),     \
               (a, b, c, d), (a, b, c, d), (p->a, p->b, p->c, p->d))
#define LIST_6D(name, body)                                                       \
    static inline void d_##name(double a, double b, double c, double d, double e, double f) { body; } \
    LIST_TYPED(LIST_OUTSIDE, name, (double a, double b, double c, double d, double e, double f), \
               (double a,b,c,d,e,f;), (a,b,c,d,e,f), (a,b,c,d,e,f),                 \
               (p->a,p->b,p->c,p->d,p->e,p->f))

/* Fixed and pname-sized input vectors have no pointers in their payload. */
#define LIST_VECTOR(kind, name, params, fields, args, call, replay, values)       \
    struct list_##name { LIST_FIELDS fields };                                   \
    static void r_##name(const void *data)                                        \
    {                                                                            \
        const struct list_##name *p = data;                                       \
        d_##name replay;                                                          \
    }                                                                            \
    static void w_##name params                                                   \
    {                                                                            \
        ENTER();                                                                 \
        if (v) {                                                                 \
            if (!list_compiling()) {                                             \
                d_##name call;                                                   \
            } else {                                                             \
                struct list_##name value = { LIST_FIELDS args };                 \
                memcpy(value.v, v, (values) * sizeof(*v));                        \
                if (list_save(kind, r_##name, &value, sizeof(value)))             \
                    d_##name call;                                               \
            }                                                                    \
        }                                                                        \
        LEAVE();                                                                 \
    }

#define LIST_VECTOR_1(kind, name, T, n, body)                                    \
    static inline void d_##name(const T *v) { body; }                             \
    LIST_VECTOR(kind, name, (const T *v), (T v[n];), (0), (v), (p->v), (n))

LIST_TYPED(LIST_OUTSIDE, ListBase, (uint32_t base), (uint32_t base;),
           (base), (base), (p->base))

enum list_image_kind { LIST_DEFINE_IMAGE, LIST_UPDATE_IMAGE, LIST_BUILD_MIPS };

struct list_image {
    enum list_image_kind kind;
    uint32_t target, format, type;
    int32_t level, internal, x, y, width, height, border;
    uint8_t pixels, swap_bytes, lsb_first;
};

static int32_t list_execute_image(const struct list_image *image, const void *pixels)
{
    switch (image->kind) {
    case LIST_DEFINE_IMAGE:
        GLTexImage2D(CTX, image->target, image->level, image->internal,
                     image->width, image->height, image->border,
                     image->format, image->type, pixels);
        break;
    case LIST_UPDATE_IMAGE:
        GLTexSubImage2D(CTX, image->target, image->level, image->x, image->y,
                        image->width, image->height, image->format, image->type, pixels);
        break;
    case LIST_BUILD_MIPS:
        return GLUBuild2DMipmaps(CTX, image->target, image->internal, image->width,
                                image->height, image->format, image->type, pixels);
    }
    return 0;
}

static int32_t list_execute_saved_image(struct AmiberryContext *c,
                                         const struct list_image *image)
{
    GLint unpack[6];
    int32_t result;

    memcpy(unpack, c->unpack, sizeof(unpack));
    /* Rows were gathered at compile time; the element byte order wasn't
     * changed. Let the usual upload apply that part of unpack exactly once. */
    c->unpack[0] = 1;
    c->unpack[1] = c->unpack[2] = c->unpack[3] = 0;
    c->unpack[4] = image->swap_bytes;
    c->unpack[5] = image->lsb_first;
    result = list_execute_image(image, image->pixels ? image + 1 : NULL);
    memcpy(c->unpack, unpack, sizeof(unpack));
    return result;
}

static void list_replay_image(const void *arg)
{
    (void)list_execute_saved_image(amiberry_context(CTX), arg);
}

static int32_t list_capture_image(struct list_image image, const void *pixels)
{
    struct AmiberryContext *c = amiberry_context(CTX);
    const uint8_t *src = pixels;
    uint64_t bytes = 0U;
    zzapp_gl_pixel_layout_t layout = { 0 };
    struct list_image *saved;

    if (!list_outside(c))
        return GLU_INVALID_OPERATION;
    if (image.kind == LIST_BUILD_MIPS) {
        if (image.target != GL_TEXTURE_2D)
            return GLU_INVALID_ENUM;
        if (image.width <= 0 || image.height <= 0 || !src)
            return GLU_INVALID_VALUE;
        if (image.type != GL_UNSIGNED_BYTE ||
            (image.format != GL_RGBA && image.format != GL_RGB &&
             image.format != GL_LUMINANCE_ALPHA && image.format != GL_LUMINANCE &&
             image.format != GL_ALPHA))
            return GLU_INVALID_ENUM;
    } else if (image.kind == LIST_UPDATE_IMAGE && image.width > 0 && image.height > 0 && !src) {
        amiberry_error(c, GL_INVALID_VALUE);
        return 0;
    }
    if (src && image.width > 0 && image.height > 0 && image.target == GL_TEXTURE_2D) {
        uint32_t pixel = zzapp_gl_pixel_size(image.format, image.type);

        /* An unknown format or type is rejected before the frontend reads. */
        if (pixel) {
            if (!zzapp_gl_pixel_layout((uint32_t)image.width, (uint32_t)image.height,
                                       pixel, (uint32_t)c->unpack[0], (uint32_t)c->unpack[1],
                                       (uint32_t)c->unpack[2], (uint32_t)c->unpack[3], &layout)) {
                app_lists.failed = 1U;
                return GLU_OUT_OF_MEMORY;
            }
            bytes = (uint64_t)layout.row_bytes * (uint32_t)image.height;
        }
    }
    image.pixels = bytes != 0U;
    image.swap_bytes = c->unpack[4] != 0;
    image.lsb_first = c->unpack[5] != 0;
    saved = list_append(LIST_OUTSIDE, list_replay_image, sizeof(image) + bytes);
    if (saved) {
        uint8_t *dest = (uint8_t *)(saved + 1);

        *saved = image;
        if (bytes) {
            src += layout.offset;
            if (layout.row_bytes == layout.stride)
                memcpy(dest, src, (size_t)bytes);
            else
                for (uint32_t row = 0U; row < (uint32_t)image.height; ++row)
                    memcpy(dest + row * layout.row_bytes,
                           src + (size_t)row * layout.stride, layout.row_bytes);
        }
    }
    if (app_lists.mode == ZZAPP_GL_COMPILE_AND_EXECUTE)
        return saved ? list_execute_saved_image(c, saved) : list_execute_image(&image, pixels);
    return saved ? 0 : GLU_OUT_OF_MEMORY;
}

struct list_array {
    uint32_t offset, type, size;
};

struct list_draw {
    uint32_t mode;
    int32_t count;
    struct list_array arrays[7];
    _Alignas(double) uint8_t data[];
};

static void list_replay_arrays(const void *arg)
{
    const struct list_draw *draw = arg;
    struct AmiberryContext *c = amiberry_context(CTX);
    struct AmiberryArray saved[7];
    GLboolean locked = c->arrays_locked;

    /* With the API guard held, the ordinary draw only sees the archive's
     * sources and cannot reuse an app-side locked-array gather. It emits
     * copied packets; no pointer into the archive leaves this call. */
    memcpy(saved, c->arrays, sizeof(saved));
    c->arrays_locked = GL_FALSE;
    memset(c->arrays, 0, sizeof(c->arrays));
    for (unsigned i = 0U; i < sizeof(draw->arrays) / sizeof(draw->arrays[0]); ++i) {
        const struct list_array *a = &draw->arrays[i];

        if (a->size) {
            c->arrays[i].enabled = GL_TRUE;
            c->arrays[i].pointer = draw->data + a->offset;
            c->arrays[i].size = (GLint)a->size;
            c->arrays[i].type = a->type;
        }
    }
    GLDrawArrays(CTX, draw->mode, 0, draw->count);
    c->arrays_locked = locked;
    memcpy(c->arrays, saved, sizeof(saved));
    if (locked) {
        /* Invalidate a host caller's locked gather; its next normal or
         * other constant attribute may have changed during the draw. */
        if (c->arrays[AMIBERRY_ARRAY_VERTEX].enabled)
            GLEnableClientState(CTX, GL_VERTEX_ARRAY);
        else
            GLDisableClientState(CTX, GL_VERTEX_ARRAY);
    }
}

static void list_capture_arrays(uint32_t mode, int32_t first, int32_t count,
                                int indexed, uint32_t type, const void *indices)
{
    struct AmiberryContext *c = amiberry_context(CTX);
    uint32_t element[7] = { 0U };
    unsigned index_bytes = indexed ? zzapp_gl_list_element_bytes(type) : 0U;
    uint64_t total = 0U;
    struct list_draw *saved;
    uint32_t offset = 0U;

    if (!list_outside(c))
        return;
    if (mode > ZZAPP_GL_LAST_PRIMITIVE ||
        (indexed && type != GL_UNSIGNED_BYTE && type != GL_UNSIGNED_SHORT &&
         type != GL_UNSIGNED_INT)) {
        amiberry_error(c, GL_INVALID_ENUM);
        return;
    }
    if (count < 0 || first < 0 || (indexed && count && !indices)) {
        amiberry_error(c, GL_INVALID_VALUE);
        return;
    }
    if (!c->arrays[AMIBERRY_ARRAY_VERTEX].enabled) {
        amiberry_error(c, GL_INVALID_OPERATION);
        return;
    }
    if (!count || !c->arrays[AMIBERRY_ARRAY_VERTEX].pointer)
        return;
    for (unsigned i = 0U; i < sizeof(element) / sizeof(element[0]); ++i) {
        const struct AmiberryArray *a = &c->arrays[i];
        uint32_t scalar;

        if (!a->enabled || !a->pointer)
            continue;
        scalar = a->type == GL_DOUBLE ? 8U :
                 a->type == MGL_UBYTE_ARGB || a->type == MGL_UBYTE_BGRA ? 1U :
                 zzapp_gl_list_element_bytes(a->type);
        element[i] = (uint32_t)a->size * scalar;
        total += ((uint64_t)(uint32_t)count * element[i] + 7U) & ~UINT64_C(7);
    }
    saved = list_append(LIST_OUTSIDE, list_replay_arrays, sizeof(*saved) + total);
    if (saved) {
        *saved = (struct list_draw){ .mode = mode, .count = count };
        /* Only copy referenced elements. Sparse element indices need not
         * copy holes, interleaved stride padding or unrelated attributes. */
        for (unsigned i = 0U; i < sizeof(element) / sizeof(element[0]); ++i) {
            const struct AmiberryArray *a = &c->arrays[i];
            uint32_t stride = a->stride ? a->stride : element[i];
            const uint8_t *src = a->pointer;
            uint8_t *dest = saved->data + offset;

            if (!element[i])
                continue;
            saved->arrays[i] = (struct list_array){ offset, a->type, (uint32_t)a->size };
            if (!indexed) {
                if (stride == element[i])
                    memcpy(dest, src + (size_t)(uint32_t)first * stride, (size_t)count * stride);
                else
                    for (uint32_t j = 0U; j < (uint32_t)count; ++j)
                        memcpy(dest + j * element[i],
                               src + (size_t)((uint32_t)first + j) * stride, element[i]);
            }
            offset += ((uint32_t)count * element[i] + 7U) & ~7U;
        }
        if (indexed) {
            const uint8_t *in = indices;

            for (uint32_t j = 0U; j < (uint32_t)count; ++j, in += index_bytes) {
                uint32_t index = list_offset(type, in, index_bytes);

                for (unsigned i = 0U; i < sizeof(element) / sizeof(element[0]); ++i) {
                    const struct AmiberryArray *a = &c->arrays[i];
                    uint32_t stride = a->stride ? a->stride : element[i];

                    if (element[i])
                        memcpy(saved->data + saved->arrays[i].offset + j * element[i],
                               (const uint8_t *)a->pointer + (size_t)index * stride, element[i]);
                }
            }
        }
    }
    if (app_lists.mode == ZZAPP_GL_COMPILE_AND_EXECUTE) {
        if (saved)
            list_replay_arrays(saved);
        else if (indexed)
            GLDrawElements(CTX, mode, count, type, indices);
        else
            GLDrawArrays(CTX, mode, first, count);
    }
}

#endif
