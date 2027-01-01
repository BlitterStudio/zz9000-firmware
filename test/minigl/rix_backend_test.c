/* RasterIX backend state gate, texture residency, and double-buffer ownership. */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <math.h>
#include <string.h>

#include "card_pool.h"
#include "rasterix_fence_guard.h"
#include "minigl_rix_backend.h"
#include "rix_texture.h"
extern void (*g_rix_test_log)(const char *fmt, ...);

static unsigned g_disabled_logs;
static unsigned g_diagnostic_snapshots;
static unsigned g_self_test_failures;
static unsigned g_watchdog_logs;
static uint64_t g_now_us;
int smp_cpu_id(void) { return 0; }
uint32_t smp_local_irq_save(void) { return 0U; }
void smp_local_irq_restore(uint32_t state) { (void)state; }
void smp_raw_spin_lock(volatile uint32_t *word) { *word = 1U; }
int smp_raw_spin_try_lock(volatile uint32_t *word)
{
    if (*word)
        return 0;
    *word = 1U;
    return 1;
}
void smp_raw_spin_unlock(volatile uint32_t *word) { *word = 0U; }


static void count_log(const char *fmt, ...)
{
    if (strstr(fmt, "backend disabled:") != NULL)
        ++g_disabled_logs;
    if (strstr(fmt, "diag csr") != NULL)
        ++g_diagnostic_snapshots;
    if (strstr(fmt, "wait watchdog") != NULL)
        ++g_watchdog_logs;
    if (strstr(fmt, "self-test failed") != NULL)
        ++g_self_test_failures;
}

uint64_t minigl_platform_time_us(void)
{
    return g_now_us;
}

#define COMMAND_BYTES MINIGL_RIX_COMMAND_BYTES
#define FIFO_CAPACITY 508U
#define FIFO_PACKET_WORDS (RIX_DRV_FIFO_PACKET_WORDS + 2U)
#define COMMAND_WORDS ((COMMAND_BYTES - MINIGL_RIX_TEXTURE_PAGE_BYTES) / sizeof(uint32_t))
#define TEXTURE_SLOTS 4U
#define GL_NEAREST 0x2600U
#define GL_LINEAR 0x2601U
#define GL_NEAREST_MIPMAP_NEAREST 0x2700U
#define GL_LINEAR_MIPMAP_NEAREST 0x2701U
#define GL_COLOR_BUFFER_BIT 0x00004000U
#define GL_DEPTH_BUFFER_BIT 0x00000100U
#define GL_STENCIL_BUFFER_BIT 0x00000400U
#define TEST_STENCIL_ADDRESS 0x03900000U
#define GL_NEAREST_MIPMAP_LINEAR 0x2702U
#define GL_LINEAR_MIPMAP_LINEAR 0x2703U
#define GL_DECAL 0x2101U
#define GL_REPLACE 0x1e01U
#define GL_MODULATE 0x2100U
#define GL_REPEAT 0x2901U

struct model {
    uint32_t csr[64];
    uint32_t fifo[6];
    uint32_t packet[FIFO_PACKET_WORDS];
    uint8_t command[MINIGL_RIX_COMMAND_BUFFERS][COMMAND_BYTES];
    uint8_t white[2048];
    uint8_t textures[TEXTURE_SLOTS * MINIGL_RIX_TEXTURE_VIRTUAL_BYTES];
    size_t texture_bytes;
    uintptr_t command_address[MINIGL_RIX_COMMAND_BUFFERS];
    uint32_t color_address;
    uint32_t clear_color;
    unsigned csr_reads;
    unsigned fifo_words;
    unsigned packet_count;
    unsigned cleans;
    unsigned invalidates;
    unsigned complete_packets;
    uint32_t fifo_vacancy;
    uint32_t last_tlf;
    unsigned fifo_reads;
    uintptr_t cleaned_address;
    size_t cleaned_bytes;
    uintptr_t invalidated_address;
    size_t invalidated_bytes;
    unsigned texture_pool_grows;
    unsigned dma_packets;
    int dma_fail;
    MiniGLRixBackend *yield_backend;
    unsigned yield_calls;
    int dma_launch_error;
    int dma_launch_state;
    unsigned dma_pending_grants;
    int dma_complete_state;
    int dma_abort_state;
    unsigned fence_after_yields;
    unsigned idle_after_yields;
    unsigned rendering_yields;
    unsigned fence_after_rendering_yields;
    unsigned fence_signal_yield;
    unsigned idle_after_fence_yields;
    int fence_signaled;
    int fail_feed_on_yield;
    int fail_memfetch_commit;
    unsigned fail_memfetch_after_packet;
    /* Once this many packets have been committed the FIFO reports no
     * vacancy until the test restores it: a list stalls between envelopes. */
    unsigned stall_after_packet;
    /* Ring entries (bit per index) whose fences land at each yield. */
    unsigned land_mask;
    unsigned command_count;
    /* Parser state carried across packets and envelopes: a DDR list chunk
     * may end inside a command. */
    uint32_t parse_skip;
    uint32_t parse_reg;       /* register number + 1 awaiting its value */
    unsigned triangles_parsed;
    uintptr_t published_address;
    uint32_t published_sequence;
    unsigned retired_publications;
    unsigned publish_count;
    unsigned guard_sleeps;
    uint32_t quarantined_mask;
};

static uint16_t rgba_to_rgb565(uint32_t rgba)
{
    return (uint16_t)(((rgba >> 27U) << 11U) |
                      ((rgba >> 18U & 63U) << 5U) |
                      (rgba >> 11U & 31U));
}

static void render_word(struct model *model, uint32_t word)
{
    if (model->parse_skip != 0U) {
        --model->parse_skip;
        return;
    }
    if (model->parse_reg != 0U) {
        if (model->parse_reg - 1U == RIX_REG_COLOR_BUFFER_ADDR)
            model->color_address = word;
        else if (model->parse_reg - 1U == RIX_REG_CLEAR_COLOR)
            model->clear_color = word;
        model->parse_reg = 0U;
        return;
    }
    switch (word >> 28U) {
    case 1U:
        model->parse_reg = (word & 0xffU) + 1U;
        break;
    case 2U:
        if ((word & (RIX_FRAMEBUFFER_MEMSET | RIX_FRAMEBUFFER_COLOR)) ==
            (RIX_FRAMEBUFFER_MEMSET | RIX_FRAMEBUFFER_COLOR) &&
            model->complete_packets != 0U) {
            size_t index;

            for (index = 0U; index < model->command_count; ++index)
                if (model->color_address ==
                    model->command_address[index] + COMMAND_BYTES -
                    MINIGL_RIX_TEXTURE_PAGE_BYTES)
                    *(uint16_t *)(void *)(model->command[index] +
                        COMMAND_BYTES - MINIGL_RIX_TEXTURE_PAGE_BYTES) =
                        rgba_to_rgb565(model->clear_color);
        }
        break;
    case 3U:
        model->parse_skip = (word & 0x3ffU) / sizeof(uint32_t);
        ++model->triangles_parsed;
        break;
    case 4U:
        model->parse_skip = 64U;
        break;
    case 5U:
        model->parse_skip = word & 0x7ffffU;
        break;
    default:
        break;
    }
}

static void render_commands(struct model *model, const uint32_t *commands,
                            size_t command_count)
{
    size_t word;

    for (word = 0U; word < command_count; ++word)
        render_word(model, commands[word]);
}

static uint32_t fifo_read(void *context, uint32_t offset)
{
    struct model *model = context;

    ++model->fifo_reads;
    if (offset == RIX_DRV_FIFO_TDFV)
        return model->fifo_vacancy;
    return model->fifo[offset / sizeof(uint32_t)];
}

static void fifo_write(void *context, uint32_t offset, uint32_t value)
{
    struct model *model = context;

    if (offset != RIX_DRV_FIFO_TDFD)
        model->fifo[offset / sizeof(uint32_t)] = value;
    if (offset == RIX_DRV_FIFO_TDFR) {
        assert(value == RIX_DRV_FIFO_RESET_KEY);
        model->fifo_words = 0U;
        model->fifo_vacancy = FIFO_CAPACITY;
    } else if (offset == RIX_DRV_FIFO_TDFD) {
        assert(model->fifo_vacancy != 0U);
        assert(model->fifo_words < FIFO_PACKET_WORDS);
        model->packet[model->fifo_words++] = value;
        --model->fifo_vacancy;
    } else if (offset == RIX_DRV_FIFO_TLF) {
        model->last_tlf = value;
        assert(model->fifo_words >= 2U);
        if ((model->packet[0] & 0xf0000000U) == RIX_DRV_MEMFETCH_ENVELOPE) {
            const uint32_t *commands = NULL;
            uint32_t bytes = model->packet[0] & 0x0fffffffU;
            uintptr_t address = model->packet[1];
            size_t index;

            assert(value == 2U * sizeof(uint32_t));
            assert(model->fifo_words == 2U);
            assert((bytes & (RIX_DRV_MEMFETCH_ALIGN_BYTES - 1U)) == 0U);
            for (index = 0U; index < model->command_count; ++index)
                if (address >= model->command_address[index] &&
                    address + bytes <= model->command_address[index] +
                                       COMMAND_BYTES)
                    commands = (const uint32_t *)(void *)(
                        model->command[index] +
                        (address - model->command_address[index]));
            assert(commands != NULL);
            render_commands(model, commands, bytes / sizeof(uint32_t));
        } else {
            assert(value == model->fifo_words * sizeof(uint32_t));
            assert(model->packet[0] == (0x90000000U |
                                        (model->fifo_words - 2U) *
                                        sizeof(uint32_t)));
            assert(model->packet[1] == 0U);
            render_commands(model, model->packet + 2U,
                            model->fifo_words - 2U);
            /* An inline packet always ends on a command boundary. */
            assert(model->parse_skip == 0U && model->parse_reg == 0U);
        }
        ++model->packet_count;
        if (model->fail_memfetch_commit != 0 ||
            (model->fail_memfetch_after_packet != 0U &&
             model->packet_count >= model->fail_memfetch_after_packet))
            model->fifo[RIX_DRV_FIFO_ISR / sizeof(uint32_t)] = RIX_DRV_FIFO_ISR_ERRORS;
        model->fifo_words = 0U;
        model->fifo_vacancy = model->stall_after_packet != 0U &&
                              model->packet_count >= model->stall_after_packet ?
                              0U : FIFO_CAPACITY;
    }
}
static uint32_t csr_read(void *context, uint32_t offset)
{
    struct model *model = context;

    ++model->csr_reads;
    return model->csr[offset / sizeof(uint32_t)];
}

static void csr_write(void *context, uint32_t offset, uint32_t value)
{
    struct model *model = context;

    model->csr[offset / sizeof(uint32_t)] = value;
}


static void cache_clean(void *context, uintptr_t address, size_t bytes)
{
    struct model *model = context;

    ++model->cleans;
    model->cleaned_address = address;
    model->cleaned_bytes = bytes;
}
static void cache_invalidate(void *context, uintptr_t address, size_t bytes)
{
    struct model *model = context;

    ++model->invalidates;
    model->invalidated_address = address;
    model->invalidated_bytes = bytes;
}

static int grow_texture_pool(void *context, size_t minimum_bytes,
                             uint8_t **memory, uintptr_t *address,
                             size_t *bytes)
{
    struct model *model = context;
    size_t capacity = 2U * MINIGL_RIX_TEXTURE_VIRTUAL_BYTES;

    if (minimum_bytes > capacity)
        return 0;
    ++model->texture_pool_grows;
    *memory = model->textures;
    *address = 0x03000000U;
    *bytes = capacity;
    return 1;
}



static void publish_fence(void *context, uintptr_t address, uint32_t sequence)
{
    struct model *model = context;

    model->published_address = address;
    model->published_sequence = sequence;
    if (address == 0U && sequence == 0U)
        ++model->retired_publications;
    else
        ++model->publish_count;
}
static int guard_snapshot(void *context, uint32_t *address, uint32_t *sequence)
{
    struct model *model = context;

    *address = (uint32_t)model->published_address;
    *sequence = model->published_sequence;
    return *address != 0U;
}

static uint16_t guard_read(void *context, uint32_t address)
{
    (void)context;
    (void)address;
    return 0U;
}

static int guard_idle(void *context)
{
    (void)context;
    return 1;
}

static uint32_t guard_clock(void *context)
{
    (void)context;
    return 0U;
}

static void guard_sleep(void *context, uint32_t milliseconds)
{
    struct model *model = context;

    (void)milliseconds;
    ++model->guard_sleeps;
}

static const rasterix_fence_guard_hooks_t guard_hooks = {
    .snapshot = guard_snapshot,
    .read_fence = guard_read,
    .engine_idle = guard_idle,
    .clock_ms = guard_clock,
    .sleep_ms = guard_sleep
};

static uint32_t owner_for_address(void *context, uintptr_t address)
{
    struct model *model = context;

    if (address >= model->command_address[0] &&
        address < model->command_address[MINIGL_RIX_COMMAND_BUFFERS - 1U] +
                  COMMAND_BYTES)
        return 1U;
    if (address == 0x03000000U)
        return 2U;
    if (address == TEST_STENCIL_ADDRESS)
        return 4U;
    return address == 0x03100000U ? 3U : 0U;
}

static void quarantine_owner(void *context, uint32_t owner)
{
    ((struct model *)context)->quarantined_mask |= 1U << (owner - 1U);
}


static MiniGLRixPlatform platform(struct model *model)
{
    MiniGLRixPlatform value;
    if (model->command_count == 0U)
        model->command_count = 2U;

    memset(&value, 0, sizeof(value));
    value.context = model;
    value.csr_read = csr_read;
    value.csr_write = csr_write;
    value.fifo_read = fifo_read;
    value.fifo_write = fifo_write;
    for (unsigned index = 0U; index < MINIGL_RIX_COMMAND_BUFFERS; ++index) {
        value.command_buffer[index] = model->command[index];
        model->command_address[index] = 0x01000000U + index * COMMAND_BYTES;
        value.command_address[index] = model->command_address[index];
    }
    value.command_capacity = COMMAND_BYTES;
    value.white_texture = model->white;
    value.white_texture_address = 0x02000000U;
    value.texture_memory = model->textures;
    value.texture_address = 0x03000000U;
    value.texture_bytes = model->texture_bytes;
    value.cache_clean = cache_clean;
    value.cache_invalidate = cache_invalidate;
    value.white_texture_bytes = sizeof(model->white);
    value.publish_fence = publish_fence;
    value.owner_for_address = owner_for_address;
    value.quarantine_owner = quarantine_owner;
    return value;
}

/* PL330 stand-in: the payload reaches TDFD exactly as single stores would. */
static int dma_stream(void *context, uintptr_t source, uint32_t words,
                      uint32_t burst_words)
{
    struct model *model = context;
    const uint32_t *payload = NULL;
    size_t index;

    assert(burst_words == 16U && words >= 16U);
    ++model->dma_packets;
    if (model->dma_fail)
        return 0;
    for (index = 0U; index < model->command_count; ++index)
        if (source >= model->command_address[index] &&
            source < model->command_address[index] + COMMAND_BYTES)
            payload = (const uint32_t *)(void *)(model->command[index] +
                (source - model->command_address[index]));
    assert(payload != NULL);
    for (index = 0U; index < words; ++index)
        fifo_write(model, RIX_DRV_FIFO_TDFD, payload[index]);
    return 1;
}

/* The async launcher used for overlapped packets: same delivery, retired
 * before the next packet. */
static int dma_start_async(void *context, uintptr_t source, uint32_t words,
                           uint32_t burst_words)
{
    return dma_stream(context, source, words, burst_words);
}

static int dma_retire(void *context)
{
    (void)context;
    return 1;
}

static int dma_ready(void *context)
{
    (void)context;
    return 1;
}

static int dma_start_nonblocking(void *context, uintptr_t source, uint32_t words,
                                 uint32_t burst_words)
{
    struct model *model = context;

    (void)source;
    assert(words >= 16U && burst_words == 16U);
    return model->dma_launch_error ? RIX_DRV_DMA_ERROR : RIX_DRV_DMA_COMPLETE;
}

static int dma_state(void *context)
{
    struct model *model = context;

    return model->dma_launch_error;
}

static int dma_abort_state(void *context)
{
    struct model *model = context;

    return model->dma_fail;
}

static int dma_start_state(void *context, uintptr_t source, uint32_t words,
                           uint32_t burst_words)
{
    struct model *model = context;

    (void)source;
    assert(words >= 16U && burst_words == 16U);
    return model->dma_launch_error;
}

/* The eight-buffer async fake can hold every hardware completion boundary
 * independently: launch handshake, DMA retirement, fence, and renderer idle. */
static int dma_start_delayed(void *context, uintptr_t source, uint32_t words,
                             uint32_t burst_words)
{
    struct model *model = context;

    if (model->dma_pending_grants != 0U) {
        --model->dma_pending_grants;
        return RIX_DRV_DMA_PENDING;
    }
    if (model->dma_launch_state != RIX_DRV_DMA_COMPLETE)
        return model->dma_launch_state;
    return dma_stream(context, source, words, burst_words) ?
           RIX_DRV_DMA_COMPLETE : RIX_DRV_DMA_ERROR;
}

static int dma_complete_delayed(void *context)
{
    return ((struct model *)context)->dma_complete_state;
}

static int dma_abort_delayed(void *context)
{
    return ((struct model *)context)->dma_abort_state;
}

static void yield_delayed_completion(void *context)
{
    struct model *model = context;
    MiniGLRixBackend *backend = model->yield_backend;
    unsigned index;
    int rendering = 0;

    assert(backend != NULL);
    ++model->yield_calls;
    if (model->fail_feed_on_yield)
        model->dma_launch_state = RIX_DRV_DMA_ERROR;
    for (index = 0U; index < backend->command_buffer_count; ++index)
        if (backend->ring_state[index] == MINIGL_RIX_RING_RENDERING)
            rendering = 1;
    if (rendering)
        ++model->rendering_yields;
    if ((model->fence_after_yields != 0U &&
         model->yield_calls >= model->fence_after_yields) ||
        (model->fence_after_rendering_yields != 0U &&
         model->rendering_yields >= model->fence_after_rendering_yields)) {
        for (index = 0U; index < backend->command_buffer_count; ++index)
            if (backend->ring_state[index] == MINIGL_RIX_RING_RENDERING)
                *(uint16_t *)(void *)(model->command[index] + COMMAND_BYTES -
                                       MINIGL_RIX_TEXTURE_PAGE_BYTES) =
                    (uint16_t)backend->pending_fence[index];
        if (rendering && !model->fence_signaled) {
            model->fence_signaled = 1;
            model->fence_signal_yield = model->rendering_yields;
        }
    }
    if ((model->idle_after_yields != 0U &&
         model->yield_calls >= model->idle_after_yields) ||
        (model->idle_after_fence_yields != 0U && model->fence_signaled &&
         model->rendering_yields >= model->fence_signal_yield +
                                    model->idle_after_fence_yields))
        model->csr[RIX_DRV_CSR_STATUS / 4U] = RIX_DRV_STATUS_IDLE;
}

static void yield_watchdog(void *context)
{
    (void)context;
    g_now_us += 1000000U;
}

static void yield_deadline_completion(void *context)
{
    struct model *model = context;
    MiniGLRixBackend *backend = model->yield_backend;
    unsigned index;

    g_now_us += 1000000U;
    if (g_now_us != 3000000U)
        return;
    for (index = 0U; index < backend->command_buffer_count; ++index)
        if (backend->ring_state[index] == MINIGL_RIX_RING_RENDERING)
            *(uint16_t *)(void *)(model->command[index] + COMMAND_BYTES -
                                   MINIGL_RIX_TEXTURE_PAGE_BYTES) =
                (uint16_t)backend->pending_fence[index];
    model->csr[RIX_DRV_CSR_STATUS / 4U] = RIX_DRV_STATUS_IDLE;
}

static ZZ9KMiniGLPacketSetState state16(void)
{
    ZZ9KMiniGLPacketSetState state;

    memset(&state, 0, sizeof(state));
    state.depth_bits = 16U;
    state.depth_func = ZZ9K_MGL_WIRE_LESS;
    state.alpha_func = ZZ9K_MGL_WIRE_ALWAYS;
    state.blend_src = ZZ9K_MGL_WIRE_ONE;
    state.blend_dst = ZZ9K_MGL_WIRE_ZERO;
    state.blend_equation = ZZ9K_MGL_WIRE_FUNC_ADD;
    state.color_mask = 0xfU;
    state.polygon_mode = 0x1b02U;
    state.tex_env_mode[0] = 0x2100U;
    return state;
}

static MiniGLRixVertex vertex(float x, float y, uint32_t color)
{
    MiniGLRixVertex value = { x, y, 0.5f, 1.0f, color,
                              0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, 0U, 0.0f };
    return value;
}

static void init_backend(MiniGLRixBackend *backend, struct model *model,
                         size_t pages)
{
    MiniGLRixPlatform io;

    memset(model, 0, sizeof(*model));
    model->command_count = 2U;
    model->texture_bytes = pages * MINIGL_RIX_TEXTURE_PAGE_BYTES;
    model->complete_packets = 1U;
    model->fifo_vacancy = FIFO_CAPACITY;
    model->csr[RIX_DRV_CSR_IDENTITY / 4U] = RIX_DRV_IDENTITY_VALUE;
    model->csr[RIX_DRV_CSR_VERSION / 4U] = RIX_DRV_VERSION_VALUE;
    model->csr[RIX_DRV_CSR_STATUS / 4U] = RIX_DRV_STATUS_IDLE;
    io = platform(model);
    minigl_rix_backend_init(backend, &io);
    assert(minigl_rix_backend_available(backend));
}

static void yield_feed_and_retire(void *context)
{
    struct model *model = context;
    MiniGLRixBackend *backend = model->yield_backend;
    unsigned index;

    assert(backend != NULL);
    ++model->yield_calls;
    while (minigl_rix_backend_feed_pending(backend))
        assert(minigl_rix_backend_try_feed(backend, RIX_DRV_FEED_SOURCE_PARKED) !=
               RIX_DRV_FEED_ERROR);
    for (index = 0U; index < backend->command_buffer_count; ++index)
        if (backend->ring_state[index] == MINIGL_RIX_RING_RENDERING)
            *(uint16_t *)(void *)(model->command[index] + COMMAND_BYTES -
                                   MINIGL_RIX_TEXTURE_PAGE_BYTES) =
                (uint16_t)backend->pending_fence[index];
}

static int has_texture(const MiniGLRixBackend *backend, uint32_t id)
{
    size_t index;

    for (index = 0U; index < MINIGL_RIX_MAX_TEXTURES; ++index)
        if (backend->textures[index].valid && !backend->textures[index].deleted &&
            backend->textures[index].id == id)
            return 1;
    return 0;
}

static int submit_texture(MiniGLRixBackend *backend, uint32_t id)
{
    ZZ9KMiniGLPacketSetState state = state16();
    MiniGLRixVertex a = vertex(10.0f, 10.0f, 0xff0000ffU);
    MiniGLRixVertex b = vertex(60.0f, 10.0f, 0x00ff00ffU);
    MiniGLRixVertex c = vertex(10.0f, 60.0f, 0x0000ffffU);

    state.enabled_flags = ZZ9K_MGL_STATE_TEXTURE_2D_0;
    state.tex_env_mode[0] = 0x1e01U;
    minigl_rix_backend_bind_texture(backend, 0U, id);
    minigl_rix_backend_set_state(backend, &state);
    return minigl_rix_backend_begin_draw(backend, 64U, 64U, 0x03000000U, 0x03100000U) &&
           minigl_rix_backend_add_triangle(backend, &a, &b, &c) &&
           minigl_rix_backend_end_draw(backend, 0x03000000U, 0x03100000U);
}

static void test_mip_layout_and_filtering(void)
{
    static const uint32_t expected[] = {
        0x00000U, 0x10000U, 0x14000U, 0x15000U, 0x15400U,
        0x15500U, 0x15540U, 0x15550U, 0x15554U
    };
    MiniGLRixBackend backend;
    static struct model model;
    static uint32_t source[256U * 256U];
    size_t level;
    size_t word;
    int stream = 0;

    init_backend(&backend, &model, MINIGL_RIX_TEXTURE_PAGES);
    for (level = 0U; level < sizeof(expected) / sizeof(expected[0]); ++level)
        assert(rix_texture_mip_offset(8U, 8U, (uint8_t)level) == expected[level]);
    source[0] = 0xff0000ffU;
    assert(minigl_rix_backend_upload_texture(&backend, 7U, 0U, source, 256U, 256U,
                                              ZZ9K_MGL_TEX_INTERNAL_RGB));
    minigl_rix_backend_tex_params(&backend, 7U, GL_LINEAR_MIPMAP_LINEAR, GL_LINEAR,
                                  0x2901U, 0x2901U);
    assert(!submit_texture(&backend, 7U));
    for (level = 1U; level < sizeof(expected) / sizeof(expected[0]); ++level) {
        uint16_t size = (uint16_t)(256U >> level);
        source[0] = (uint32_t)(0x10U + level) << 24U | 0x000000ffU;
        assert(minigl_rix_backend_upload_texture(&backend, 7U, (uint16_t)level,
                                                  source, size, size,
                                                  ZZ9K_MGL_TEX_INTERNAL_RGB));
        assert(model.textures[expected[level] * 2U] == 0U);
    }
    assert(model.textures[0] == 0U && model.textures[1] == 0xf8U);
    assert(!submit_texture(&backend, 7U));
    minigl_rix_backend_tex_params(&backend, 7U, GL_LINEAR_MIPMAP_NEAREST, GL_LINEAR,
                                  0x2901U, 0x2901U);
    assert(submit_texture(&backend, 7U));
    assert(minigl_rix_backend_drain(&backend));
    for (word = 0U; word < COMMAND_WORDS; ++word) {
        uint32_t *command = (uint32_t *)model.command[backend.current_buffer];

        if (command[word] == (RIX_OP_TEXTURE_STREAM | backend.textures[0].page_count))
            stream = 1;
        if (command[word] == (RIX_OP_RENDER_CONFIG | RIX_REG_TMU0_TEXTURE))
            assert(command[word + 1U] == 0x00002c88U);
    }
    assert(stream);
}

static void test_downscale_and_residency_lifetime(void)
{
    MiniGLRixBackend backend;
    static struct model model;
    static uint32_t source[300U * 100U];

    init_backend(&backend, &model, 64U);
    source[0] = 0xff8040ffU;
    assert(minigl_rix_backend_upload_texture(&backend, 1U, 0U, source, 300U, 100U,
                                              ZZ9K_MGL_TEX_INTERNAL_RGB));
    assert(backend.textures[0].width == 256U && backend.textures[0].height == 128U);
    minigl_rix_backend_tex_params(&backend, 1U, GL_NEAREST, GL_NEAREST,
                                  0x2901U, 0x2901U);
    assert(submit_texture(&backend, 1U));
    assert(backend.textures[0].pin_count == 1U);
    assert(minigl_rix_backend_upload_texture(&backend, 2U, 0U, source, 3U, 5U,
                                              ZZ9K_MGL_TEX_INTERNAL_RGB));
    minigl_rix_backend_tex_params(&backend, 2U, GL_NEAREST, GL_NEAREST,
                                  0x2901U, 0x2901U);
    minigl_rix_backend_bind_texture(&backend, 0U, 2U);
    assert(submit_texture(&backend, 2U));
    assert(minigl_rix_backend_drain(&backend));
    minigl_rix_backend_delete_texture(&backend, 1U);
    assert(!has_texture(&backend, 1U) && has_texture(&backend, 2U));
}

static const MiniGLRixTexture *find_texture(const MiniGLRixBackend *backend, uint32_t id)
{
    size_t index;

    for (index = 0U; index < MINIGL_RIX_MAX_TEXTURES; ++index)
        if (backend->textures[index].valid && backend->textures[index].id == id)
            return &backend->textures[index];
    return NULL;
}

static uint16_t stored_texel(const MiniGLRixBackend *backend, const MiniGLRixTexture *texture,
                             uint32_t index)
{
    const uint8_t *texel = backend->platform.texture_memory +
        (size_t)texture->first_page * MINIGL_RIX_TEXTURE_PAGE_BYTES + index * 2U;

    return (uint16_t)(texel[0] | (texel[1] << 8U));
}

static uint16_t rgb565(uint32_t rgba)
{
    return (uint16_t)(((rgba >> 27U) << 11U) | (((rgba >> 18U) & 0x3fU) << 5U) |
                      ((rgba >> 11U) & 0x1fU));
}

/* Images RasterIX cannot store at their own size must stay legible: an
 * odd-sized one keeps every source row, and one shrunk past 256 texels keeps
 * its one-texel strokes as grey instead of dropping them.  A power-of-two
 * image above 256 is not shrunk: it is drawn from tiles. */
static void test_texture_resampling_keeps_detail(void)
{
    static const uint32_t rows[5] = {
        0xff0000ffU, 0x00ff00ffU, 0x0000ffffU, 0xffff00ffU, 0x00ffffffU
    };
    MiniGLRixBackend backend;
    static struct model model;
    static uint32_t source[768U * 2U];
    const MiniGLRixTexture *texture;
    uint32_t r, x, y;

    init_backend(&backend, &model, MINIGL_RIX_TEXTURE_PAGES);
    for (y = 0U; y < 5U; ++y)
        for (x = 0U; x < 3U; ++x)
            source[y * 3U + x] = rows[y];
    assert(minigl_rix_backend_upload_texture(&backend, 1U, 0U, source, 3U, 5U,
                                              ZZ9K_MGL_TEX_INTERNAL_RGB));
    texture = find_texture(&backend, 1U);
    assert(texture != NULL && texture->height >= 5U);
    for (r = 0U; r < 5U; ++r) {
        int found = 0;

        for (y = 0U; y < texture->height; ++y)
            found |= stored_texel(&backend, texture, y * texture->width) == rgb565(rows[r]);
        assert(found);
    }

    for (x = 0U; x < 768U; ++x)
        source[x] = source[768U + x] = (x & 1U) != 0U ? 0xffffffffU : 0x000000ffU;
    assert(minigl_rix_backend_upload_texture(&backend, 2U, 0U, source, 768U, 2U,
                                              ZZ9K_MGL_TEX_INTERNAL_RGB));
    texture = find_texture(&backend, 2U);
    assert(texture != NULL && texture->width == 256U && !texture->tiled);
    for (x = 0U; x < 256U; ++x)
        assert(stored_texel(&backend, texture, x) != rgb565(0x000000ffU) &&
               stored_texel(&backend, texture, x) != rgb565(0xffffffffU));

    assert(minigl_rix_backend_upload_texture(&backend, 3U, 0U, source, 512U, 2U,
                                              ZZ9K_MGL_TEX_INTERNAL_RGB));
    texture = find_texture(&backend, 3U);
    assert(texture != NULL && texture->tiled && texture->width == 512U &&
           texture->page_count == 1U);
}

/* A mipmapped image whose size was rounded up becomes complete when the app
 * finishes its own (shorter) chain at 1x1. */
static void test_rounded_up_mip_chain_completes(void)
{
    MiniGLRixBackend backend;
    static struct model model;
    static uint32_t source[24U * 24U];
    uint16_t size;
    uint16_t level = 0U;

    init_backend(&backend, &model, MINIGL_RIX_TEXTURE_PAGES);
    for (size = 24U; ; size = (uint16_t)(size / 2U), ++level) {
        assert(minigl_rix_backend_upload_texture(&backend, 3U, level, source, size, size,
                                                  ZZ9K_MGL_TEX_INTERNAL_RGB));
        if (size == 1U)
            break;
    }
    minigl_rix_backend_tex_params(&backend, 3U, GL_LINEAR_MIPMAP_NEAREST, GL_LINEAR,
                                  0x2901U, 0x2901U);
    minigl_rix_backend_bind_texture(&backend, 0U, 3U);
    assert(submit_texture(&backend, 3U));
}

static void test_texture_pool_growth(void)
{
    MiniGLRixBackend backend;
    static struct model model;
    static uint32_t source[256U * 256U];

    init_backend(&backend, &model, MINIGL_RIX_TEXTURE_PAGES);
    backend.platform.grow_texture_pool = grow_texture_pool;
    assert(minigl_rix_backend_upload_texture(&backend, 1U, 0U, source, 256U,
                                              256U, ZZ9K_MGL_TEX_INTERNAL_RGB));
    assert(minigl_rix_backend_upload_texture(&backend, 2U, 0U, source, 256U,
                                              256U, ZZ9K_MGL_TEX_INTERNAL_RGB));
    assert(model.texture_pool_grows == 1U);
    assert(backend.platform.texture_bytes ==
           2U * MINIGL_RIX_TEXTURE_VIRTUAL_BYTES);
    assert(has_texture(&backend, 1U) && has_texture(&backend, 2U));
}

/* A sub-image of an RGBA5551 texture that a queued draw samples goes to a
 * copy of its pages: the copy is RGBA5551 too, and both texels in it are. */
static void test_rgba5551_copy_on_pinned_update(void)
{
    MiniGLRixBackend backend;
    static struct model model;
    static uint32_t source[16U * 16U];
    const MiniGLRixTexture *copy = NULL;
    size_t index;

    init_backend(&backend, &model, 64U);
    source[0] = 0x1309c8ffU;
    source[1] = 0x1309c87fU;
    assert(minigl_rix_backend_upload_texture(&backend, 1U, 0U, source, 16U, 16U,
                                              MINIGL_RIX_TEXTURE_RGB5_A1));
    minigl_rix_backend_tex_params(&backend, 1U, GL_NEAREST, GL_NEAREST,
                                  0x2901U, 0x2901U);
    assert(submit_texture(&backend, 1U));
    source[1] = 0xf80080ffU;
    assert(minigl_rix_backend_subimage_texture(&backend, 1U, 0U, 1U, 0U, 1U, 1U,
                                               source, 16U, 16U));
    for (index = 0U; index < MINIGL_RIX_MAX_TEXTURES; ++index)
        if (backend.textures[index].valid && !backend.textures[index].deleted &&
            backend.textures[index].id == 1U)
            copy = &backend.textures[index];
    assert(copy != NULL && copy != &backend.textures[0] &&
           copy->format == RIX_TEXTURE_RGBA5551);
    /* R 2, G 1, B 25, A 1; then R 31, G 0, B 16, A 1. */
    assert(stored_texel(&backend, copy, 0U) == ((2U << 11) | (1U << 6) | (25U << 1) | 1U));
    assert(stored_texel(&backend, copy, 1U) == ((31U << 11) | (16U << 1) | 1U));
    assert(minigl_rix_backend_drain(&backend));
}

static void test_lru_eviction_and_subimage_reupload(void)
{
    MiniGLRixBackend backend;
    static struct model model;
    static uint32_t source[16U * 16U];
    init_backend(&backend, &model, 2U);
    source[0] = 0xff0000ffU;
    assert(minigl_rix_backend_upload_texture(&backend, 1U, 0U, source, 16U, 16U,
                                              ZZ9K_MGL_TEX_INTERNAL_RGB));
    minigl_rix_backend_tex_params(&backend, 1U, GL_NEAREST, GL_NEAREST,
                                  0x2901U, 0x2901U);
    assert(submit_texture(&backend, 1U));
    assert(minigl_rix_backend_drain(&backend));
    assert(minigl_rix_backend_upload_texture(&backend, 2U, 0U, source, 16U, 16U,
                                              ZZ9K_MGL_TEX_INTERNAL_RGB));
    minigl_rix_backend_tex_params(&backend, 2U, GL_NEAREST, GL_NEAREST,
                                  0x2901U, 0x2901U);
    assert(submit_texture(&backend, 2U));
    source[0] = 0x00ff00ffU;
    assert(minigl_rix_backend_upload_texture(&backend, 2U, 0U, source, 16U, 16U,
                                              ZZ9K_MGL_TEX_INTERNAL_RGB));
    assert(backend.textures[1].pin_count == 0U);
    assert(model.textures[(size_t)backend.textures[1].first_page *
                          MINIGL_RIX_TEXTURE_PAGE_BYTES] == 0xe0U);
    assert(minigl_rix_backend_upload_texture(&backend, 3U, 0U, source, 16U, 16U,
                                              ZZ9K_MGL_TEX_INTERNAL_RGB));
    assert(!has_texture(&backend, 1U) && has_texture(&backend, 2U) &&
           has_texture(&backend, 3U));
}

static void test_subimage_writes_only_rectangle_and_copy_on_writes(void)
{
    MiniGLRixBackend backend;
    static struct model model;
    static uint32_t source[16U * 16U];
    MiniGLRixTexture *updated;
    uint16_t old_page;
    uint32_t y;

    init_backend(&backend, &model, 4U);
    for (y = 0U; y < 16U * 16U; ++y)
        source[y] = 0xff0000ffU;
    assert(minigl_rix_backend_upload_texture(&backend, 9U, 0U, source, 16U, 16U,
                                              ZZ9K_MGL_TEX_INTERNAL_RGB));
    minigl_rix_backend_tex_params(&backend, 9U, GL_NEAREST, GL_NEAREST,
                                  0x2901U, 0x2901U);
    assert(submit_texture(&backend, 9U));
    assert(backend.textures[0].pin_count == 1U);
    old_page = backend.textures[0].first_page;
    source[3U * 16U + 2U] = 0x00ff00ffU;
    source[3U * 16U + 3U] = 0x00ff00ffU;
    source[4U * 16U + 2U] = 0x00ff00ffU;
    source[4U * 16U + 3U] = 0x00ff00ffU;
    assert(minigl_rix_backend_subimage_texture(&backend, 9U, 0U, 2U, 3U, 2U, 2U,
                                                source, 16U, 16U));
    assert(backend.textures[0].deleted);
    assert(backend.textures[0].first_page == old_page);
    updated = &backend.textures[1];
    assert(updated->valid && !updated->deleted && updated->first_page != old_page);
    assert(model.textures[(size_t)updated->first_page * MINIGL_RIX_TEXTURE_PAGE_BYTES] ==
           0U);
    assert(model.textures[(size_t)updated->first_page * MINIGL_RIX_TEXTURE_PAGE_BYTES +
                          (3U * 16U + 2U) * 2U] == 0xe0U);
    assert(minigl_rix_backend_drain(&backend));
    assert(!backend.textures[0].valid);
}

static void test_reupload_copy_on_writes(void)
{
    MiniGLRixBackend backend;
    static struct model model;
    static uint32_t source[16U * 16U];
    uint16_t old_page;
    size_t slot;

    memset(source, 0xff, sizeof(source));
    init_backend(&backend, &model, 4U);
    assert(minigl_rix_backend_upload_texture(&backend, 11U, 0U, source, 16U, 16U,
                                              ZZ9K_MGL_TEX_INTERNAL_RGB));
    minigl_rix_backend_tex_params(&backend, 11U, GL_NEAREST, GL_NEAREST,
                                  GL_REPEAT, GL_REPEAT);
    assert(submit_texture(&backend, 11U));
    assert(backend.textures[0].pin_count == 1U);
    old_page = backend.textures[0].first_page;
    source[0] = 0x00ff00ffU;
    assert(minigl_rix_backend_upload_texture(&backend, 11U, 0U, source, 16U, 16U,
                                              ZZ9K_MGL_TEX_INTERNAL_RGB));
    assert(backend.textures[0].deleted && backend.textures[0].pin_count == 1U);
    for (slot = 0U; slot < MINIGL_RIX_MAX_TEXTURES; ++slot)
        if (backend.textures[slot].valid && !backend.textures[slot].deleted &&
            backend.textures[slot].id == 11U)
            break;
    assert(slot < MINIGL_RIX_MAX_TEXTURES);
    assert(backend.textures[slot].first_page != old_page);
    assert(stored_texel(&backend, &backend.textures[slot], 0U) == 0x07e0U);
    assert(minigl_rix_backend_drain(&backend));
    assert(!backend.textures[0].valid);
}

static void upload_16(MiniGLRixBackend *backend, uint32_t id)
{
    static uint32_t source[16U * 16U];

    assert(minigl_rix_backend_upload_texture(backend, id, 0U, source, 16U, 16U,
                                              ZZ9K_MGL_TEX_INTERNAL_RGB));
}

/* backend_texture starts from a per-id slot hint.  A hint is only a guess:
 * ids sharing one, a slot another id now holds, a slot a pinned reupload
 * moved, an evicted texture, a second backend and a reinitialized one must
 * all resolve by what the slot holds. */
static void test_texture_lookup_hints_stay_exact(void)
{
    MiniGLRixBackend backend;
    MiniGLRixBackend other;
    static struct model model;
    static struct model other_model;
    const uint32_t alias = 1U + MINIGL_RIX_TEXTURE_HINTS;
    const MiniGLRixRecordedOp *op;
    unsigned round;

    init_backend(&backend, &model, 64U);
    /* A zeroed hint reads slot 0, whose empty entry also holds id 0. */
    assert(!minigl_rix_backend_texture_resident(&backend, 0U));
    upload_16(&backend, 1U);
    upload_16(&backend, alias);
    for (round = 0U; round < 3U; ++round) {
        assert(minigl_rix_backend_texture_resident(&backend, 1U));
        assert(minigl_rix_backend_texture_resident(&backend, alias));
    }
    assert(!minigl_rix_backend_texture_resident(&backend, alias + MINIGL_RIX_TEXTURE_HINTS));
    assert(minigl_rix_backend_texture_resident(&backend, alias));
    assert(minigl_rix_backend_texture_resident(&backend, 1U));
    assert(backend.texture_hint[1U] == 0U);
    minigl_rix_backend_delete_texture(&backend, 1U);
    upload_16(&backend, 5U);
    assert(backend.textures[0].valid && backend.textures[0].id == 5U &&
           backend.texture_hint[1U] == 0U);
    assert(!minigl_rix_backend_texture_resident(&backend, 1U));
    assert(minigl_rix_backend_texture_resident(&backend, 5U));
    assert(minigl_rix_backend_texture_resident(&backend, alias));

    init_backend(&backend, &model, 4U);
    upload_16(&backend, 11U);
    minigl_rix_backend_tex_params(&backend, 11U, GL_NEAREST, GL_NEAREST,
                                  GL_REPEAT, GL_REPEAT);
    assert(submit_texture(&backend, 11U));
    assert(backend.texture_hint[11U] == 0U);
    upload_16(&backend, 11U);
    assert(backend.textures[0].deleted && backend.textures[1].valid &&
           !backend.textures[1].deleted && backend.texture_hint[11U] == 0U);
    assert(minigl_rix_backend_texture_resident(&backend, 11U));
    assert(submit_texture(&backend, 11U));
    op = &backend.ops[backend.op_count - 1U];
    assert(op->texture_slot == 1U &&
           op->texture_incarnation == backend.textures[1].incarnation);
    assert(minigl_rix_backend_drain(&backend));
    assert(!backend.textures[0].valid &&
           minigl_rix_backend_texture_resident(&backend, 11U));

    init_backend(&backend, &model, 2U);
    upload_16(&backend, 1U);
    minigl_rix_backend_tex_params(&backend, 1U, GL_NEAREST, GL_NEAREST,
                                  GL_REPEAT, GL_REPEAT);
    assert(submit_texture(&backend, 1U));
    assert(minigl_rix_backend_drain(&backend));
    upload_16(&backend, 2U);
    assert(backend.texture_hint[1U] == 0U);
    upload_16(&backend, 3U);
    assert(!backend.textures[0].valid || backend.textures[0].id != 1U);
    assert(!minigl_rix_backend_texture_resident(&backend, 1U));
    assert(minigl_rix_backend_texture_resident(&backend, 2U));
    assert(minigl_rix_backend_texture_resident(&backend, 3U));

    init_backend(&backend, &model, 64U);
    init_backend(&other, &other_model, 64U);
    upload_16(&backend, 7U);
    upload_16(&other, 8U);
    upload_16(&other, 7U);
    for (round = 0U; round < 2U; ++round) {
        assert(minigl_rix_backend_texture_resident(&backend, 7U));
        assert(minigl_rix_backend_texture_resident(&other, 7U));
    }
    assert(!minigl_rix_backend_texture_resident(&backend, 8U));
    assert(minigl_rix_backend_texture_resident(&other, 8U));
    assert(backend.texture_hint[7U] == 0U && other.texture_hint[7U] == 1U);
    init_backend(&other, &other_model, 64U);
    assert(!minigl_rix_backend_texture_resident(&other, 7U) &&
           !minigl_rix_backend_texture_resident(&other, 8U));
    assert(minigl_rix_backend_texture_resident(&backend, 7U));
}

static void test_abandon_retires_copy_only_after_engine_stop(void)
{
    MiniGLRixBackend backend;
    static struct model model;
    static uint32_t source[16U * 16U];
    uint16_t old_page;
    uint32_t y;

    init_backend(&backend, &model, 4U);
    for (y = 0U; y < 16U * 16U; ++y)
        source[y] = 0xff0000ffU;
    assert(minigl_rix_backend_upload_texture(&backend, 9U, 0U, source, 16U, 16U,
                                              ZZ9K_MGL_TEX_INTERNAL_RGB));
    minigl_rix_backend_tex_params(&backend, 9U, GL_NEAREST, GL_NEAREST,
                                  0x2901U, 0x2901U);
    assert(submit_texture(&backend, 9U));
    assert(backend.textures[0].pin_count == 1U);
    old_page = backend.textures[0].first_page;
    source[0] = 0x00ff00ffU;
    assert(minigl_rix_backend_subimage_texture(&backend, 9U, 0U, 0U, 0U, 1U, 1U,
                                                source, 16U, 16U));
    /* The in-flight command buffer, and any present still reading that frame,
     * still owns the original pages. Abandon is only legal once PL330 and
     * RasterIX have been stopped. */
    assert(backend.textures[0].deleted && backend.textures[0].valid);
    assert(backend.textures[0].first_page == old_page);
    assert(backend.pending[0] || backend.textures[0].pin_count != 0U);
    minigl_rix_backend_abandon(&backend);
    assert(!backend.pending[0]);
    assert(!backend.textures[0].valid);
    assert(backend.driver.dma_stream == NULL);
}

static void test_recorded_frame_replay(void)
{
    MiniGLRixBackend backend;
    static struct model model;
    ZZ9KMiniGLPacketSetState state = state16();
    MiniGLRixVertex a = vertex(10.0f, 10.0f, 0xff0000ffU);
    MiniGLRixVertex b = vertex(60.0f, 10.0f, 0x00ff00ffU);
    MiniGLRixVertex c = vertex(10.0f, 60.0f, 0x0000ffffU);
    uint32_t *command;
    size_t word;
    unsigned reads = 0U;
    unsigned commits = 0U;
    unsigned memsets = 0U;
    uint32_t surface[64U * 64U];

    init_backend(&backend, &model, TEXTURE_SLOTS);
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_clear(&backend, 64U, 64U, 0x03000000U, 0x03100000U,
                                    GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT,
                                    0x102030ffU, 0xffffffffU));
    assert(minigl_rix_backend_begin_draw(&backend, 64U, 64U, 0x03000000U, 0x03100000U));
    assert(minigl_rix_backend_add_triangle(&backend, &a, &b, &c));
    assert(minigl_rix_backend_end_draw(&backend, 0x03000000U, 0x03100000U));
    assert(minigl_rix_backend_drain(&backend));
    command = (uint32_t *)model.command[0];
    for (word = 0U; word < COMMAND_WORDS; ++word) {
        if ((command[word] & 0xf0000000U) != RIX_OP_FRAMEBUFFER)
            continue;
        if (command[word] & RIX_FRAMEBUFFER_READ)
            ++reads;
        if (command[word] & RIX_FRAMEBUFFER_COMMIT)
            ++commits;
        if (command[word] & RIX_FRAMEBUFFER_MEMSET)
            ++memsets;
    }
    assert(reads == 0U && commits == 0U && memsets == 2U);
    memset(surface, 0, sizeof(surface));
    assert(minigl_rix_backend_make_cpu_visible(&backend, surface, 64U * 64U));
    surface[0] = 0xff00ffffU;
    assert(minigl_rix_backend_prepare_target(&backend, surface, 64U * 64U));
    assert(minigl_rix_backend_begin_draw(&backend, 64U, 64U, 0x03000000U, 0x03100000U));
    assert(minigl_rix_backend_add_triangle(&backend, &a, &b, &c));
    assert(minigl_rix_backend_end_draw(&backend, 0x03000000U, 0x03100000U));
    assert(minigl_rix_backend_drain(&backend));
    command = (uint32_t *)model.command[1];
    for (word = 0U; word < COMMAND_WORDS; ++word)
        if ((command[word] & 0xf0000000U) == RIX_OP_FRAMEBUFFER &&
            (command[word] & RIX_FRAMEBUFFER_READ) != 0U)
            ++reads;
    assert(reads == 0U);
}

struct band_scan {
    uint32_t resolution, color, depth;
    uint32_t memset_pixels[4];
    unsigned memsets;
    uint32_t scissor_start, scissor_end;
    const uint32_t *triangles[4];
    unsigned triangle_count;
};

/* Walks one band of a command list from its RESOLUTION write up to the next
 * one (the next band or the fence).  Returns the index of that write. */
static size_t scan_band(const uint32_t *words, size_t word, struct band_scan *scan)
{
    memset(scan, 0, sizeof(*scan));
    assert(words[word] == (RIX_OP_RENDER_CONFIG | RIX_REG_RESOLUTION));
    scan->resolution = words[word + 1U];
    for (word += 2U;; ) {
        uint32_t op = words[word];

        switch (op >> 28U) {
        case 1U:
            if ((op & 0xffU) == RIX_REG_RESOLUTION)
                return word;
            if ((op & 0xffU) == RIX_REG_COLOR_BUFFER_ADDR)
                scan->color = words[word + 1U];
            else if ((op & 0xffU) == RIX_REG_DEPTH_BUFFER_ADDR)
                scan->depth = words[word + 1U];
            else if ((op & 0xffU) == RIX_REG_SCISSOR_START)
                scan->scissor_start = words[word + 1U];
            else if ((op & 0xffU) == RIX_REG_SCISSOR_END)
                scan->scissor_end = words[word + 1U];
            word += 2U;
            break;
        case 2U:
            if ((op & RIX_FRAMEBUFFER_MEMSET) != 0U) {
                assert(scan->memsets < 4U);
                scan->memset_pixels[scan->memsets++] = (op >> 8U) & 0xfffffU;
            }
            ++word;
            break;
        case 3U:
            assert((op & 0x3ffU) == RIX_TRIANGLE_WORDS * sizeof(uint32_t));
            assert(scan->triangle_count < 4U);
            scan->triangles[scan->triangle_count++] = &words[word + 1U];
            word += 1U + RIX_TRIANGLE_WORDS;
            break;
        case 4U:
            word += 1U + 64U;
            break;
        case 5U:
            word += 1U + (op & 0x7ffffU);
            break;
        default:
            ++word;
            break;
        }
        assert(word < COMMAND_WORDS);
    }
}

/* 1920x1080 is above RasterIX's 20-bit pixel index: flush sends the frame
 * once per band (minigl_target_band_rows: 544 and 536 rows), each with its
 * resolution, buffer addresses and clears, and each triangle to the bands
 * its box reaches, moved by rix_band_triangle.  A clear whose scissor misses
 * a band is not sent there. */
static void test_banded_target_replays_each_band(void)
{
    MiniGLRixBackend backend;
    static struct model model;
    ZZ9KMiniGLPacketSetState state = state16();
    ZZ9KMiniGLPacketSetState scissored = state16();
    MiniGLRixVertex seam_a = vertex(100.0f, 100.0f, 0xff0000ffU);
    MiniGLRixVertex seam_b = vertex(900.0f, 1000.0f, 0x00ff00ffU);
    MiniGLRixVertex seam_c = vertex(100.0f, 1000.0f, 0x0000ffffU);
    MiniGLRixVertex top_a = vertex(10.0f, 10.0f, 0xff0000ffU);
    MiniGLRixVertex top_b = vertex(60.0f, 10.0f, 0x00ff00ffU);
    MiniGLRixVertex top_c = vertex(10.0f, 50.0f, 0x0000ffffU);
    const uint32_t color = 0x03000000U;
    const uint32_t depth = 0x04000000U;
    RixTriangle recorded[2], expected;
    struct band_scan scan;
    const uint32_t *words;
    size_t word = 0U;

    assert(minigl_target_band_rows(1920U, 1080U) == 544U);
    init_backend(&backend, &model, TEXTURE_SLOTS);
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_clear(&backend, 1920U, 1080U, color, depth,
                                    GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT,
                                    0x102030ffU, 0xffffffffU));
    /* GL rows 1000..1049 (bottom-up) lie in the top band only. */
    scissored.enabled_flags |= ZZ9K_MGL_STATE_SCISSOR_TEST;
    scissored.scissor_x = 0;
    scissored.scissor_y = 1000;
    scissored.scissor_w = 1920U;
    scissored.scissor_h = 50U;
    minigl_rix_backend_set_state(&backend, &scissored);
    assert(minigl_rix_backend_clear(&backend, 1920U, 1080U, color, depth,
                                    GL_COLOR_BUFFER_BIT, 0x00ff00ffU, 0xffffffffU));
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_begin_draw(&backend, 1920U, 1080U, color, depth));
    assert(minigl_rix_backend_add_triangle(&backend, &seam_a, &seam_b, &seam_c));
    assert(minigl_rix_backend_add_triangle(&backend, &top_a, &top_b, &top_c));
    assert(minigl_rix_backend_end_draw(&backend, color, depth));
    memcpy(recorded, backend.triangles, sizeof(recorded));
    assert(minigl_rix_backend_drain(&backend));
    assert(backend.error == 0U);
    words = (const uint32_t *)(const void *)model.command[0];

    /* Top band: rows 536..1079 bottom-up, the buffers' first 544 rows. */
    word = scan_band(words, word, &scan);
    assert(scan.resolution == (1920U | (544U << 16)));
    assert(scan.color == color && scan.depth == depth);
    assert(scan.memsets == 2U && scan.memset_pixels[0] == 1920U * 544U &&
           scan.memset_pixels[1] == 1920U * 544U);
    assert(scan.scissor_start == (0U | ((1000U - 536U) << 16)) &&
           scan.scissor_end == (1920U | ((1050U - 536U) << 16)));
    assert(scan.triangle_count == 2U);
    assert(rix_band_triangle(&expected, &recorded[0], 536U, 544U));
    assert(memcmp(scan.triangles[0], expected.words, sizeof(expected.words)) == 0);
    assert(rix_band_triangle(&expected, &recorded[1], 536U, 544U));
    assert(memcmp(scan.triangles[1], expected.words, sizeof(expected.words)) == 0);

    /* Bottom band: rows 0..535, from buffer row 544. */
    word = scan_band(words, word, &scan);
    assert(scan.resolution == (1920U | (536U << 16)));
    assert(scan.color == color + 544U * 3840U && scan.depth == depth + 544U * 3840U);
    assert(scan.memsets == 1U && scan.memset_pixels[0] == 1920U * 536U);
    assert(scan.scissor_start == 0U && scan.scissor_end == 0U);
    assert(scan.triangle_count == 1U);
    assert(!rix_band_triangle(&expected, &recorded[1], 0U, 536U));
    assert(rix_band_triangle(&expected, &recorded[0], 0U, 536U));
    assert(memcmp(scan.triangles[0], expected.words, sizeof(expected.words)) == 0);

    /* Then the fence's 64x1 target. */
    assert(words[word + 1U] == (64U | (1U << 16)));
}

/* Every band sends the recorded ops again, so a banded buffer records at
 * most its share of the command budget: triangles that reach both bands
 * fill a buffer twice as fast and must still all arrive. */
static void test_banded_target_splits_buffers_within_budget(void)
{
    MiniGLRixBackend backend;
    static struct model model;
    ZZ9KMiniGLPacketSetState state = state16();
    MiniGLRixVertex a = vertex(100.0f, 100.0f, 0xff0000ffU);
    MiniGLRixVertex b = vertex(900.0f, 1000.0f, 0x00ff00ffU);
    MiniGLRixVertex c = vertex(100.0f, 1000.0f, 0x0000ffffU);
    unsigned triangle;

    init_backend(&backend, &model, TEXTURE_SLOTS);
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_begin_draw(&backend, 1920U, 1080U, 0x03000000U, 0x04000000U));
    for (triangle = 0U; triangle < 300U; ++triangle)
        assert(minigl_rix_backend_add_triangle(&backend, &a, &b, &c));
    assert(minigl_rix_backend_end_draw(&backend, 0x03000000U, 0x04000000U));
    assert(minigl_rix_backend_drain(&backend));
    assert(backend.error == 0U);
    assert(model.packet_count >= 2U);
    assert(model.triangles_parsed == 600U);
}

/* Rasterizer.v at sample (x, y), y up: inside the box, and every edge
 * function positive or 0 on an edge it calls inclusive. */
static int descriptor_covers(const RixTriangle *t, int x, int y)
{
    uint32_t start = t->words[RIX_WORD_BB_START];
    uint32_t end = t->words[RIX_WORD_BB_END];
    int sx = (int)(start & 0xffffU), sy = (int)(start >> 16);
    unsigned int edge;

    if (x < sx || x >= (int)(end & 0xffffU) || y < sy || y >= (int)(end >> 16))
        return 0;
    for (edge = 0U; edge < 3U; ++edge) {
        int32_t inc_x = (int32_t)t->words[RIX_WORD_W_X + edge];
        int32_t inc_y = (int32_t)t->words[RIX_WORD_W_Y + edge];
        uint32_t w = t->words[RIX_WORD_W_INIT + edge] +
                     (uint32_t)(x - sx) * (uint32_t)inc_x + (uint32_t)(y - sy) * (uint32_t)inc_y;

        if ((w & 0x80000000U) != 0U ||
            (w == 0U && !(inc_x > 0 || (inc_x == 0 && inc_y > 0))))
            return 0;
    }
    return 1;
}

/* line_screen's width-1 pixel rule, in exact arithmetic for endpoints given
 * in 1/32 pixels (screen, y down).  x-major (|dx| >= |dy|): columns whose
 * centre lies between the endpoints, ends included, and in each the row y
 * with y < py <= y + 1 (centre in [py - 1/2, py + 1/2)).  y-major likewise
 * with the axes swapped. */
static int line_pixel(int64_t ax, int64_t ay, int64_t bx, int64_t by, int x, int y)
{
    int64_t dx = bx - ax, dy = by - ay;
    int64_t major, minor, n;

    if ((dx < 0 ? -dx : dx) >= (dy < 0 ? -dy : dy)) {
        if (dx < 0) {
            int64_t t = ax; ax = bx; bx = t;
            t = ay; ay = by; by = t;
            dx = -dx; dy = -dy;
        }
        major = (int64_t)x * 32 + 16;
        if (major < ax || major > bx)
            return 0;
        minor = y;
        n = ay * dx + dy * (major - ax);           /* py * 32 * dx */
        return minor * 32 * dx < n && n <= (minor + 1) * 32 * dx;
    }
    if (dy < 0) {
        int64_t t = ax; ax = bx; bx = t;
        t = ay; ay = by; by = t;
        dx = -dx; dy = -dy;
    }
    major = (int64_t)y * 32 + 16;
    if (major < ay || major > by)
        return 0;
    minor = x;
    n = ax * dy + dx * (major - ay);               /* px * 32 * dy */
    return minor * 32 * dy < n && n <= (minor + 1) * 32 * dy;
}

#define LINE_TARGET 96

/* The two triangles minigl_rix_backend_add_line queues cover each pixel
 * at most once and exactly the pixels line_screen draws, ties included.
 * Endpoints in 1/32 pixels, so RasterIX's fixed point holds them exactly. */
static void check_line(MiniGLRixBackend *backend, int32_t ax, int32_t ay, int32_t bx,
                       int32_t by)
{
    MiniGLRixVertex a = vertex((float)ax / 32.0f, (float)ay / 32.0f, 0xff0000ffU);
    MiniGLRixVertex b = vertex((float)bx / 32.0f, (float)by / 32.0f, 0x0000ffffU);
    const RixTriangle *first;
    size_t queued;
    int x, y;

    assert(minigl_rix_backend_begin_draw(backend, LINE_TARGET, LINE_TARGET,
                                         0x03000000U, 0x03100000U));
    assert(minigl_rix_backend_add_line(backend, &a, &b));
    queued = backend->triangle_count - backend->ops[backend->draw_first_op].first_triangle;
    first = &backend->triangles[backend->triangle_count - queued];
    for (y = 0; y < LINE_TARGET; ++y)
        for (x = 0; x < LINE_TARGET; ++x) {
            int covered = 0;
            size_t index;

            for (index = 0U; index < queued; ++index)
                covered += descriptor_covers(&first[index], x, LINE_TARGET - 1 - y);
            if (covered > 1 || covered != line_pixel(ax, ay, bx, by, x, y)) {
                fprintf(stderr, "line %d,%d-%d,%d (1/32 px): pixel %d,%d covered %d times\n",
                        ax, ay, bx, by, x, y, covered);
                assert(0);
            }
        }
    minigl_rix_backend_abort_draw(backend);
}

static void test_lines_cover_line_screen_pixels(void)
{
    MiniGLRixBackend backend;
    static struct model model;
    ZZ9KMiniGLPacketSetState state = state16();
    uint32_t seed = 0x1ce1ce5U;
    int32_t at;
    unsigned n;

    init_backend(&backend, &model, TEXTURE_SLOTS);
    minigl_rix_backend_set_state(&backend, &state);
    /* Ties on every edge: axis-aligned and diagonal segments through pixel
     * centres and pixel corners, ending on centres and corners, both ways. */
    for (at = 10 * 32; at <= 11 * 32; at += 8) {
        check_line(&backend, 5 * 32, at, 40 * 32, at);
        check_line(&backend, 40 * 32, at, 5 * 32, at);
        check_line(&backend, at, 5 * 32, at, 40 * 32);
        check_line(&backend, at, 40 * 32, at, 5 * 32);
        check_line(&backend, 5 * 32 + 16, at, 40 * 32 + 16, at + 35 * 32);
        check_line(&backend, 40 * 32 + 16, at + 35 * 32, 5 * 32 + 16, at);
        check_line(&backend, at, 60 * 32, at + 30 * 32, 30 * 32);
        check_line(&backend, at + 8, 3 * 32 + 16, at + 2 * 32, 3 * 32 + 16);
    }
    /* Short, steep, shallow and random segments on the 1/32 grid. */
    for (n = 0U; n < 400U; ++n) {
        int32_t c[4];
        unsigned i;

        for (i = 0U; i < 4U; ++i) {
            seed = seed * 1664525U + 1013904223U;
            c[i] = 2 * 32 + (int32_t)((seed >> 8) % (90U * 32U));
        }
        if ((n & 3U) == 0U) {
            c[2] = c[0] + (int32_t)(c[2] % 96) - 48;
            c[3] = c[1] + (int32_t)(c[3] % 96) - 48;
        }
        if (c[0] == c[2] && c[1] == c[3])
            continue;
        check_line(&backend, c[0], c[1], c[2], c[3]);
    }
}

static void test_clear_preserves_depth_feature(void)
{
    MiniGLRixBackend backend;
    static struct model model;
    ZZ9KMiniGLPacketSetState state = state16();
    uint32_t *command;
    size_t word;
    int found_depth_feature = 0;
    init_backend(&backend, &model, TEXTURE_SLOTS);
    state.enabled_flags = ZZ9K_MGL_STATE_DEPTH_TEST | ZZ9K_MGL_STATE_DEPTH_WRITE;
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_clear(&backend, 64U, 64U, 0x03000000U, 0x03100000U,
                                    GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT,
                                    0x102030ffU, 0xffffffffU));
    assert(minigl_rix_backend_drain(&backend));
    command = (uint32_t *)model.command[0];
    for (word = 0U; word + 1U < COMMAND_WORDS; ++word)
        if (command[word] == (RIX_OP_RENDER_CONFIG | RIX_REG_FEATURE_ENABLE) &&
            command[word + 1U] == (RIX_FEATURE_TMU0 | RIX_FEATURE_DEPTH))
            found_depth_feature = 1;
    assert(found_depth_feature);
}

static void test_overflow_splits_with_reload(void)
{
    MiniGLRixBackend backend;
    static struct model model;
    ZZ9KMiniGLPacketSetState state = state16();
    MiniGLRixVertex a = vertex(10.0f, 10.0f, 0xff0000ffU);
    MiniGLRixVertex b = vertex(60.0f, 10.0f, 0x00ff00ffU);
    MiniGLRixVertex c = vertex(10.0f, 60.0f, 0x0000ffffU);
    size_t triangle;

    init_backend(&backend, &model, TEXTURE_SLOTS);
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_begin_draw(&backend, 64U, 64U, 0x03000000U, 0x03100000U));
    for (triangle = 0U; triangle < 200U; ++triangle)
        assert(minigl_rix_backend_add_triangle(&backend, &a, &b, &c));
    assert(minigl_rix_backend_end_draw(&backend, 0x03000000U, 0x03100000U));
    assert(minigl_rix_backend_drain(&backend));
    assert(model.packet_count >= 2U);
}

/* GLQuake draws its console and HUD one glBegin per character.  Each op
 * carries the full state plus the texture's page list, so a long run of
 * them exhausts the command budget through state words alone; the backend
 * must submit and continue, not refuse the next draw (hardware log:
 * "draw rejected at record ... ops=111 tri=222"). */
static void test_many_small_textured_draws_flush_instead_of_refusing(void)
{
    MiniGLRixBackend backend;
    static struct model model;
    static uint32_t source[256U * 256U];
    unsigned draw;

    init_backend(&backend, &model, MINIGL_RIX_TEXTURE_PAGES);
    assert(minigl_rix_backend_upload_texture(&backend, 1U, 0U, source, 256U,
                                              256U, ZZ9K_MGL_TEX_INTERNAL_RGB));
    minigl_rix_backend_tex_params(&backend, 1U, GL_LINEAR, GL_LINEAR,
                                  0x2901U, 0x2901U);
    for (draw = 0U; draw < 400U; ++draw)
        assert(submit_texture(&backend, 1U));
    assert(minigl_rix_backend_drain(&backend));
    assert(model.packet_count >= 2U);
}

/* A repeat triangle spanning more repeats than the TMU holds sends its draw
 * to the CPU while nothing of the draw is submitted.  Once a continuing flush
 * has submitted part of the draw, a CPU redraw would draw that part twice, so
 * the triangle stays on RasterIX with the legacy coordinate adjustment. */
static void test_wide_repeat_after_partial_submission(void)
{
    MiniGLRixBackend backend;
    static struct model model;
    static uint32_t source[64U * 64U];
    ZZ9KMiniGLPacketSetState state = state16();
    MiniGLRixVertex a = vertex(10.0f, 10.0f, 0xffffffffU);
    MiniGLRixVertex b = vertex(60.0f, 10.0f, 0xffffffffU);
    MiniGLRixVertex c = vertex(10.0f, 60.0f, 0xffffffffU);
    MiniGLRixVertex wide_a = a, wide_b = b, wide_c = c;
    unsigned triangle, packets;

    wide_b.s = 1000.5f;
    wide_c.t = 1000.5f;
    init_backend(&backend, &model, MINIGL_RIX_TEXTURE_PAGES);
    assert(minigl_rix_backend_upload_texture(&backend, 1U, 0U, source, 64U,
                                              64U, ZZ9K_MGL_TEX_INTERNAL_RGB));
    minigl_rix_backend_tex_params(&backend, 1U, GL_NEAREST, GL_NEAREST,
                                  0x2901U, 0x2901U);
    state.enabled_flags = ZZ9K_MGL_STATE_TEXTURE_2D_0;
    state.tex_env_mode[0] = 0x1e01U;
    minigl_rix_backend_bind_texture(&backend, 0U, 1U);
    minigl_rix_backend_set_state(&backend, &state);

    assert(minigl_rix_backend_begin_draw(&backend, 64U, 64U, 0x03000000U, 0x03100000U));
    assert(minigl_rix_backend_add_triangle(&backend, &a, &b, &c));
    assert(!minigl_rix_backend_add_triangle(&backend, &wide_a, &wide_b, &wide_c));
    minigl_rix_backend_abort_draw(&backend);

    packets = model.packet_count;
    assert(minigl_rix_backend_begin_draw(&backend, 64U, 64U, 0x03000000U, 0x03100000U));
    for (triangle = 0U; model.packet_count == packets; ++triangle) {
        assert(triangle < 4096U);
        assert(minigl_rix_backend_add_triangle(&backend, &a, &b, &c));
    }
    assert(minigl_rix_backend_add_triangle(&backend, &wide_a, &wide_b, &wide_c));
    assert(minigl_rix_backend_end_draw(&backend, 0x03000000U, 0x03100000U));
    assert(minigl_rix_backend_drain(&backend));
}

#define SPLIT_TARGET 96

/* A descriptor plane word at sample (x, y) of descriptor space (y up). */
static float descriptor_plane(const RixTriangle *t, unsigned word, unsigned word_x,
                              unsigned word_y, int x, int y)
{
    uint32_t start = t->words[RIX_WORD_BB_START];
    float a, dx, dy;

    memcpy(&a, &t->words[word], sizeof(a));
    memcpy(&dx, &t->words[word_x], sizeof(dx));
    memcpy(&dy, &t->words[word_y], sizeof(dy));
    return a + (float)(x - (int)(start & 0xffffU)) * dx + (float)(y - (int)(start >> 16)) * dy;
}

/* Distance of two repeating texture coordinates, whole repeats apart or not. */
static float repeat_distance(float a, float b)
{
    float d = fabsf(a - b);

    d -= floorf(d);
    return d > 0.5f ? 1.0f - d : d;
}

/* One wide triangle: the pieces the backend queues cover each sample at most
 * once and exactly the samples of the whole triangle, and at every one of
 * them the texture coordinates are the whole triangle's up to whole repeats
 * and, centred, within `limit` (what the TMU's perspective unit holds).
 * (Every piece is set up from the triangle's own vertices, so its colour and
 * depth planes are the triangle's.) */
static void check_split_triangle(MiniGLRixBackend *backend, const MiniGLRixVertex *a,
                                 const MiniGLRixVertex *b, const MiniGLRixVertex *c,
                                 float limit, unsigned *pieces)
{
    const MiniGLRixVertex *in[3] = { a, b, c };
    RixVertex whole_v[3];
    RixTriangle whole;
    const RixTriangle *first;
    size_t queued, index;
    unsigned i;
    int x, y;

    for (i = 0U; i < 3U; ++i)
        whole_v[i] = (RixVertex){ in[i]->x - 0.5f, (float)SPLIT_TARGET - 0.5f - in[i]->y,
                                  in[i]->z, in[i]->reciprocal_w, in[i]->rgba,
                                  in[i]->s, in[i]->t, in[i]->q };
    *pieces = 0U;
    if (!rix_setup_triangle(&whole, &whole_v[0], &whole_v[1], &whole_v[2], NULL))
        return; /* empty on the 1/32-pixel grid */
    assert(minigl_rix_backend_begin_draw(backend, SPLIT_TARGET, SPLIT_TARGET,
                                         0x03000000U, 0x03100000U));
    assert(minigl_rix_backend_add_triangle(backend, a, b, c));
    queued = backend->triangle_count - backend->ops[backend->draw_first_op].first_triangle;
    first = &backend->triangles[backend->triangle_count - queued];
    *pieces = (unsigned)queued;
    for (y = 0; y < SPLIT_TARGET; ++y)
        for (x = 0; x < SPLIT_TARGET; ++x) {
            int covered = 0, expected = descriptor_covers(&whole, x, y);

            for (index = 0U; index < queued; ++index) {
                const RixTriangle *piece = &first[index];
                float s, t, q, ws, wt, wq;

                if (!descriptor_covers(piece, x, y))
                    continue;
                ++covered;
                q = descriptor_plane(piece, RIX_WORD_TEXTURE + 2U, RIX_WORD_TEXTURE_X + 2U,
                                     RIX_WORD_TEXTURE_Y + 2U, x, y);
                s = descriptor_plane(piece, RIX_WORD_TEXTURE, RIX_WORD_TEXTURE_X,
                                     RIX_WORD_TEXTURE_Y, x, y) / q;
                t = descriptor_plane(piece, RIX_WORD_TEXTURE + 1U, RIX_WORD_TEXTURE_X + 1U,
                                     RIX_WORD_TEXTURE_Y + 1U, x, y) / q;
                wq = descriptor_plane(&whole, RIX_WORD_TEXTURE + 2U, RIX_WORD_TEXTURE_X + 2U,
                                      RIX_WORD_TEXTURE_Y + 2U, x, y);
                ws = descriptor_plane(&whole, RIX_WORD_TEXTURE, RIX_WORD_TEXTURE_X,
                                      RIX_WORD_TEXTURE_Y, x, y) / wq;
                wt = descriptor_plane(&whole, RIX_WORD_TEXTURE + 1U, RIX_WORD_TEXTURE_X + 1U,
                                      RIX_WORD_TEXTURE_Y + 1U, x, y) / wq;
                if (repeat_distance(s, ws) > 2e-3f || repeat_distance(t, wt) > 2e-3f ||
                    fabsf(s) > limit || fabsf(t) > limit) {
                    fprintf(stderr, "split piece %u at %d,%d: s %f/%f t %f/%f\n",
                            (unsigned)index, x, y, (double)s, (double)ws, (double)t,
                            (double)wt);
                    assert(0);
                }
            }
            if (covered > 1 || covered != expected) {
                fprintf(stderr, "split triangle: sample %d,%d covered %d times, whole %d\n",
                        x, y, covered, expected);
                assert(0);
            }
        }
    minigl_rix_backend_abort_draw(backend);
}

/* A repeating triangle that spans more repeats than the TMU holds (GLBench
 * 1.0's lake: 24 x 40 repeats on one quad) is drawn on RasterIX as several
 * descriptors of itself, each cut to a rectangle where its coordinates fit,
 * instead of going to the CPU. */
static void test_wide_repeat_triangles_split(void)
{
    MiniGLRixBackend backend;
    static struct model model;
    static uint32_t source[64U * 64U];
    ZZ9KMiniGLPacketSetState state = state16();
    MiniGLRixVertex v[4];
    uint32_t seed = 0x5b1175U;
    unsigned n, pieces, i;

    init_backend(&backend, &model, MINIGL_RIX_TEXTURE_PAGES);
    assert(minigl_rix_backend_upload_texture(&backend, 1U, 0U, source, 64U,
                                              64U, ZZ9K_MGL_TEX_INTERNAL_RGB));
    minigl_rix_backend_tex_params(&backend, 1U, GL_NEAREST, GL_NEAREST,
                                  0x2901U, 0x2901U);
    state.enabled_flags = ZZ9K_MGL_STATE_TEXTURE_2D_0;
    state.tex_env_mode[0] = 0x1e01U;
    minigl_rix_backend_bind_texture(&backend, 0U, 1U);
    minigl_rix_backend_set_state(&backend, &state);

    /* The lake: a receding quad, 1/w from 1 near to 1/58 far. */
    v[0] = vertex(2.0f, 94.0f, 0x1a283dffU);
    v[1] = vertex(94.0f, 94.0f, 0x1a283dffU);
    v[2] = vertex(60.0f, 40.0f, 0x1a283dffU);
    v[3] = vertex(36.0f, 40.0f, 0x1a283dffU);
    v[0].s = -12.0f; v[0].t = 0.3f; v[0].reciprocal_w = 1.0f;
    v[1].s = 12.0f;  v[1].t = 0.3f; v[1].reciprocal_w = 1.0f;
    v[2].s = 12.0f;  v[2].t = 40.3f; v[2].reciprocal_w = 1.0f / 58.0f;
    v[3].s = -12.0f; v[3].t = 40.3f; v[3].reciprocal_w = 1.0f / 58.0f;
    check_split_triangle(&backend, &v[0], &v[1], &v[2], 16.0f, &pieces);
    assert(pieces > 1U);
    check_split_triangle(&backend, &v[0], &v[2], &v[3], 16.0f, &pieces);
    assert(pieces > 1U);
    /* Equal w, 80 repeats: more than the 27 a flat triangle holds. */
    v[0] = vertex(4.0f, 4.0f, 0xffffffffU);
    v[1] = vertex(90.0f, 10.0f, 0x808080ffU);
    v[2] = vertex(20.0f, 88.0f, 0x204060ffU);
    v[1].s = 80.0f;
    v[2].t = -80.0f;
    check_split_triangle(&backend, &v[0], &v[1], &v[2], 28.0f, &pieces);
    assert(pieces > 1U);
    /* Random triangles, spans of up to 90 repeats, varying w. */
    for (n = 0U; n < 60U; ++n) {
        for (i = 0U; i < 3U; ++i) {
            seed = seed * 1664525U + 1013904223U;
            v[i] = vertex(2.0f + (float)((seed >> 8) % (92U * 32U)) / 32.0f,
                          2.0f + (float)((seed >> 4) % (92U * 32U)) / 32.0f, 0xffffffffU);
            seed = seed * 1664525U + 1013904223U;
            v[i].s = (float)((int)((seed >> 8) % 91U) - 45) + 0.37f;
            v[i].t = (float)((int)((seed >> 16) % 91U) - 45) + 0.61f;
            v[i].reciprocal_w = 0.05f + (float)((seed >> 4) % 100U) / 100.0f;
        }
        if (fabsf((v[1].x - v[0].x) * (v[2].y - v[0].y) -
                  (v[2].x - v[0].x) * (v[1].y - v[0].y)) < 64.0f)
            continue;
        check_split_triangle(&backend, &v[0], &v[1], &v[2], 16.0f, &pieces);
    }
    /* Vertices between the 1/32-pixel grid points, thin triangles among
     * them: setup snaps the vertices, so the rectangles are fitted to the
     * snapped triangle, whose samples and planes the descriptors take. */
    for (n = 0U; n < 400U; ++n) {
        for (i = 0U; i < 3U; ++i) {
            seed = seed * 1664525U + 1013904223U;
            v[i] = vertex(40.0f + (float)((seed >> 8) % 40000U) / 1000.0f,
                          30.0f + (float)((seed >> 12) % 20000U) / 1000.0f, 0xffffffffU);
            seed = seed * 1664525U + 1013904223U;
            v[i].s = (float)((int)((seed >> 8) % 61U) - 30) + 0.37f;
            v[i].t = (float)((int)((seed >> 16) % 81U) - 40) + 0.61f;
            v[i].reciprocal_w = 0.05f + (float)((seed >> 4) % 100U) / 100.0f;
        }
        if (n % 2U == 1U) {
            /* A sliver: the third vertex a fraction of a pixel off the
             * line through the other two, where the snapped triangle
             * reaches samples the exact one misses. */
            float u = (float)((seed >> 20) % 1000U) / 1000.0f;
            float off = 0.02f + (float)((seed >> 3) % 300U) / 1000.0f;

            v[2].x = v[0].x + (v[1].x - v[0].x) * u + off;
            v[2].y = v[0].y + (v[1].y - v[0].y) * u - off;
        }
        if (fabsf((v[1].x - v[0].x) * (v[2].y - v[0].y) -
                  (v[2].x - v[0].x) * (v[1].y - v[0].y)) < 0.05f)
            continue;
        check_split_triangle(&backend, &v[0], &v[1], &v[2], 16.0f, &pieces);
    }
}

/* A lightmap draw whose first texture clamps and whose second repeats too
 * widely: only the second pass is split, the first keeps its coordinates. */
static void test_wide_repeat_second_pass_split(void)
{
    static struct model model;
    MiniGLRixBackend backend;
    ZZ9KMiniGLPacketSetState state = state16();
    MiniGLRixVertex a = vertex(4.0f, 4.0f, 0xffffffffU);
    MiniGLRixVertex b = vertex(60.0f, 6.0f, 0xffffffffU);
    MiniGLRixVertex c = vertex(8.0f, 58.0f, 0xffffffffU);
    uint32_t diffuse[16] = { 0xff8040ffU };
    uint32_t lightmap[16] = { 0x808080ffU };
    size_t queued;

    init_backend(&backend, &model, TEXTURE_SLOTS);
    assert(minigl_rix_backend_upload_texture(&backend, 1U, 0U, diffuse, 4U, 4U,
                                              ZZ9K_MGL_TEX_INTERNAL_RGB));
    assert(minigl_rix_backend_upload_texture(&backend, 2U, 0U, lightmap, 4U, 4U,
                                              ZZ9K_MGL_TEX_INTERNAL_RGB));
    minigl_rix_backend_tex_params(&backend, 1U, GL_NEAREST, GL_NEAREST, 0x812fU, 0x812fU);
    minigl_rix_backend_tex_params(&backend, 2U, GL_NEAREST, GL_NEAREST, GL_REPEAT, GL_REPEAT);
    minigl_rix_backend_bind_texture(&backend, 0U, 1U);
    minigl_rix_backend_bind_texture(&backend, 1U, 2U);
    state.enabled_flags = ZZ9K_MGL_STATE_TEXTURE_2D_0 | ZZ9K_MGL_STATE_TEXTURE_2D_1 |
                          ZZ9K_MGL_STATE_DEPTH_TEST | ZZ9K_MGL_STATE_DEPTH_WRITE;
    state.depth_func = ZZ9K_MGL_WIRE_LEQUAL;
    state.tex_env_mode[0] = GL_REPLACE;
    state.tex_env_mode[1] = GL_MODULATE;
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_NONE);
    b.s = 1.0f;
    c.t = 1.0f;
    b.s1 = 200.0f;
    c.t1 = 3.0f;
    assert(minigl_rix_backend_begin_draw(&backend, 64U, 64U, 0x03000000U, 0x03100000U));
    assert(minigl_rix_backend_add_triangle(&backend, &a, &b, &c));
    assert(backend.ops[backend.draw_first_op].two_pass);
    queued = backend.triangle_count - backend.ops[backend.draw_first_op].first_triangle;
    assert(queued > 2U);
    minigl_rix_backend_abort_draw(&backend);
}

/* ---- Textures above 256 texels, drawn from tiles ---------------------- */

#define TILE_WIDTH 512
#define TILE_HEIGHT 128
#define TILE_STORE_TEXELS (1400U * 1024U)

static uint8_t g_tile_pool[24U * 1024U * 1024U];
static uint32_t g_tile_store[TILE_STORE_TEXELS];
static const uint32_t *g_tile_image[MINIGL_RIX_TILED_LEVELS];
static uint16_t g_tile_width[MINIGL_RIX_TILED_LEVELS], g_tile_height[MINIGL_RIX_TILED_LEVELS];
/* The levels of cube map faces, of the sizes above. */
static const uint32_t *g_face_image[6][MINIGL_RIX_TILED_LEVELS];
/* Random triangles may take more rectangles than one command buffer holds,
 * or sit on a level threshold throughout; those are counted, not checked. */
static int g_tile_submitted_allowed;
/* A draw minified enough for the reduced image (backend_draw_reduced) is
 * then left unchecked and counted. */
static int g_tile_reduced_allowed;
static unsigned g_tile_reduced;
static unsigned g_tile_submitted;

/* A distinct colour for every texel of every level. */
static uint32_t tile_colour(unsigned level, unsigned x, unsigned y)
{
    uint32_t h = (level + 1U) * 0x9e3779b1U ^ x * 0x85ebca77U ^ y * 0xc2b2ae3dU;

    h ^= h >> 15U;
    h *= 0x2c1b3c6dU;
    h ^= h >> 12U;
    return h | 0xffU;
}

static int tile_level_source(void *context, uint32_t id, uint8_t face, uint8_t level,
                             const uint32_t **rgba, uint16_t *width, uint16_t *height)
{
    const uint32_t *image;

    (void)context;
    (void)id;
    if (level >= MINIGL_RIX_TILED_LEVELS)
        return 0;
    image = face == MINIGL_RIX_FACE_2D ? g_tile_image[level] : g_face_image[face][level];
    if (image == NULL)
        return 0;
    *rgba = image;
    *width = g_tile_width[level];
    *height = g_tile_height[level];
    return 1;
}

/* A backend whose texture pool holds every tile a test draw needs, so the
 * draw is recorded whole. */
static void tile_backend(MiniGLRixBackend *backend, struct model *model, uint32_t cap)
{
    MiniGLRixPlatform io;

    init_backend(backend, model, 64U);
    model->csr[RIX_DRV_CSR_TEXTURE_CAP / 4U] = cap;
    io = platform(model);
    io.texture_memory = g_tile_pool;
    io.texture_bytes = sizeof(g_tile_pool);
    io.level_source = tile_level_source;
    minigl_rix_backend_init(backend, &io);
    assert(minigl_rix_backend_available(backend));
}

/* The texture and its sampler as the application set them. */
struct tile_case {
    unsigned width_log2, height_log2;
    uint16_t min_filter, mag_filter, wrap_s, wrap_t;
    float bias;
    unsigned base_level;
    /* Level 0's texels when it is not the power of two above (0: it is). */
    unsigned width, height;
};

/* The texels of level `level` on an axis, halving and rounding down. */
static unsigned tile_case_side(unsigned log2, unsigned texels, unsigned level)
{
    unsigned side = (texels != 0U ? texels : 1U << log2) >> level;

    return side != 0U ? side : 1U;
}

/* Uploads texture 1 with its whole chain of distinct texels. */
static void tile_upload(MiniGLRixBackend *backend, const struct tile_case *test)
{
    unsigned largest = test->width_log2 > test->height_log2 ? test->width_log2 :
                                                             test->height_log2;
    MiniGLRixTextureLod lod = { -1000.0f, 1000.0f, (uint8_t)test->base_level, (uint8_t)largest,
                                1U, (uint8_t)(test->base_level != 0U), 1U };
    size_t used = 0U;
    unsigned level, x, y;

    memset(g_tile_image, 0, sizeof(g_tile_image));
    /* A non-power-of-two chain is not sampled from tiles: up to the base. */
    if (test->width != 0U)
        largest = test->base_level;
    for (level = 0U; level <= largest; ++level) {
        uint16_t width = (uint16_t)tile_case_side(test->width_log2, test->width, level);
        uint16_t height = (uint16_t)tile_case_side(test->height_log2, test->height, level);
        uint32_t *image = g_tile_store + used;

        assert(used + (size_t)width * height <= TILE_STORE_TEXELS);
        for (y = 0U; y < height; ++y)
            for (x = 0U; x < width; ++x)
                image[y * width + x] = tile_colour(level, x, y);
        g_tile_image[level] = image;
        g_tile_width[level] = width;
        g_tile_height[level] = height;
        assert(minigl_rix_backend_upload_texture(backend, 1U, (uint16_t)level, image, width,
                                                  height, ZZ9K_MGL_TEX_INTERNAL_RGB));
        used += (size_t)width * height;
    }
    minigl_rix_backend_tex_params(backend, 1U, test->min_filter, test->mag_filter,
                                  test->wrap_s, test->wrap_t);
    minigl_rix_backend_tex_lod(backend, 1U, &lod);
    minigl_rix_backend_bind_texture(backend, 0U, 1U);
}

static void tile_state(MiniGLRixBackend *backend, const struct tile_case *test)
{
    ZZ9KMiniGLPacketSetState state = state16();

    state.enabled_flags = ZZ9K_MGL_STATE_TEXTURE_2D_0;
    state.tex_env_mode[0] = GL_REPLACE;
    state.lod_bias[0] = test->bias;
    minigl_rix_backend_set_state(backend, &state);
}

/* LodCalculator.v: the level for a texel step (already scaled by the bias),
 * clamped to min..max, and whether a trilinear second level follows.  0 when
 * the step is too close to a threshold for float noise to be ruled out. */
static int tile_select(double step, int enable, int trilinear, int min, int max, int *level,
                       int *second)
{
    double position;
    int whole;

    *second = 0;
    if (!enable || step <= 0.0) {
        *level = min;
        return 1;
    }
    position = trilinear ? log2(step) : log2(step / 0.75);
    if (fabs(position - floor(position + 0.5)) < (trilinear ? 0.02 : 2e-3))
        return 0;
    whole = (int)floor(position);
    if (whole < min) {
        *level = min;
    } else if (whole >= max) {
        *level = max;
    } else {
        *level = whole;
        *second = trilinear;
    }
    return 1;
}

/* The texels one axis reads at a coordinate on a level of `size` texels:
 * one (nearest) or two (linear), wrapped or clamped.  0 when the coordinate
 * is too close to a texel edge to compare. */
static int tile_texels(double coord, unsigned size, int linear, int repeat, int texel[2])
{
    double u = coord * size - (linear ? 0.5 : 0.0);
    int i;

    double edge = floor(u + 0.5);

    /* At a texel edge either side may be read, unless the axis clamps both
     * to the same texel. */
    if (fabs(u - edge) < 2e-3 &&
        (repeat || (linear ? edge >= 0.0 && edge <= size - 1.0 : edge >= 1.0 && edge <= size - 1.0)))
        return 0;
    for (i = 0; i < (linear ? 2 : 1); ++i) {
        double index = floor(u) + i;

        if (repeat)
            index -= floor(index / size) * size;
        else
            index = index < 0.0 ? 0.0 : index > size - 1.0 ? size - 1.0 : index;
        texel[i] = (int)index;
    }
    if (!linear)
        texel[1] = texel[0];
    return 1;
}

/* Texture coordinates of an ideal TMU: the planes of S, T and Q through the
 * snapped vertices, in double. */
struct tile_planes {
    double s[3], t[3], q[3];
};

static void tile_plane(const double *x, const double *y, const double *a, double *out)
{
    double det = (x[1] - x[0]) * (y[2] - y[0]) - (x[2] - x[0]) * (y[1] - y[0]);

    out[0] = ((a[1] - a[0]) * (y[2] - y[0]) - (a[2] - a[0]) * (y[1] - y[0])) / det;
    out[1] = ((x[1] - x[0]) * (a[2] - a[0]) - (x[2] - x[0]) * (a[1] - a[0])) / det;
    out[2] = a[0] - out[0] * x[0] - out[1] * y[0];
}

static void tile_planes_of(const RixVertex *v, struct tile_planes *p)
{
    double x[3], y[3], s[3], t[3], q[3];
    unsigned i;

    for (i = 0U; i < 3U; ++i) {
        x[i] = (double)(int32_t)(v[i].x * 32.0f + 0.5f) / 32.0;
        y[i] = (double)(int32_t)(v[i].y * 32.0f + 0.5f) / 32.0;
        s[i] = (double)v[i].s * v[i].w;
        t[i] = (double)v[i].t * v[i].w;
        q[i] = (double)v[i].q * v[i].w;
    }
    tile_plane(x, y, s, p->s);
    tile_plane(x, y, t, p->t);
    tile_plane(x, y, q, p->q);
}

static void tile_ideal(const struct tile_planes *p, double x, double y, double *s, double *t)
{
    double q = p->q[0] * x + p->q[1] * y + p->q[2];

    *s = (p->s[0] * x + p->s[1] * y + p->s[2]) / q;
    *t = (p->t[0] * x + p->t[1] * y + p->t[2]) / q;
}

static double tile_piece(const RixTriangle *piece, unsigned component, int x, int y)
{
    return (double)descriptor_plane(piece, RIX_WORD_TEXTURE + component,
                                    RIX_WORD_TEXTURE_X + component,
                                    RIX_WORD_TEXTURE_Y + component, x, y);
}

/* The level texel a tile holds `at` texels from the level's first: the image
 * repeats, or on a clamped axis its last texel does. */
static unsigned tile_source(int at, unsigned side, unsigned clamp)
{
    if (clamp != 0U)
        return at < 0 ? 0U : at >= (int)side ? side - 1U : (unsigned)at;
    at %= (int)side;
    return (unsigned)(at < 0 ? at + (int)side : at);
}

/* What unit 0 reads at one sample: the application level(s) and texels. */
struct tile_read {
    int level, second;
    int s[2], t[2];
};

/* What is left in the buffer of a draw not checked texel for texel still
 * samples the texture: every op a tile of it or its reduced image. */
static void check_samples_texture(const MiniGLRixBackend *backend)
{
    size_t i;

    for (i = backend->draw_first_op; i < backend->op_count; ++i) {
        const MiniGLRixRecordedOp *op = &backend->ops[i];
        const MiniGLRixTexture *t;

        if (op->triangle_count == 0U)
            continue;
        assert(op->texture_slot < MINIGL_RIX_MAX_TEXTURES);
        t = &backend->textures[op->texture_slot];
        assert(t->id == 1U && (op->tiled ? t->valid == MINIGL_RIX_TEXTURE_TILE : t->valid == 1U));
    }
}

/* Draws one triangle of texture 1 and checks every sample against an ideal
 * TMU that holds the whole texture: covered exactly once, at the same levels
 * and the same texels, and the tile holding those texels as uploaded. */
static void check_tile_triangle(MiniGLRixBackend *backend, const struct tile_case *test,
                                const MiniGLRixVertex *a, const MiniGLRixVertex *b,
                                const MiniGLRixVertex *c, unsigned *pieces, unsigned *tiles)
{
    const MiniGLRixVertex *in[3] = { a, b, c };
    unsigned largest = test->width_log2 > test->height_log2 ? test->width_log2 :
                                                             test->height_log2;
    int mip = test->min_filter >= GL_NEAREST_MIPMAP_NEAREST;
    int trilinear = test->min_filter == GL_NEAREST_MIPMAP_LINEAR ||
                    test->min_filter == GL_LINEAR_MIPMAP_LINEAR;
    int linear = test->mag_filter == GL_LINEAR;
    double scale = mip ? exp2((double)test->bias) : 1.0;
    const RixScissor target = { 0U, 0U, TILE_WIDTH, TILE_HEIGHT, 1U };
    RixVertex whole_v[3];
    RixTriangle whole;
    struct tile_planes planes;
    unsigned compared = 0U, skipped = 0U, skipped_level = 0U, i;
    uint16_t seen[64];
    unsigned seen_count = 0U;
    int x, y;

    for (i = 0U; i < 3U; ++i)
        whole_v[i] = (RixVertex){ in[i]->x - 0.5f, (float)TILE_HEIGHT - 0.5f - in[i]->y,
                                  in[i]->z, in[i]->reciprocal_w, in[i]->rgba,
                                  in[i]->s, in[i]->t, in[i]->q };
    *pieces = *tiles = 0U;
    if (!rix_setup_triangle(&whole, &whole_v[0], &whole_v[1], &whole_v[2], &target))
        return;
    tile_planes_of(whole_v, &planes);
    assert(minigl_rix_backend_begin_draw(backend, TILE_WIDTH, TILE_HEIGHT, 0x03000000U,
                                         0x03100000U));
    if (!minigl_rix_backend_add_triangle(backend, a, b, c)) {
        fprintf(stderr, "tile draw %ux%u filter %04x/%04x wrap %04x/%04x base %u bias %f "
                "refused at stage %u: (%f,%f %f,%f %f) (%f,%f %f,%f %f) (%f,%f %f,%f %f)\n",
                1U << test->width_log2, 1U << test->height_log2, test->min_filter,
                test->mag_filter, test->wrap_s, test->wrap_t, test->base_level,
                (double)test->bias, backend->reject_stage, (double)a->x, (double)a->y,
                (double)a->s, (double)a->t, (double)(1.0f / a->reciprocal_w), (double)b->x,
                (double)b->y, (double)b->s, (double)b->t, (double)(1.0f / b->reciprocal_w),
                (double)c->x, (double)c->y, (double)c->s, (double)c->t,
                (double)(1.0f / c->reciprocal_w));
        assert(0);
    }
    if (g_tile_reduced_allowed && !backend->ops[backend->draw_first_op].tiled) {
        ++g_tile_reduced;
        check_samples_texture(backend);
        minigl_rix_backend_abort_draw(backend);
        return;
    }
    if (backend->draw_submitted) {
        /* Part of it left the buffer this checks. */
        assert(g_tile_submitted_allowed);
        ++g_tile_submitted;
        check_samples_texture(backend);
        minigl_rix_backend_abort_draw(backend);
        return;
    }
    for (y = 0; y < TILE_HEIGHT; ++y)
        for (x = 0; x < TILE_WIDTH; ++x) {
            int covered = 0, expected = descriptor_covers(&whole, x, y);
            size_t op_index;

            for (op_index = backend->draw_first_op; op_index < backend->op_count; ++op_index) {
                const MiniGLRixRecordedOp *op = &backend->ops[op_index];
                const MiniGLRixTexture *tile;
                size_t index;

                for (index = 0U; index < op->triangle_count; ++index) {
                    const RixTriangle *piece = &backend->triangles[op->first_triangle + index];
                    struct tile_read want, got;
                    double s, t, s1, t1, q, q1, step;
                    unsigned r, k, axis;
                    int ok;

                    if (!descriptor_covers(piece, x, y))
                        continue;
                    ++covered;
                    assert(op->tiled && op->texture_slot < MINIGL_RIX_MAX_TEXTURES);
                    tile = &backend->textures[op->texture_slot];
                    assert(tile->valid == MINIGL_RIX_TEXTURE_TILE &&
                           tile->incarnation == op->texture_incarnation);
                    /* The ideal TMU. */
                    tile_ideal(&planes, x, y, &s, &t);
                    tile_ideal(&planes, x + 1, y + 1, &s1, &t1);
                    /* A neighbour beyond the horizon makes no texel step. */
                    if (planes.q[0] * (x + 1) + planes.q[1] * (y + 1) + planes.q[2] <= 0.0) {
                        ++skipped;
                        continue;
                    }
                    step = fmax(fabs(s - s1) * (1U << test->width_log2),
                                fabs(t - t1) * (1U << test->height_log2)) * scale;
                    ok = tile_select(step, mip, trilinear, (int)test->base_level,
                                     mip ? (int)largest : (int)test->base_level, &want.level,
                                     &want.second);
                    /* The tile. */
                    q = tile_piece(piece, 2U, x, y);
                    q1 = tile_piece(piece, 2U, x + 1, y + 1);
                    step = fmax(fabs(tile_piece(piece, 0U, x, y) / q -
                                     tile_piece(piece, 0U, x + 1, y + 1) / q1) * tile->width,
                                fabs(tile_piece(piece, 1U, x, y) / q -
                                     tile_piece(piece, 1U, x + 1, y + 1) / q1) * tile->height) *
                           ldexp(op->lod[0].mantissa / 128.0, op->lod[0].exponent);
                    ok = ok && tile_select(step, op->lod[0].enable, op->lod[0].trilinear,
                                           op->lod[0].min_level, op->lod[0].max_level,
                                           &got.level, &got.second);
                    if (!ok) {
                        ++skipped;
                        ++skipped_level;
                        continue;
                    }
                    got.level += tile->tile_level;
                    if (got.level != want.level || got.second != want.second) {
                        fprintf(stderr, "tile sample %d,%d: level %d+%d, ideal %d+%d (tile %u)\n",
                                x, y, got.level, got.second, want.level, want.second,
                                (unsigned)tile->tile_level);
                        assert(0);
                    }
                    for (k = (unsigned)want.level; k <= (unsigned)(want.level + want.second); ++k) {
                        unsigned app_w = tile_case_side(test->width_log2, test->width, k);
                        unsigned app_h = tile_case_side(test->height_log2, test->height, k);
                        unsigned tile_w, tile_h, ts, tt;
                        int from_s = 0, from_t = 0;

                        r = k - tile->tile_level;
                        tile_w = (unsigned)tile->width >> r;
                        tile_h = (unsigned)tile->height >> r;
                        tile_w = tile_w != 0U ? tile_w : 1U;
                        tile_h = tile_h != 0U ? tile_h : 1U;
                        if ((tile->tile_axes & MINIGL_RIX_TILE_WINDOW_S) != 0U)
                            from_s = ((int)(int16_t)tile->tile_x * 128) / (1 << r);
                        if ((tile->tile_axes & MINIGL_RIX_TILE_WINDOW_T) != 0U)
                            from_t = ((int)(int16_t)tile->tile_y * 128) / (1 << r);
                        ok = tile_texels(s, app_w, linear, test->wrap_s == GL_REPEAT, want.s) &&
                             tile_texels(t, app_h, linear, test->wrap_t == GL_REPEAT, want.t) &&
                             tile_texels(tile_piece(piece, 0U, x, y) / q, tile_w, linear,
                                         op->wrap_s == GL_REPEAT, got.s) &&
                             tile_texels(tile_piece(piece, 1U, x, y) / q, tile_h, linear,
                                         op->wrap_t == GL_REPEAT, got.t);
                        if (!ok) {
                            ++skipped;
                            break;
                        }
                        for (axis = 0U; axis < 2U; ++axis) {
                            unsigned app_s = tile_source(from_s + got.s[axis], app_w,
                                                         tile->tile_axes & MINIGL_RIX_TILE_CLAMP_S);
                            unsigned app_t = tile_source(from_t + got.t[axis], app_h,
                                                         tile->tile_axes & MINIGL_RIX_TILE_CLAMP_T);
                            uint32_t offset = rix_texture_mip_offset(tile->width_log2,
                                                                     tile->height_log2, (uint8_t)r);
                            const uint8_t *stored;

                            if ((int)app_s != want.s[axis] || (int)app_t != want.t[axis]) {
                                fprintf(stderr, "tile sample %d,%d level %u: texel %u,%u, "
                                        "ideal %d,%d (tile %u %u,%u)\n", x, y, k, app_s, app_t,
                                        want.s[axis], want.t[axis], (unsigned)tile->tile_level,
                                        (unsigned)tile->tile_x, (unsigned)tile->tile_y);
                                assert(0);
                            }
                            ts = (unsigned)got.s[axis];
                            tt = (unsigned)got.t[axis];
                            assert(((tile->levels >> r) & 1U) != 0U);
                            stored = backend->platform.texture_memory +
                                     (size_t)tile->first_page * MINIGL_RIX_TEXTURE_PAGE_BYTES +
                                     ((size_t)offset + (size_t)tt * tile_w + ts) * 2U;
                            assert((uint16_t)(stored[0] | stored[1] << 8U) ==
                                   rgb565(g_tile_image[k][(size_t)app_t * app_w + app_s]));
                        }
                        ++compared;
                    }
                }
                for (i = 0U; i < seen_count && seen[i] != op->texture_slot; ++i)
                    ;
                if (i == seen_count && seen_count < 64U && op->triangle_count != 0U)
                    seen[seen_count++] = op->texture_slot;
            }
            if (covered > 1 || covered != expected) {
                fprintf(stderr, "tile triangle: sample %d,%d covered %d times, whole %d "
                        "(whole box %08x..%08x)\n", x, y, covered, expected,
                        (unsigned)whole.words[RIX_WORD_BB_START],
                        (unsigned)whole.words[RIX_WORD_BB_END]);
                assert(0);
            }
        }
    if (!(compared > 0U && skipped * 20U <= compared + skipped)) {
        /* A random affine triangle can sit on a level threshold throughout. */
        fprintf(stderr, "tile draw %ux%u filter %04x base %u: %u compared, %u skipped "
                "(%u at a level threshold)\n", 1U << test->width_log2,
                1U << test->height_log2, test->min_filter, test->base_level, compared, skipped,
                skipped_level);
        assert(g_tile_submitted_allowed);
        ++g_tile_submitted;
    }
    *pieces = (unsigned)(backend->triangle_count -
                         backend->ops[backend->draw_first_op].first_triangle);
    *tiles = seen_count;
    minigl_rix_backend_abort_draw(backend);
}

static MiniGLRixVertex tile_vertex(float x, float y, float s, float t, float w)
{
    MiniGLRixVertex value = vertex(x, y, 0xffffffffU);

    value.reciprocal_w = 1.0f / w;
    value.s = s;
    value.t = t;
    return value;
}

/* A quad from (x0, y0) to (x1, y1) with texture coordinates s0..s1 by
 * t0..t1, as its two triangles. */
static void check_tile_quad(MiniGLRixBackend *backend, const struct tile_case *test, float x0,
                            float y0, float x1, float y1, float s0, float t0, float s1, float t1,
                            unsigned *pieces, unsigned *tiles)
{
    MiniGLRixVertex a = tile_vertex(x0, y0, s0, t0, 1.0f);
    MiniGLRixVertex b = tile_vertex(x1, y0, s1, t0, 1.0f);
    MiniGLRixVertex c = tile_vertex(x1, y1, s1, t1, 1.0f);
    MiniGLRixVertex d = tile_vertex(x0, y1, s0, t1, 1.0f);
    unsigned p0, p1, t0n, t1n;

    check_tile_triangle(backend, test, &a, &b, &c, &p0, &t0n);
    check_tile_triangle(backend, test, &a, &c, &d, &p1, &t1n);
    *pieces = p0 + p1;
    *tiles = t0n > t1n ? t0n : t1n;
}

/* ComputeRecip.v, MS=18: quadratic seed and two truncated Newton steps.
 * An ideal division misses the one-bit error at powers of two. */
static int64_t affine_reciprocal(int64_t d)
{
    int64_t r = ((((43507 * d >> 18) - 48561) * d >> 18) + 17546) * 16;
    unsigned i;

    for (i = 0U; i < 2U; ++i)
        r = (r * (262144 + ((-r * d) >> 16))) >> 17;
    return r >> 1;
}

/* The texel unit 0 reads at descriptor sample (x, y) on a 256-texel axis.
 * Step the rounded S3.28 planes, then truncate the normalized operands as
 * AttributePerspectiveCorrectionX does before the final multiply. */
static int affine_texel(const RixTriangle *t, unsigned axis, int x, int y, int repeat)
{
    uint32_t start = t->words[RIX_WORD_BB_START];
    int64_t value[2], q;
    int64_t reciprocal, texel;
    unsigned i, k = 0U;

    for (i = 0U; i < 2U; ++i) {
        unsigned component = i == 0U ? axis : 2U;
        float a, dx, dy;

        memcpy(&a, &t->words[RIX_WORD_TEXTURE + component], sizeof(a));
        memcpy(&dx, &t->words[RIX_WORD_TEXTURE_X + component], sizeof(dx));
        memcpy(&dy, &t->words[RIX_WORD_TEXTURE_Y + component], sizeof(dy));
        value[i] = llround((double)a * 0x1p28) +
                   (x - (int)(start & 0xffffU)) * llround((double)dx * 0x1p28) +
                   (y - (int)(start >> 16)) * llround((double)dy * 0x1p28);
    }
    q = value[1];
    assert(value[0] >= 0 && q > 0 && q < (INT64_C(1) << 31));
    while ((q << k) < (INT64_C(1) << 30))
        ++k;
    reciprocal = affine_reciprocal((q << k) >> 14);
    texel = (((value[0] << k) >> 19) * reciprocal) >> 19;
    if (repeat)
        return (int)(texel & 255);
    return texel > 255 ? 255 : (int)texel;
}

/* A 248 x 192 area of a 256 x 256 texture drawn nearest on a 320 x 180 affine
 * quad, as a scaled video frame is: every pixel, those on the seam of the two
 * triangles included, reads the texel under its centre.  A centre comes within
 * 1/80 texel of a texel edge, closer than the 1/32-pixel snap of the
 * half-pixel vertex shift would leave the texture planes. */
static void test_scaled_nearest_quad_samples_pixel_centres(void)
{
    static const struct {
        int width, height, left, bottom, mirrored;
        float t_offset;
        int pixels, first, texels;
    } targets[] = {
        { 320, 180, 0, 0, 0, 1.0f / 8192.0f, 320, 0, 248 },  /* stream probe */
        { 640, 480, 320, 180, 0, 0.0f, 320, 0, 248 },         /* exact ties */
        { 320, 180, 0, 0, 1, 0.0f, 320, 0, 248 },
        { 320, 180, -17, -11, 1, 0.0f, 320, 0, 248 },         /* clipped */
        { 1536, 180, 0, 0, 0, 0.0f, 1536, 254, 1 },           /* one column */
        /* At x=1316 the centre is 1/3072 texel short of the sixth boundary.
         * Accumulated gradient error must not advance the sample. */
        { 1536, 180, 0, 0, 0, 0.0f, 1536, 0, 7 },
        { 1536, 180, 0, 0, 1, 0.0f, 1536, 249, 7 },
        /* Rounding the mirrored origin up to 4.0 wraps the first pixel. */
        { 2016, 180, 0, 0, 1, 0.0f, 2016, 255, 1 },
        { 2016, 180, 0, 0, 0, 0.0f, 2016, 255, 1 }
    };
    static struct model model;
    MiniGLRixBackend backend;
    size_t n;
    int repeat;

    for (repeat = 0; repeat <= 1; ++repeat)
    for (n = 0U; n < sizeof(targets) / sizeof(targets[0]); ++n) {
        const unsigned wrap = repeat ? 0x2901U : 0x812fU;
        const struct tile_case test = { 8U, 8U, GL_NEAREST, GL_NEAREST, wrap, wrap,
                                        0.0f, 0U, 0U, 0U };
        int width = targets[n].width, height = targets[n].height;
        int left = targets[n].left, bottom = targets[n].bottom;
        int pixels = targets[n].pixels, first = targets[n].first, texels = targets[n].texels;
        /* Vertices are in screen rows, y down. */
        float x0 = (float)left, x1 = (float)(left + pixels);
        float y0 = (float)(height - bottom), y1 = (float)(height - bottom - 180);
        float s0 = first / 256.0f, s1 = (first + texels) / 256.0f;
        float t0 = targets[n].t_offset, t1 = t0 + 192.0f / 256.0f;
        MiniGLRixVertex a = tile_vertex(x0, y0, s0, t0, 1.0f);
        MiniGLRixVertex b = tile_vertex(x1, y0, s1, t0, 1.0f);
        MiniGLRixVertex c = tile_vertex(x1, y1, s1, t1, 1.0f);
        MiniGLRixVertex d = tile_vertex(x0, y1, s0, t1, 1.0f);
        unsigned wrong = 0U;
        int x, y;

        tile_backend(&backend, &model, 0U);
        tile_upload(&backend, &test);
        tile_state(&backend, &test);
        assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_NONE);
        assert(minigl_rix_backend_begin_draw(&backend, (uint16_t)width, (uint16_t)height,
                                             0x03000000U, 0x03100000U));
        if (targets[n].mirrored) {
            a.s = d.s = s1;
            b.s = c.s = s0;
            a.t = b.t = t1;
            c.t = d.t = t0;
        }
        assert(minigl_rix_backend_add_triangle(&backend, &a, &b, &c));
        assert(minigl_rix_backend_add_triangle(&backend, &a, &c, &d));
        assert(!backend.draw_submitted);
        /* Descriptor rows count up from the bottom, as GL's do. */
        for (y = 0; y < height; ++y)
            for (x = 0; x < width; ++x) {
                int lx = x - left, ly = y - bottom;
                int inside = lx >= 0 && lx < pixels && ly >= 0 && ly < 180;
                int covered = 0;
                size_t index;

                if (targets[n].mirrored) {
                    lx = pixels - 1 - lx;
                    ly = 179 - ly;
                }
                for (index = 0U; index < backend.triangle_count; ++index) {
                    const RixTriangle *piece = &backend.triangles[index];
                    int s, t, want_s, want_t;

                    if (!descriptor_covers(piece, x, y))
                        continue;
                    ++covered;
                    if (!inside)
                        continue;
                    s = affine_texel(piece, 0U, x, y, repeat);
                    t = affine_texel(piece, 1U, x, y, repeat);
                    want_s = first + (2 * lx + 1) * texels / (2 * pixels);
                    want_t = (2 * ly + 1) * 192 / (2 * 180);
                    if ((s != want_s || t != want_t) && wrong++ == 0U)
                        fprintf(stderr, "scaled nearest %dx%d: pixel %d,%d reads %d,%d, "
                                "centre is over %d,%d\n", width, height, x, y, s, t,
                                want_s, want_t);
                }
                if (covered != inside) {
                    fprintf(stderr, "scaled nearest %dx%d: pixel %d,%d covered %d times\n",
                            width, height, x, y, covered);
                    assert(0);
                }
            }
        if (wrong != 0U) {
            fprintf(stderr, "scaled nearest %dx%d: %u wrong pixels\n", width, height, wrong);
            assert(0);
        }
        minigl_rix_backend_abort_draw(&backend);
    }
}

/* GLBench 1.0's tex.wide: a band of single texels of a 1024 to 4096 x 256
 * texture drawn 1:1 is read texel for texel, from tiles, not from the image
 * averaged down to 256. */
static void test_wide_texture_drawn_one_to_one(void)
{
    static struct model model;
    MiniGLRixBackend backend;
    unsigned log2, pieces, tiles;

    for (log2 = 10U; log2 <= 12U; ++log2) {
        struct tile_case test = { log2, 8U, GL_NEAREST, GL_NEAREST, 0x2900U, 0x2900U, 0.0f, 0U, 0U, 0U };
        float size = (float)(1U << log2);

        tile_backend(&backend, &model, 0U);
        tile_upload(&backend, &test);
        tile_state(&backend, &test);
        assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_NONE);
        /* Texels 8..40 and the band's right end, as GLBench checks them. */
        check_tile_quad(&backend, &test, 0.0f, 0.0f, 32.0f, 64.0f, 8.0f / size, 0.0f,
                        40.0f / size, 0.25f, &pieces, &tiles);
        assert(pieces >= 2U && tiles == 1U);
        check_tile_quad(&backend, &test, 0.0f, 0.0f, 512.0f, 64.0f, (size * 0.625f - 472.0f) / size,
                        0.0f, (size * 0.625f + 40.0f) / size, 0.25f, &pieces, &tiles);
        assert(tiles >= 3U);
        /* 1280 pixels of a HUD across the whole width, in a 512-pixel view. */
        check_tile_quad(&backend, &test, -500.0f, 10.0f, 780.0f, 90.0f, 0.0f, 0.0f,
                        1280.0f / size, 80.0f / 256.0f, &pieces, &tiles);
        assert(tiles >= 3U);
    }
}

/* Repeating and clamped axes of a wide texture: across the seam of a repeat,
 * many repeats away, beyond both clamped edges, and minified without
 * mipmaps, with both filters. */
static void test_wide_texture_wraps(void)
{
    static struct model model;
    MiniGLRixBackend backend;
    unsigned filter, pieces, tiles;

    for (filter = 0U; filter < 2U; ++filter) {
        uint16_t f = filter != 0U ? GL_LINEAR : GL_NEAREST;
        struct tile_case repeat = { 11U, 5U, f, f, GL_REPEAT, GL_REPEAT, 0.0f, 0U, 0U, 0U };
        struct tile_case clamp = { 10U, 9U, f, f, 0x812fU, 0x2900U, 0.0f, 0U, 0U, 0U };

        tile_backend(&backend, &model, 0U);
        tile_upload(&backend, &repeat);
        tile_state(&backend, &repeat);
        check_tile_quad(&backend, &repeat, 0.0f, 0.0f, 512.0f, 128.0f, 0.9037f, -0.3011f, 1.1019f,
                        3.7027f, &pieces, &tiles);
        assert(tiles >= 2U);
        check_tile_quad(&backend, &repeat, 0.0f, 0.0f, 128.0f, 128.0f, 1000.2031f, -77.0173f,
                        1000.3017f, -76.0091f, &pieces, &tiles);
        check_tile_quad(&backend, &repeat, 3.0f, 5.0f, 120.0f, 100.0f, -2.6013f, 0.0071f, 0.4019f,
                        1.0137f, &pieces, &tiles);

        tile_backend(&backend, &model, 0U);
        tile_upload(&backend, &clamp);
        tile_state(&backend, &clamp);
        check_tile_quad(&backend, &clamp, 0.0f, 0.0f, 512.0f, 128.0f, -3.013f, -2.517f, 4.031f,
                        3.509f, &pieces, &tiles);
        check_tile_quad(&backend, &clamp, 0.0f, 0.0f, 128.0f, 128.0f, -40.0f, 0.1013f, -20.0f, 0.2031f,
                        &pieces, &tiles);
        check_tile_quad(&backend, &clamp, 0.0f, 0.0f, 512.0f, 128.0f, 0.1031f, 0.2017f, 0.9013f,
                        0.7029f, &pieces, &tiles);
    }
}

static float tile_random(uint32_t *seed, float range);

/* Textures whose sides are not powers of two, above 256: drawn from tiles at
 * their own size.  One texel a pixel reads the texel defined at every
 * position, the last row and column included; repeats cross the seam, clamps
 * reach beyond both edges, and a short side is held whole. */
static void test_npot_textures_read_texel_for_texel(void)
{
    static const unsigned sizes[][2] = {
        { 640U, 480U }, { 1024U, 960U }, { 300U, 200U }, { 1000U, 257U }, { 3000U, 7U },
        { 257U, 129U },
    };
    static const uint16_t wraps[] = { 0x812fU, 0x2900U, GL_REPEAT };
    static struct model model;
    MiniGLRixBackend backend;
    unsigned z, f, pieces, tiles;

    for (z = 0U; z < sizeof(sizes) / sizeof(sizes[0]); ++z)
        for (f = 0U; f < 6U; ++f) {
            const uint16_t filter = f < 3U ? GL_NEAREST : GL_LINEAR;
            const unsigned w = sizes[z][0], h = sizes[z][1];
            struct tile_case test = { 0U, 0U, filter, filter, wraps[f % 3U], wraps[f % 3U],
                                      0.0f, 0U, w, h };
            const float fw = (float)w, fh = (float)h;
            const float qw = w < 512U ? fw : 512.0f, qh = h < 128U ? fh : 128.0f;
            /* Linear taps at one texel a pixel sit on texel centres, where
             * the weight of the second is 0 and either may be named: move a
             * quarter texel off them. */
            const float os = filter == GL_LINEAR ? 0.25f / fw : 0.0f;
            const float ot = filter == GL_LINEAR ? 0.25f / fh : 0.0f;

            while ((1U << test.width_log2) < w)
                ++test.width_log2;
            while ((1U << test.height_log2) < h)
                ++test.height_log2;
            tile_backend(&backend, &model, 0U);
            tile_upload(&backend, &test);
            tile_state(&backend, &test);
            assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_NONE);
            /* One texel a pixel: the first and the last corner. */
            check_tile_quad(&backend, &test, 0.0f, 0.0f, qw, qh, os, ot, qw / fw + os,
                            qh / fh + ot, &pieces, &tiles);
            check_tile_quad(&backend, &test, 0.0f, 0.0f, qw, qh, (fw - qw) / fw + os,
                            (fh - qh) / fh + ot, 1.0f + os, 1.0f + ot, &pieces, &tiles);
            /* Across both edges and, repeating, across the seam. */
            check_tile_quad(&backend, &test, 3.0f, 5.0f, 259.0f, 101.0f, -37.3f / fw,
                            -11.7f / fh, 218.7f / fw, 84.3f / fh, &pieces, &tiles);
            check_tile_quad(&backend, &test, 0.0f, 0.0f, 96.0f, 96.0f, (fw - 50.3f) / fw,
                            (fh - 40.7f) / fh, (fw + 45.7f) / fw, (fh + 55.3f) / fh, &pieces,
                            &tiles);
        }
}

/* Random affine and perspective triangles of non-power-of-two textures, and a
 * base level other than 0 without mipmaps. */
static void test_npot_random_triangles(void)
{
    static const uint16_t wraps[] = { GL_REPEAT, 0x2900U, 0x812fU };
    static const unsigned sizes[][2] = {
        { 640U, 360U }, { 333U, 1001U }, { 1280U, 64U }, { 100U, 700U },
    };
    static struct model model;
    MiniGLRixBackend backend;
    uint32_t seed = 0x50f7ab1eU;
    unsigned n, i, pieces, tiles;

    g_tile_submitted_allowed = 1;
    g_tile_submitted = 0U;
    g_tile_reduced_allowed = 1;
    g_tile_reduced = 0U;
    for (n = 0U; n < 48U; ++n) {
        const unsigned z = n % 4U, w = sizes[z][0], h = sizes[z][1];
        const uint16_t filter = (n / 4U) % 2U != 0U ? GL_LINEAR : GL_NEAREST;
        struct tile_case test = { 0U, 0U, filter, filter, wraps[n % 3U], wraps[(n / 3U) % 3U],
                                  0.0f, n % 8U == 7U ? 1U : 0U, w, h };
        MiniGLRixVertex v[3];
        const float span_s = fminf(160.0f / (float)w, 3.0f);
        const float span_t = fminf(160.0f / (float)h, 3.0f);

        while ((1U << test.width_log2) < w)
            ++test.width_log2;
        while ((1U << test.height_log2) < h)
            ++test.height_log2;
        tile_backend(&backend, &model, RIX_DRV_TEXTURE_CAP_LOD);
        tile_upload(&backend, &test);
        tile_state(&backend, &test);
        for (i = 0U; i < 3U; ++i) {
            const float vw = (n & 1U) != 0U ? 1.0f + tile_random(&seed, 6.0f) : 1.0f;
            const float vt = tile_random(&seed, span_t) - 0.5f * span_t + 0.5f;
            const float vs = tile_random(&seed, span_s) - 0.5f * span_s + 0.5f;
            const float vy = tile_random(&seed, 160.0f) - 16.0f;
            const float vx = tile_random(&seed, 160.0f) - 16.0f;

            v[i] = tile_vertex(vx, vy, vs, vt, vw);
        }
        if (fabsf((v[1].x - v[0].x) * (v[2].y - v[0].y) - (v[2].x - v[0].x) * (v[1].y - v[0].y)) <
            20.0f)
            continue;
        check_tile_triangle(&backend, &test, &v[0], &v[1], &v[2], &pieces, &tiles);
    }
    g_tile_submitted_allowed = 0;
    g_tile_reduced_allowed = 0;
    assert(g_tile_submitted <= 5U);
    assert(g_tile_reduced <= 24U);
}

/* New texels for [x, x + w) x [y, y + h) of level `level` of the image of the
 * tile case, sent to RasterIX as glTexSubImage2D does. */
static void tile_update(MiniGLRixBackend *backend, unsigned level, unsigned x, unsigned y,
                        unsigned w, unsigned h, uint32_t seed)
{
    const unsigned width = g_tile_width[level], height = g_tile_height[level];
    uint32_t *image = g_tile_store + (g_tile_image[level] - g_tile_store);
    unsigned i, j;

    assert(x + w <= width && y + h <= height);
    for (j = y; j < y + h; ++j)
        for (i = x; i < x + w; ++i)
            image[j * width + i] = tile_colour(level + seed, i, j);
    assert(minigl_rix_backend_subimage_texture(backend, 1U, (uint16_t)level, (uint16_t)x,
                                               (uint16_t)y, (uint16_t)w, (uint16_t)h, image,
                                               (uint16_t)width, (uint16_t)height));
}

/* Tiles follow sub-images: whatever a draw reads afterwards is the new image,
 * a recorded draw keeps the tiles it was recorded with, and an update costs
 * its rectangle.  Rectangles in the middle, on the last row and column,
 * across several tiles and the whole level; power-of-two and other sizes, the
 * wrap seam, clamped windows and levels other than 0. */
static void test_tiles_take_sub_images(void)
{
    static const struct {
        unsigned width, height;
        uint16_t filter, wrap;
        int mipmapped;
    } cases[] = {
        { 1024U, 512U, GL_NEAREST, 0x812fU, 0 },
        { 1024U, 1024U, GL_LINEAR_MIPMAP_LINEAR, GL_REPEAT, 1 },
        { 640U, 480U, GL_NEAREST, 0x812fU, 0 },
        { 600U, 200U, GL_LINEAR, GL_REPEAT, 0 },
        { 300U, 1000U, GL_NEAREST, GL_REPEAT, 0 },
        { 1000U, 40U, GL_NEAREST, 0x2900U, 0 },
    };
    static struct model model;
    static uint8_t kept[64U * 256U * 256U * 2U];
    MiniGLRixBackend backend;
    unsigned n, i, pass, pieces, tiles;

    for (n = 0U; n < sizeof(cases) / sizeof(cases[0]); ++n) {
        const unsigned w = cases[n].width, h = cases[n].height;
        const int npot = (w & (w - 1U)) != 0U || (h & (h - 1U)) != 0U;
        struct tile_case test = { 0U, 0U, cases[n].filter,
                                  cases[n].filter == GL_NEAREST ? GL_NEAREST : GL_LINEAR,
                                  cases[n].wrap, cases[n].wrap, 0.0f, 0U,
                                  npot ? w : 0U, npot ? h : 0U };
        const unsigned rects[][5] = {
            /* level, x, y, width, height */
            { 0U, w / 3U, h / 5U, 32U, h < 32U ? h : 32U },
            { 0U, w - 7U, h - 5U, 7U, 5U },
            { 0U, 0U, 0U, 1U, 1U },
            { 0U, w / 4U, 0U, w / 2U, h },
            { cases[n].mipmapped ? 1U : 0U, 100U, 3U, 61U, 29U },
            { cases[n].mipmapped ? 3U : 0U, 0U, 1U, 9U, 7U },
            { 0U, 0U, 0U, w, h },
        };
        /* The whole texture, and across both edges. */
        const float t0 = -0.11f, t1 = 1.13f;

        while ((1U << test.width_log2) < w)
            ++test.width_log2;
        while ((1U << test.height_log2) < h)
            ++test.height_log2;
        tile_backend(&backend, &model,
                     RIX_DRV_TEXTURE_CAP_LOD | RIX_DRV_TEXTURE_CAP_TRILINEAR);
        tile_upload(&backend, &test);
        tile_state(&backend, &test);
        check_tile_quad(&backend, &test, 0.0f, 0.0f, 512.0f, 128.0f, t0, t0, t1, t1, &pieces,
                        &tiles);
        for (pass = 0U; pass < 2U; ++pass)
            for (i = 0U; i < sizeof(rects) / sizeof(rects[0]); ++i) {
                uint8_t pinned[MINIGL_RIX_MAX_TEXTURES] = { 0 };
                size_t used = 0U, at, index;
                uint64_t examined;

                if (pass == 1U) {
                    /* A recorded draw samples the tiles during the update. */
                    MiniGLRixVertex a = tile_vertex(0.0f, 0.0f, 0.0f, 0.0f, 1.0f);
                    MiniGLRixVertex b = tile_vertex(500.0f, 0.0f, 1.0f, 0.0f, 1.0f);
                    MiniGLRixVertex c = tile_vertex(0.0f, 120.0f, 0.0f, 1.0f, 1.0f);

                    assert(minigl_rix_backend_begin_draw(&backend, TILE_WIDTH, TILE_HEIGHT,
                                                         0x03000000U, 0x03100000U));
                    assert(minigl_rix_backend_add_triangle(&backend, &a, &b, &c));
                    assert(minigl_rix_backend_end_draw(&backend, 0x03000000U, 0x03100000U));
                }
                for (index = 0U; index < MINIGL_RIX_MAX_TEXTURES; ++index) {
                    const MiniGLRixTexture *t = &backend.textures[index];
                    const size_t bytes = (size_t)t->page_count * MINIGL_RIX_TEXTURE_PAGE_BYTES;

                    if (t->valid != MINIGL_RIX_TEXTURE_TILE || t->pin_count == 0U)
                        continue;
                    assert(used + bytes <= sizeof(kept));
                    pinned[index] = 1U;
                    memcpy(kept + used, backend.platform.texture_memory +
                           (size_t)t->first_page * MINIGL_RIX_TEXTURE_PAGE_BYTES, bytes);
                    used += bytes;
                }
                assert((used != 0U) == (pass == 1U));
                memset(&minigl_rix_work, 0, sizeof(minigl_rix_work));
                tile_update(&backend, rects[i][0], rects[i][1], rects[i][2], rects[i][3],
                            rects[i][4], 100U * pass + i + 1U);
                examined = minigl_rix_work.texels_examined;
                assert(examined <= (uint64_t)rects[i][3] * rects[i][4]);
                assert(minigl_rix_work.texels_resampled == 0U);
                for (at = 0U, index = 0U; index < MINIGL_RIX_MAX_TEXTURES; ++index) {
                    const MiniGLRixTexture *t = &backend.textures[index];
                    size_t bytes;

                    if (!pinned[index])
                        continue;
                    bytes = (size_t)t->page_count * MINIGL_RIX_TEXTURE_PAGE_BYTES;
                    assert(t->valid == MINIGL_RIX_TEXTURE_TILE && t->pin_count != 0U);
                    assert(memcmp(kept + at, backend.platform.texture_memory +
                                  (size_t)t->first_page * MINIGL_RIX_TEXTURE_PAGE_BYTES,
                                  bytes) == 0);
                    at += bytes;
                }
                /* Checks every texel read against the image as it is now. */
                check_tile_quad(&backend, &test, 0.0f, 0.0f, 512.0f, 128.0f, t0, t0, t1, t1,
                                &pieces, &tiles);
                assert(minigl_rix_backend_drain(&backend));
            }
    }
}

static const MiniGLRixTexture *entry_of(const MiniGLRixBackend *backend, uint32_t id,
                                        uint8_t valid)
{
    size_t index;

    for (index = 0U; index < MINIGL_RIX_MAX_TEXTURES; ++index) {
        const MiniGLRixTexture *t = &backend->textures[index];

        if (t->valid == valid && t->id == id && !t->deleted)
            return t;
    }
    return NULL;
}

static const uint8_t *entry_pages(const MiniGLRixBackend *backend, const MiniGLRixTexture *t)
{
    return backend->platform.texture_memory +
           (size_t)t->first_page * MINIGL_RIX_TEXTURE_PAGE_BYTES;
}

/* Uploads levels 0..levels-1 of the current images to texture 1, or to face 2
 * of cube 1. */
static void reduced_upload(MiniGLRixBackend *backend, unsigned levels, int cube)
{
    unsigned level;

    for (level = 0U; level < levels; ++level)
        assert(cube ?
               minigl_rix_backend_upload_face(backend, 1U, 2U, (uint16_t)level,
                                              g_tile_image[level], g_tile_width[level],
                                              g_tile_height[level], ZZ9K_MGL_TEX_INTERNAL_RGB) :
               minigl_rix_backend_upload_texture(backend, 1U, (uint16_t)level,
                                                 g_tile_image[level], g_tile_width[level],
                                                 g_tile_height[level],
                                                 ZZ9K_MGL_TEX_INTERNAL_RGB));
}

/* A reduced image (a size above 256 or not a power of two) is only marked by
 * its updates and caught up when a draw reads it: many updates cost one pass
 * of at most the level, and the pages are those of a fresh upload. */
static void test_reduced_images_catch_up(void)
{
    static const struct {
        unsigned width, height, levels;
        int cube;
    } cases[] = {
        { 200U, 100U, 1U, 0 }, { 200U, 100U, 7U, 0 }, { 640U, 360U, 1U, 0 },
        { 300U, 40U, 4U, 0 },  { 100U, 100U, 1U, 1 }, { 512U, 512U, 3U, 1 },
    };
    static struct model model;
    static uint8_t caught_up[256U * 256U * 4U];
    MiniGLRixBackend backend;
    uint32_t seed = 0x1234abcdU;
    unsigned n, i, level, pages;

    for (n = 0U; n < sizeof(cases) / sizeof(cases[0]); ++n) {
        const uint8_t valid = cases[n].cube ? 4U : 1U;
        const MiniGLRixTexture *t;
        uint64_t stored = 0U, source = 0U;
        size_t used = 0U;

        memset(g_tile_image, 0, sizeof(g_tile_image));
        memset(g_face_image, 0, sizeof(g_face_image));
        for (level = 0U; level < cases[n].levels; ++level) {
            const unsigned w = tile_case_side(0U, cases[n].width, level);
            const unsigned h = tile_case_side(0U, cases[n].height, level);
            uint32_t *image = g_tile_store + used;

            for (i = 0U; i < w * h; ++i)
                image[i] = tile_colour(level, i % w, i / w);
            g_tile_image[level] = image;
            if (cases[n].cube)
                g_face_image[2][level] = image; /* the face reduced_upload sends */
            g_tile_width[level] = (uint16_t)w;
            g_tile_height[level] = (uint16_t)h;
            used += (size_t)w * h;
            source += (size_t)w * h;
        }
        memset(g_tile_pool, 0, sizeof(g_tile_pool));
        tile_backend(&backend, &model, 0U);
        reduced_upload(&backend, cases[n].levels, cases[n].cube);
        memset(&minigl_rix_work, 0, sizeof(minigl_rix_work));
        for (i = 0U; i < 40U; ++i) {
            unsigned x, y, w, h, width, height;
            uint32_t *image;

            level = i % cases[n].levels;
            width = g_tile_width[level];
            height = g_tile_height[level];
            w = 1U + (unsigned)tile_random(&seed, (float)(width < 16U ? width - 1U : 15U));
            h = 1U + (unsigned)tile_random(&seed, (float)(height < 16U ? height - 1U : 15U));
            x = i < 2U ? width - w : (unsigned)tile_random(&seed, (float)(width - w));
            y = i < 2U ? height - h : (unsigned)tile_random(&seed, (float)(height - h));
            image = g_tile_store + (g_tile_image[level] - g_tile_store);
            {
                unsigned u, v;

                for (v = y; v < y + h; ++v)
                    for (u = x; u < x + w; ++u)
                        image[v * width + u] = tile_colour(level + 20U + i, u, v);
            }
            if (width == 1U && height == 1U)
                continue;
            assert(cases[n].cube ?
                   minigl_rix_backend_subimage_face(&backend, 1U, 2U, (uint16_t)level,
                                                    (uint16_t)x, (uint16_t)y, (uint16_t)w,
                                                    (uint16_t)h, image, (uint16_t)width,
                                                    (uint16_t)height) :
                   minigl_rix_backend_subimage_texture(&backend, 1U, (uint16_t)level,
                                                       (uint16_t)x, (uint16_t)y, (uint16_t)w,
                                                       (uint16_t)h, image, (uint16_t)width,
                                                       (uint16_t)height));
        }
        assert(minigl_rix_work.texels_resampled == 0U);
        assert(minigl_rix_work.bytes_written == 0U);
        minigl_rix_backend_test_refresh(&backend);
        t = entry_of(&backend, 1U, valid);
        assert(t != NULL && t->dirty_levels == 0U);
        for (level = 0U; level < cases[n].levels; ++level)
            stored += (uint64_t)tile_case_side(0U, t->width, level) *
                      tile_case_side(0U, t->height, level);
        /* One pass, of the changed cells. */
        assert(minigl_rix_work.bytes_written <= stored * 2U);
        assert(minigl_rix_work.texels_resampled <= source + stored);
        pages = t->page_count;
        assert((size_t)pages * MINIGL_RIX_TEXTURE_PAGE_BYTES <= sizeof(caught_up));
        memcpy(caught_up, entry_pages(&backend, t),
               (size_t)pages * MINIGL_RIX_TEXTURE_PAGE_BYTES);

        memset(g_tile_pool, 0, sizeof(g_tile_pool));
        tile_backend(&backend, &model, 0U);
        reduced_upload(&backend, cases[n].levels, cases[n].cube);
        t = entry_of(&backend, 1U, valid);
        assert(t != NULL && t->page_count == pages);
        assert(memcmp(caught_up, entry_pages(&backend, t),
                      (size_t)pages * MINIGL_RIX_TEXTURE_PAGE_BYTES) == 0);
    }
}

/* An update between two draws with a reduced image on both units: the first
 * draw keeps the old pages, the second samples one caught-up copy on both. */
static void test_reduced_image_keeps_queued_draws(void)
{
    static struct model model;
    static uint8_t old_pages[256U * 256U * 4U];
    MiniGLRixBackend backend;
    ZZ9KMiniGLPacketSetState state = state16();
    MiniGLRixVertex a = tile_vertex(0.0f, 0.0f, 0.0f, 0.0f, 1.0f);
    MiniGLRixVertex b = tile_vertex(60.0f, 0.0f, 1.0f, 0.0f, 1.0f);
    MiniGLRixVertex c = tile_vertex(0.0f, 60.0f, 0.0f, 1.0f, 1.0f);
    const MiniGLRixRecordedOp *first, *second;
    const MiniGLRixTexture *t;
    unsigned i;
    size_t bytes;

    memset(g_tile_image, 0, sizeof(g_tile_image));
    for (i = 0U; i < 200U * 100U; ++i)
        g_tile_store[i] = tile_colour(0U, i % 200U, i / 200U);
    g_tile_image[0] = g_tile_store;
    g_tile_width[0] = 200U;
    g_tile_height[0] = 100U;
    tile_backend(&backend, &model, 0U);
    reduced_upload(&backend, 1U, 0);
    minigl_rix_backend_tex_params(&backend, 1U, GL_NEAREST, GL_NEAREST, GL_REPEAT, GL_REPEAT);
    minigl_rix_backend_bind_texture(&backend, 0U, 1U);
    minigl_rix_backend_bind_texture(&backend, 1U, 1U);
    state.enabled_flags = ZZ9K_MGL_STATE_TEXTURE_2D_0 | ZZ9K_MGL_STATE_TEXTURE_2D_1 |
                          ZZ9K_MGL_STATE_DEPTH_TEST | ZZ9K_MGL_STATE_DEPTH_WRITE;
    state.tex_env_mode[0] = state.tex_env_mode[1] = GL_MODULATE;
    state.depth_func = ZZ9K_MGL_WIRE_LEQUAL;
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_begin_draw(&backend, 64U, 64U, 0x03000000U, 0x03100000U));
    assert(minigl_rix_backend_add_triangle(&backend, &a, &b, &c));
    assert(minigl_rix_backend_end_draw(&backend, 0x03000000U, 0x03100000U));
    first = &backend.ops[backend.op_count - 1U];
    t = &backend.textures[first->texture_slot];
    bytes = (size_t)t->page_count * MINIGL_RIX_TEXTURE_PAGE_BYTES;
    assert(bytes <= sizeof(old_pages));
    memcpy(old_pages, entry_pages(&backend, t), bytes);
    memset(&minigl_rix_work, 0, sizeof(minigl_rix_work));
    tile_update(&backend, 0U, 0U, 0U, 200U, 50U, 7U);
    /* Only marked: the image the queued draw samples is not rewritten. */
    assert(minigl_rix_work.texels_resampled == 0U);
    assert(minigl_rix_backend_begin_draw(&backend, 64U, 64U, 0x03000000U, 0x03100000U));
    assert(minigl_rix_backend_add_triangle(&backend, &a, &b, &c));
    second = &backend.ops[backend.op_count - 1U];
    assert(second->texture_slot != first->texture_slot);
    assert(second->texture1_slot == second->texture_slot);
    assert(memcmp(old_pages, entry_pages(&backend, t), bytes) == 0);
    assert(memcmp(old_pages, entry_pages(&backend, &backend.textures[second->texture_slot]),
                  bytes) != 0);
    assert(backend.textures[second->texture_slot].dirty_levels == 0U);
    minigl_rix_backend_abort_draw(&backend);
    assert(minigl_rix_backend_drain(&backend));
}

/* What an update changes in a draw decision.  A texture defined opaque is
 * stored without alpha; an update that brings alpha sends a draw that reads
 * it to the CPU, and one that removes it again leaves it there (the summary
 * only grows until the whole level is written).  Power-of-two tiles, tiles
 * of another size, a reduced image and a plain one. */
static void test_alpha_updates_move_draws(void)
{
    static const unsigned sizes[][2] = {
        { 1024U, 512U }, { 640U, 480U }, { 200U, 100U }, { 64U, 64U },
    };
    static struct model model;
    MiniGLRixBackend backend;
    ZZ9KMiniGLPacketSetState state = state16();
    unsigned n, i;

    state.enabled_flags = ZZ9K_MGL_STATE_TEXTURE_2D_0 | ZZ9K_MGL_STATE_BLEND;
    state.blend_src = state.blend_src_alpha = ZZ9K_MGL_WIRE_SRC_ALPHA;
    state.blend_dst = state.blend_dst_alpha = ZZ9K_MGL_WIRE_ONE_MINUS_SRC_ALPHA;
    state.tex_env_mode[0] = GL_MODULATE;
    for (n = 0U; n < sizeof(sizes) / sizeof(sizes[0]); ++n) {
        const unsigned w = sizes[n][0], h = sizes[n][1];
        uint32_t clear = 0x11223300U, opaque = 0x112233ffU;

        memset(g_tile_image, 0, sizeof(g_tile_image));
        for (i = 0U; i < w * h; ++i)
            g_tile_store[i] = opaque;
        g_tile_image[0] = g_tile_store;
        g_tile_width[0] = (uint16_t)w;
        g_tile_height[0] = (uint16_t)h;
        tile_backend(&backend, &model, 0U);
        assert(minigl_rix_backend_upload_texture(&backend, 1U, 0U, g_tile_store, (uint16_t)w,
                                                  (uint16_t)h, 0U));
        minigl_rix_backend_tex_params(&backend, 1U, GL_NEAREST, GL_NEAREST, 0x812fU, 0x812fU);
        minigl_rix_backend_bind_texture(&backend, 0U, 1U);
        minigl_rix_backend_set_state(&backend, &state);
        assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_NONE);
        g_tile_store[w * h - 1U] = clear;
        assert(minigl_rix_backend_subimage_texture(&backend, 1U, 0U, (uint16_t)(w - 1U),
                                                    (uint16_t)(h - 1U), 1U, 1U, g_tile_store,
                                                    (uint16_t)w, (uint16_t)h));
        assert(minigl_rix_backend_eval_fallback(&backend) != ZZ9K_MGL_FALLBACK_NONE);
        g_tile_store[w * h - 1U] = opaque;
        assert(minigl_rix_backend_subimage_texture(&backend, 1U, 0U, (uint16_t)(w - 1U),
                                                    (uint16_t)(h - 1U), 1U, 1U, g_tile_store,
                                                    (uint16_t)w, (uint16_t)h));
        assert(minigl_rix_backend_eval_fallback(&backend) != ZZ9K_MGL_FALLBACK_NONE);
        assert(minigl_rix_backend_subimage_texture(&backend, 1U, 0U, 0U, 0U, (uint16_t)w,
                                                    (uint16_t)h, g_tile_store, (uint16_t)w,
                                                    (uint16_t)h));
        assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_NONE);
    }
}

/* Where a 640x480 texture is not drawn from tiles it is drawn as before:
 * mipmapped or on unit 1 from its reduced image; mirrored or clamped to the
 * border on the CPU. */
/* Draws the four-cornered shape `xy` with s 0..s1 by t 0..t1 on a 640x480
 * target, split on its first diagonal, and returns whether it took tiles;
 * both triangles must take the same side. */
static int choose_shape(MiniGLRixBackend *backend, const float (*xy)[2], float s1, float t1,
                        const float w[4])
{
    const float s[4] = { 0.0f, s1, s1, 0.0f }, t[4] = { 0.0f, 0.0f, t1, t1 };
    MiniGLRixVertex v[4];
    unsigned i;
    int tiled;

    for (i = 0U; i < 4U; ++i) {
        const float wi = w != NULL ? w[i] : 1.0f;

        v[i] = tile_vertex(xy[i][0], xy[i][1], s[i] * wi, t[i] * wi, wi);
    }
    assert(minigl_rix_backend_begin_draw(backend, 640U, 480U, 0x03000000U, 0x03100000U));
    assert(minigl_rix_backend_add_triangle(backend, &v[0], &v[1], &v[2]));
    tiled = backend->ops[backend->op_count - 1U].tiled;
    assert(minigl_rix_backend_add_triangle(backend, &v[0], &v[2], &v[3]));
    assert(backend->ops[backend->op_count - 1U].tiled == tiled);
    return tiled;
}

/* The rectangle (0, 0)-(x1, y1). */
static int choose_quad(MiniGLRixBackend *backend, float x1, float y1, float s1, float t1,
                       const float w[4])
{
    const float xy[4][2] = { { 0.0f, 0.0f }, { x1, 0.0f }, { x1, y1 }, { 0.0f, y1 } };

    return choose_shape(backend, xy, s1, t1, w);
}

static unsigned tile_count(const MiniGLRixBackend *backend)
{
    unsigned i, count = 0U;

    for (i = 0U; i < MINIGL_RIX_MAX_TEXTURES; ++i)
        count += backend->textures[i].valid == MINIGL_RIX_TEXTURE_TILE;
    return count;
}

/* A large non-power-of-two texture takes tiles where a draw shows it at about
 * its own size or larger, and its reduced image where it is shrunk past what
 * that image holds; neither way does a draw fall to the CPU.  A whole-level
 * update drops the stale tiles without writing them, and the reduced image is
 * reduced only for a draw that takes it. */
static void test_npot_draws_choose_their_image(void)
{
    static const struct {
        float x, y, repeat;
        int tiled;
        unsigned rectangles, tiles;
    } cases[] = {
        { 640.0f, 480.0f, 1.0f, 1, 16U, 12U },
        { 320.0f, 240.0f, 1.0f, 1, 16U, 12U },
        { 64.0f, 48.0f, 1.0f, 0, 0U, 0U },
        { 640.0f, 480.0f, 8.0f, 0, 0U, 0U },
    };
    static struct model model;
    MiniGLRixBackend backend;
    struct tile_case test = { 10U, 9U, GL_NEAREST, GL_NEAREST, GL_REPEAT, GL_REPEAT, 0.0f, 0U,
                              640U, 480U };
    uint32_t seed = 0x5eed1234U;
    unsigned n;

    for (n = 0U; n < sizeof(cases) / sizeof(cases[0]); ++n) {
        tile_backend(&backend, &model, 0U);
        test.wrap_s = test.wrap_t = cases[n].repeat > 1.0f ? GL_REPEAT : 0x812fU;
        tile_upload(&backend, &test);
        tile_state(&backend, &test);
        assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_NONE);
        assert(choose_quad(&backend, cases[n].x, cases[n].y, cases[n].repeat, cases[n].repeat,
                           NULL) == cases[n].tiled);
        assert(!backend.draw_submitted);
        assert(backend.tile_regions == cases[n].rectangles);
        assert(tile_count(&backend) == cases[n].tiles);
        minigl_rix_backend_abort_draw(&backend);
    }
    /* Flat quads in perspective: its two triangles agree (choose_quad). */
    for (n = 0U; n < 64U; ++n) {
        const float g = tile_random(&seed, 0.02f) - 0.008f, h = tile_random(&seed, 0.02f) - 0.008f;
        const float x1 = 40.0f + tile_random(&seed, 500.0f);
        const float y1 = 40.0f + tile_random(&seed, 400.0f);
        const float repeat = 0.25f + tile_random(&seed, 4.0f);
        const float q[4] = { 1.0f, 1.0f + g * x1, 1.0f + g * x1 + h * y1, 1.0f + h * y1 };
        float w[4];
        unsigned i;

        if (q[1] < 0.1f || q[2] < 0.1f || q[3] < 0.1f)
            continue;
        for (i = 0U; i < 4U; ++i)
            w[i] = 1.0f / q[i];
        tile_backend(&backend, &model, 0U);
        tile_upload(&backend, &test);
        tile_state(&backend, &test);
        (void)choose_quad(&backend, x1, y1, repeat, repeat, w);
        minigl_rix_backend_abort_draw(&backend);
    }
    /* A video frame: the whole level replaced, drawn 1:1, then shrunk. */
    test.wrap_s = test.wrap_t = 0x812fU;
    tile_backend(&backend, &model, 0U);
    tile_upload(&backend, &test);
    tile_state(&backend, &test);
    assert(choose_quad(&backend, 640.0f, 480.0f, 1.0f, 1.0f, NULL));
    assert(minigl_rix_backend_end_draw(&backend, 0x03000000U, 0x03100000U) &&
           minigl_rix_backend_drain(&backend));
    memset(&minigl_rix_work, 0, sizeof(minigl_rix_work));
    tile_update(&backend, 0U, 0U, 0U, 640U, 480U, 7U);
    assert(minigl_rix_work.bytes_written == 0U && minigl_rix_work.texels_resampled == 0U);
    assert(choose_quad(&backend, 640.0f, 480.0f, 1.0f, 1.0f, NULL));
    assert(minigl_rix_work.texels_resampled == 0U);
    assert(minigl_rix_work.tile_levels_filled == 12U);
    assert(minigl_rix_backend_end_draw(&backend, 0x03000000U, 0x03100000U) &&
           minigl_rix_backend_drain(&backend));
    memset(&minigl_rix_work, 0, sizeof(minigl_rix_work));
    assert(!choose_quad(&backend, 64.0f, 48.0f, 1.0f, 1.0f, NULL));
    assert(minigl_rix_work.texels_resampled == 640U * 480U &&
           minigl_rix_work.tile_levels_filled == 0U);
    minigl_rix_backend_abort_draw(&backend);
}

/* A parallelogram's two triangles map the texture alike, so they take the
 * same image even where the step is at the limit: a 640x480 texture about
 * 256.256 pixels wide, its bottom edge shifted a fraction of a pixel. */
static void test_npot_parallelograms_take_one_image(void)
{
    static const float shears[] = { 0.014f, 0.0137f, 0.0191f };
    static struct model model;
    MiniGLRixBackend backend;
    struct tile_case test = { 10U, 9U, GL_NEAREST, GL_NEAREST, 0x812fU, 0x812fU, 0.0f, 0U,
                              640U, 480U };
    unsigned i, k;

    tile_backend(&backend, &model, 0U);
    tile_upload(&backend, &test);
    tile_state(&backend, &test);
    for (i = 0U; i < sizeof(shears) / sizeof(shears[0]); ++i) {
        float x1 = 10.0f + 256.2545f;

        for (k = 0U; k < 120U; ++k) {
            const float d = shears[i];
            const float xy[4][2] = { { 10.0f, 10.0f }, { x1, 10.0f }, { x1 + d, 210.0f },
                                     { 10.0f + d, 210.0f } };

            (void)choose_shape(&backend, xy, 1.0f, 1.0f, NULL);
            minigl_rix_backend_abort_draw(&backend);
            x1 = nextafterf(x1, 1.0e9f);
        }
    }
}

/* A draw on its reduced image that outgrows the command buffer goes on with
 * that image. */
static void test_reduced_side_survives_a_flush(void)
{
    static struct model model;
    MiniGLRixBackend backend;
    struct tile_case test = { 10U, 9U, GL_NEAREST, GL_NEAREST, 0x812fU, 0x812fU, 0.0f, 0U,
                              640U, 480U };
    unsigned n, after = 0U;

    tile_backend(&backend, &model, 0U);
    tile_upload(&backend, &test);
    tile_state(&backend, &test);
    assert(minigl_rix_backend_begin_draw(&backend, 640U, 480U, 0x03000000U, 0x03100000U));
    for (n = 0U; after < 40U; ++n) {
        const float x = (float)(n % 9U) * 64.0f, y = (float)(n / 9U % 9U) * 48.0f;
        MiniGLRixVertex a = tile_vertex(x, y, 0.0f, 0.0f, 1.0f);
        MiniGLRixVertex b = tile_vertex(x + 64.0f, y, 1.0f, 0.0f, 1.0f);
        MiniGLRixVertex c = tile_vertex(x, y + 48.0f, 0.0f, 1.0f, 1.0f);
        const MiniGLRixRecordedOp *op;

        assert(n < 4000U);
        assert(minigl_rix_backend_add_triangle(&backend, &a, &b, &c));
        op = &backend.ops[backend.op_count - 1U];
        assert(!op->tiled && op->texture_slot < MINIGL_RIX_MAX_TEXTURES &&
               backend.textures[op->texture_slot].id == 1U &&
               backend.textures[op->texture_slot].valid == 1U);
        after += backend.draw_submitted;
    }
    minigl_rix_backend_abort_draw(&backend);
}

/* A level of a non-power-of-two texture that is stored at its own size in the
 * reduced image still reaches the tiles that hold it. */
static void test_exact_size_level_updates_reach_tiles(void)
{
    static struct model model;
    MiniGLRixBackend backend;
    struct tile_case test = { 9U, 7U, GL_NEAREST, GL_NEAREST, 0x812fU, 0x812fU, 0.0f, 1U,
                              257U, 128U };
    unsigned queued, pieces, tiles;

    for (queued = 0U; queued < 2U; ++queued) {
        MiniGLRixVertex a = tile_vertex(0.0f, 0.0f, 0.0f, 0.0f, 1.0f);
        MiniGLRixVertex b = tile_vertex(128.0f, 0.0f, 1.0f, 0.0f, 1.0f);
        MiniGLRixVertex c = tile_vertex(0.0f, 64.0f, 0.0f, 1.0f, 1.0f);

        tile_backend(&backend, &model, RIX_DRV_TEXTURE_CAP_LOD);
        tile_upload(&backend, &test);
        tile_state(&backend, &test);
        check_tile_quad(&backend, &test, 0.0f, 0.0f, 128.0f, 64.0f, 0.0f, 0.0f, 1.0f, 1.0f,
                        &pieces, &tiles);
        if (queued != 0U) {
            assert(minigl_rix_backend_begin_draw(&backend, TILE_WIDTH, TILE_HEIGHT,
                                                 0x03000000U, 0x03100000U));
            assert(minigl_rix_backend_add_triangle(&backend, &a, &b, &c));
            assert(minigl_rix_backend_end_draw(&backend, 0x03000000U, 0x03100000U));
        }
        tile_update(&backend, 1U, 40U, 20U, 8U, 8U, 5U);
        check_tile_quad(&backend, &test, 0.0f, 0.0f, 128.0f, 64.0f, 0.0f, 0.0f, 1.0f, 1.0f,
                        &pieces, &tiles);
    }
}

/* The base level a one-texel rule judges is the application's, not the
 * reduced image's: level 8 of a 640x480 texture is 2x1. */
static void test_npot_combine_judges_the_real_level(void)
{
    static struct model model;
    MiniGLRixBackend backend;
    struct tile_case test = { 10U, 9U, GL_LINEAR, GL_LINEAR, 0x812fU, 0x812fU, 0.0f, 8U,
                              640U, 480U };
    ZZ9KMiniGLPacketSetState state = state16();

    tile_backend(&backend, &model, RIX_DRV_TEXTURE_CAP_LOD);
    tile_upload(&backend, &test);
    state.enabled_flags = ZZ9K_MGL_STATE_TEXTURE_2D_0 | ZZ9K_MGL_STATE_ALPHA_TEST;
    state.tex_env_mode[0] = GL_REPLACE;
    state.alpha_func = 0x0204U; /* GL_GREATER */
    state.gl13_flags = ZZ9K_MGL_GL13_COMBINE;
    state.rix_combine_word = 0x80000000U; /* a combine the card draws */
    state.rix_combine_inputs = 2U | 4U;   /* alpha from the texture, amplified */
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_GL13_TEXTURE);
    minigl_rix_backend_tex_params(&backend, 1U, GL_NEAREST, GL_NEAREST, 0x812fU, 0x812fU);
    assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_NONE);
}

/* Tiles of a tileable texture do not evict its own reduced image, and a level
 * of the application's chain past the stored one needs no place in it. */
static void test_tiles_keep_their_reduced_parent(void)
{
    static struct model model;
    MiniGLRixBackend backend;
    MiniGLRixPlatform io;
    struct tile_case test = { 10U, 9U, GL_NEAREST, GL_NEAREST, GL_REPEAT, GL_REPEAT, 0.0f, 0U,
                              640U, 480U };
    uint32_t one = 0xffffffffU;
    unsigned i;

    init_backend(&backend, &model, 64U);
    io = platform(&model);
    io.texture_memory = g_tile_pool;
    /* The reduced image and three tiles. */
    io.texture_bytes = (86U + 3U * 64U) * MINIGL_RIX_TEXTURE_PAGE_BYTES;
    io.grow_texture_pool = NULL;
    io.level_source = tile_level_source;
    minigl_rix_backend_init(&backend, &io);
    assert(minigl_rix_backend_available(&backend));
    tile_upload(&backend, &test);
    tile_state(&backend, &test);
    assert(minigl_rix_backend_begin_draw(&backend, TILE_WIDTH, TILE_HEIGHT, 0x03000000U,
                                         0x03100000U));
    for (i = 0U; i < 4U; ++i) {
        const float s = 0.1f + 0.25f * (float)i;
        MiniGLRixVertex a = tile_vertex(0.0f, 0.0f, s, 0.2f, 1.0f);
        MiniGLRixVertex b = tile_vertex(32.0f, 0.0f, s, 0.2f, 1.0f);
        MiniGLRixVertex c = tile_vertex(0.0f, 32.0f, s, 0.2f, 1.0f);

        assert(minigl_rix_backend_add_triangle(&backend, &a, &b, &c));
    }
    assert(minigl_rix_backend_texture_resident(&backend, 1U));
    minigl_rix_backend_abort_draw(&backend);
    /* 640x480's level 9 is 1x1; the reduced chain ends at level 8. */
    assert(minigl_rix_backend_upload_texture(&backend, 1U, 9U, &one, 1U, 1U,
                                             ZZ9K_MGL_TEX_INTERNAL_RGB));
}

/* Copying a cube face to update it does not evict another face the draw can
 * sample: six faces fill the pool. */
static void test_cube_faces_survive_a_face_copy(void)
{
    static struct model model;
    static uint32_t faces[6][200U * 200U];
    static uint8_t minus_x[86U * MINIGL_RIX_TEXTURE_PAGE_BYTES];
    const MiniGLRixTextureLod lod = { -1000.0f, 1000.0f, 0U, 8U, 1U, 0U, 1U };
    MiniGLRixBackend backend;
    MiniGLRixPlatform io;
    ZZ9KMiniGLPacketSetState state = state16();
    MiniGLRixVertex a = tile_vertex(0.0f, 0.0f, 0.0f, 0.0f, 1.0f);
    MiniGLRixVertex b = tile_vertex(32.0f, 0.0f, 1.0f, 0.0f, 1.0f);
    MiniGLRixVertex c = tile_vertex(0.0f, 32.0f, 0.0f, 1.0f, 1.0f);
    const MiniGLRixTexture *t;
    unsigned face, i;

    memset(g_tile_image, 0, sizeof(g_tile_image));
    memset(g_face_image, 0, sizeof(g_face_image));
    g_tile_width[0] = g_tile_height[0] = 200U;
    init_backend(&backend, &model, 64U);
    io = platform(&model);
    io.texture_memory = g_tile_pool;
    io.texture_bytes = 6U * 86U * MINIGL_RIX_TEXTURE_PAGE_BYTES;
    io.grow_texture_pool = NULL;
    io.level_source = tile_level_source;
    minigl_rix_backend_init(&backend, &io);
    assert(minigl_rix_backend_available(&backend));
    for (face = 0U; face < 6U; ++face) {
        for (i = 0U; i < 200U * 200U; ++i)
            faces[face][i] = tile_colour(face + 1U, 0U, 0U);
        g_face_image[face][0] = faces[face];
        assert(minigl_rix_backend_upload_face(&backend, 1U, (uint8_t)face, 0U, faces[face], 200U,
                                              200U, ZZ9K_MGL_TEX_INTERNAL_RGB));
        minigl_rix_backend_sync_face(&backend, 1U, (uint8_t)face, GL_NEAREST, GL_NEAREST,
                                     ZZ9K_MGL_TEXCLASS_RGB, 0, &lod);
    }
    for (t = backend.textures; t->valid != 3U; ++t)
        ; /* -X */
    assert((size_t)t->page_count * MINIGL_RIX_TEXTURE_PAGE_BYTES <= sizeof(minus_x));
    memcpy(minus_x, entry_pages(&backend, t),
           (size_t)t->page_count * MINIGL_RIX_TEXTURE_PAGE_BYTES);
    state.enabled_flags = ZZ9K_MGL_STATE_TEXTURE_2D_0;
    state.tex_env_mode[0] = GL_REPLACE;
    state.gl13_flags = ZZ9K_MGL_GL13_CUBE;
    minigl_rix_backend_bind_texture(&backend, 0U, 1U);
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_begin_draw(&backend, 64U, 64U, 0x03000000U, 0x03100000U));
    assert(minigl_rix_backend_add_triangle(&backend, &a, &b, &c));
    assert(minigl_rix_backend_end_draw(&backend, 0x03000000U, 0x03100000U));
    faces[0][0] = 0x808080ffU;
    assert(minigl_rix_backend_subimage_face(&backend, 1U, 0U, 0U, 0U, 0U, 1U, 1U, faces[0], 200U,
                                            200U));
    assert(minigl_rix_backend_begin_draw(&backend, 64U, 64U, 0x03000000U, 0x03100000U));
    for (face = 0U; face < 6U; ++face)
        assert(minigl_rix_backend_face_resident(&backend, 1U, (uint8_t)face));
    assert(minigl_rix_backend_cube_face(&backend, 1U));
    assert(minigl_rix_backend_add_triangle(&backend, &a, &b, &c));
    t = &backend.textures[backend.ops[backend.op_count - 1U].texture_slot];
    assert(t->valid == 3U);
    assert(memcmp(minus_x, entry_pages(&backend, t),
                  (size_t)t->page_count * MINIGL_RIX_TEXTURE_PAGE_BYTES) == 0);
    minigl_rix_backend_abort_draw(&backend);
}

static unsigned g_steps;

static void count_step(void)
{
    ++g_steps;
}

/* The card gives the worker up when its liveness value stands still
 * (MW_CAP_LIVENESS), so a whole-level upload, a refill of several tiles and a
 * reduced image caught up by a draw each take steps as they go. */
static void test_long_texture_work_reports_progress(void)
{
    static struct model model;
    MiniGLRixBackend backend;
    struct tile_case pot = { 10U, 10U, GL_NEAREST, GL_NEAREST, 0x812fU, 0x812fU, 0.0f, 0U,
                             0U, 0U };
    struct tile_case npot = { 10U, 10U, GL_NEAREST, GL_NEAREST, 0x812fU, 0x812fU, 0.0f, 0U,
                              1000U, 1000U };
    MiniGLRixVertex a = tile_vertex(0.0f, 0.0f, 0.0f, 0.0f, 1.0f);
    MiniGLRixVertex b = tile_vertex(512.0f, 0.0f, 0.5f, 0.0f, 1.0f);
    MiniGLRixVertex c = tile_vertex(512.0f, 128.0f, 0.5f, 0.125f, 1.0f);
    uint32_t i;

    for (i = 0U; i < 1024U * 1024U; ++i)
        g_tile_store[i] = 0xffffffffU;
    rix_drv_set_progress_hook(count_step);
    /* A 1024x1024 level kept for tiles: the alpha scan and the loss scan,
     * one step every 16384 texels. */
    tile_backend(&backend, &model, 0U);
    g_steps = 0U;
    assert(minigl_rix_backend_upload_texture(&backend, 1U, 0U, g_tile_store, 1024U, 1024U, 0U));
    assert(g_steps >= 2U * 1024U * 1024U / 16384U);
    /* A reduced level: a step for every row reduced and page written. */
    g_steps = 0U;
    assert(minigl_rix_backend_upload_texture(&backend, 1U, 0U, g_tile_store, 1000U, 1000U,
                                             ZZ9K_MGL_TEX_INTERNAL_RGB));
    assert(g_steps >= 256U + 65536U / 1024U);
    /* Several tiles filled by one draw: a step for every row of each. */
    tile_upload(&backend, &pot);
    tile_state(&backend, &pot);
    memset(&minigl_rix_work, 0, sizeof(minigl_rix_work));
    assert(minigl_rix_backend_begin_draw(&backend, TILE_WIDTH, TILE_HEIGHT, 0x03000000U,
                                         0x03100000U));
    g_steps = 0U;
    assert(minigl_rix_backend_add_triangle(&backend, &a, &b, &c));
    assert(minigl_rix_work.tile_levels_filled >= 3U && !backend.draw_submitted);
    assert(g_steps >= minigl_rix_work.tile_levels_filled * 256U);
    minigl_rix_backend_abort_draw(&backend);
    /* An updated level, reduced again by the first draw that shrinks it. */
    tile_backend(&backend, &model, 0U);
    tile_upload(&backend, &npot);
    tile_state(&backend, &npot);
    tile_update(&backend, 0U, 0U, 0U, 1000U, 1000U, 3U);
    b = tile_vertex(32.0f, 0.0f, 1.0f, 0.0f, 1.0f);
    c = tile_vertex(32.0f, 32.0f, 1.0f, 1.0f, 1.0f);
    assert(minigl_rix_backend_begin_draw(&backend, TILE_WIDTH, TILE_HEIGHT, 0x03000000U,
                                         0x03100000U));
    g_steps = 0U;
    assert(minigl_rix_backend_add_triangle(&backend, &a, &b, &c));
    assert(!backend.ops[backend.op_count - 1U].tiled);
    assert(g_steps >= 256U + 65536U / 1024U);
    minigl_rix_backend_abort_draw(&backend);
    rix_drv_set_progress_hook(NULL);
}

static void test_npot_states_without_tiles(void)
{
    static struct model model;
    MiniGLRixBackend backend;
    struct tile_case test = { 10U, 9U, GL_NEAREST, GL_NEAREST, GL_REPEAT, GL_REPEAT, 0.0f, 0U,
                              640U, 480U };
    MiniGLRixTextureLod lod = { -1000.0f, 1000.0f, 0U, 9U, 1U, 0U, 1U };
    ZZ9KMiniGLPacketSetState state = state16();
    MiniGLRixVertex a = tile_vertex(0.0f, 0.0f, 0.0f, 0.0f, 1.0f);
    MiniGLRixVertex b = tile_vertex(60.0f, 0.0f, 60.0f / 640.0f, 0.0f, 1.0f);
    MiniGLRixVertex c = tile_vertex(0.0f, 60.0f, 0.0f, 60.0f / 480.0f, 1.0f);

    tile_backend(&backend, &model, RIX_DRV_TEXTURE_CAP_LOD | RIX_DRV_TEXTURE_CAP_WRAP);
    tile_upload(&backend, &test);
    tile_state(&backend, &test);
    assert(minigl_rix_backend_begin_draw(&backend, 64U, 64U, 0x03000000U, 0x03100000U));
    assert(minigl_rix_backend_add_triangle(&backend, &a, &b, &c));
    assert(backend.ops[backend.op_count - 1U].tiled);
    minigl_rix_backend_abort_draw(&backend);
    /* Both units: the second unit has no tiles. */
    state.enabled_flags = ZZ9K_MGL_STATE_TEXTURE_2D_0 | ZZ9K_MGL_STATE_TEXTURE_2D_1 |
                          ZZ9K_MGL_STATE_DEPTH_TEST | ZZ9K_MGL_STATE_DEPTH_WRITE;
    state.tex_env_mode[0] = state.tex_env_mode[1] = GL_MODULATE;
    state.depth_func = ZZ9K_MGL_WIRE_LEQUAL;
    minigl_rix_backend_bind_texture(&backend, 1U, 1U);
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_begin_draw(&backend, 64U, 64U, 0x03000000U, 0x03100000U));
    assert(!backend.ops[backend.op_count - 1U].tiled);
    minigl_rix_backend_abort_draw(&backend);
    tile_state(&backend, &test);
    /* Mipmapped: levels of 640x480 do not halve, so the reduced chain. */
    minigl_rix_backend_tex_params(&backend, 1U, GL_NEAREST_MIPMAP_NEAREST, GL_NEAREST,
                                  GL_REPEAT, GL_REPEAT);
    lod.complete = 0U;
    minigl_rix_backend_tex_lod(&backend, 1U, &lod);
    assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_TEXTURE_FILTER);
    if (minigl_rix_backend_begin_draw(&backend, 64U, 64U, 0x03000000U, 0x03100000U)) {
        assert(!backend.ops[backend.op_count - 1U].tiled);
        minigl_rix_backend_abort_draw(&backend);
    }
    minigl_rix_backend_tex_params(&backend, 1U, GL_NEAREST, GL_NEAREST, 0x8370U /* mirrored */,
                                  GL_REPEAT);
    assert(minigl_rix_backend_eval_fallback(&backend) != ZZ9K_MGL_FALLBACK_NONE);
    minigl_rix_backend_tex_params(&backend, 1U, GL_NEAREST, GL_NEAREST, GL_REPEAT,
                                  0x812dU /* clamp to border */);
    assert(minigl_rix_backend_eval_fallback(&backend) != ZZ9K_MGL_FALLBACK_NONE);
}

/* Mipmapped wide and large textures in perspective: every sample reads the
 * levels and texels a TMU holding the whole texture would, from tiles of
 * windows near the eye and from the whole texture far off. */
static void test_large_texture_perspective_mipmaps(void)
{
    static const uint16_t filters[][2] = {
        { GL_NEAREST_MIPMAP_NEAREST, GL_NEAREST },
        { GL_LINEAR_MIPMAP_NEAREST, GL_LINEAR },
        { GL_NEAREST_MIPMAP_LINEAR, GL_NEAREST },
        { GL_LINEAR_MIPMAP_LINEAR, GL_LINEAR },
    };
    static const unsigned sizes[][2] = { { 10U, 10U }, { 12U, 4U }, { 9U, 11U } };
    static struct model model;
    MiniGLRixBackend backend;
    unsigned f, z, pieces, tiles;

    for (z = 0U; z < 3U; ++z)
        for (f = 0U; f < 4U; ++f) {
            struct tile_case test = { sizes[z][0], sizes[z][1], filters[f][0], filters[f][1],
                                      GL_REPEAT, z == 1U ? 0x812fU : GL_REPEAT,
                                      f == 1U ? 0.5f : 0.0f, 0U, 0U, 0U };
            /* A floor from the near plane to the horizon. */
            MiniGLRixVertex a = tile_vertex(-40.0f, 127.0f, 0.0f, 0.0f, 1.0f);
            MiniGLRixVertex b = tile_vertex(168.0f, 127.0f, 4.0f, 0.0f, 1.0f);
            MiniGLRixVertex c = tile_vertex(70.0f, 4.0f, 4.0f, 8.0f, 40.0f);
            MiniGLRixVertex d = tile_vertex(58.0f, 4.0f, 0.0f, 8.0f, 40.0f);

            if (z == 1U) {
                b.s = c.s = 0.5f;
                c.t = d.t = 1.0f;
            }
            tile_backend(&backend, &model,
                         RIX_DRV_TEXTURE_CAP_LOD | RIX_DRV_TEXTURE_CAP_TRILINEAR);
            tile_upload(&backend, &test);
            tile_state(&backend, &test);
            assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_NONE);
            check_tile_triangle(&backend, &test, &a, &b, &c, &pieces, &tiles);
            assert(pieces > 1U);
            check_tile_triangle(&backend, &test, &a, &c, &d, &pieces, &tiles);
        }
}

static float tile_random(uint32_t *seed, float range)
{
    *seed = *seed * 1664525U + 1013904223U;
    return (float)(*seed >> 8) * (1.0f / 16777216.0f) * range;
}

/* Random triangles of random wide textures, filters, wraps and depths. */
static void test_tiled_random_triangles(void)
{
    static const uint16_t filters[][2] = {
        { GL_NEAREST, GL_NEAREST }, { GL_LINEAR, GL_LINEAR },
        { GL_NEAREST_MIPMAP_NEAREST, GL_NEAREST }, { GL_LINEAR_MIPMAP_NEAREST, GL_LINEAR },
        { GL_NEAREST_MIPMAP_LINEAR, GL_NEAREST }, { GL_LINEAR_MIPMAP_LINEAR, GL_LINEAR },
    };
    static const uint16_t wraps[] = { GL_REPEAT, 0x2900U, 0x812fU };
    static const unsigned sizes[][2] = {
        { 9U, 6U }, { 10U, 3U }, { 6U, 10U }, { 11U, 2U }, { 10U, 0U }, { 1U, 12U },
    };
    static struct model model;
    MiniGLRixBackend backend;
    uint32_t seed = 0x7113d5U;
    unsigned n, i, pieces, tiles;

#define TILE_RANDOM(range) tile_random(&seed, (range))
    g_tile_submitted_allowed = 1;
    g_tile_submitted = 0U;
    for (n = 0U; n < 72U; ++n) {
        unsigned z = n % 6U, f = (n / 6U) % 6U;
        struct tile_case test = { sizes[z][0], sizes[z][1], filters[f][0], filters[f][1],
                                  wraps[n % 3U], wraps[(n / 3U) % 3U],
                                  f >= 2U ? TILE_RANDOM(2.0f) - 1.0f : 0.0f,
                                  (n % 5U == 4U) ? 1U + n % 3U : 0U, 0U, 0U };
        MiniGLRixVertex v[3];
        /* Without mipmaps a minified triangle at an angle takes rectangles of
         * a few pixels, more than one test buffer holds: up to about 4
         * texels a pixel there. */
        float span = 0.5f + TILE_RANDOM(6.0f);
        float span_s = f >= 2U ? span : fminf(span * 100.0f / (float)(1U << sizes[z][0]), 8.0f);
        float span_t = f >= 2U ? span : fminf(span * 100.0f / (float)(1U << sizes[z][1]), 8.0f);

        tile_backend(&backend, &model, RIX_DRV_TEXTURE_CAP_LOD | RIX_DRV_TEXTURE_CAP_TRILINEAR);
        tile_upload(&backend, &test);
        tile_state(&backend, &test);
        /* One draw a statement: C leaves the order of a call's arguments to
         * the compiler, and ARM GCC made other triangles than x86. */
        for (i = 0U; i < 3U; ++i) {
            const float w = (n & 1U) != 0U ? 1.0f + TILE_RANDOM(12.0f) : 1.0f;
            const float t = TILE_RANDOM(span_t) - 0.5f * span_t + 0.5f;
            const float s = TILE_RANDOM(span_s) - 0.5f * span_s + 0.5f;
            const float y = TILE_RANDOM(160.0f) - 16.0f;
            const float x = TILE_RANDOM(160.0f) - 16.0f;

            v[i] = tile_vertex(x, y, s, t, w);
        }
        if (fabsf((v[1].x - v[0].x) * (v[2].y - v[0].y) - (v[2].x - v[0].x) * (v[1].y - v[0].y)) <
            20.0f)
            continue;
        check_tile_triangle(&backend, &test, &v[0], &v[1], &v[2], &pieces, &tiles);
    }
    g_tile_submitted_allowed = 0;
    assert(g_tile_submitted <= 7U);
#undef TILE_RANDOM
}

/* A base level above the first level of the whole-texture tile, without
 * mipmaps: the tile starts at that level.  A texture one texel high from
 * level 0 on, mipmapped and minified along t alone: the tiles from later
 * levels are one texel high too, and the step along t must still count
 * what it counts in the whole texture. */
static void test_tiled_base_level_and_thin_texture(void)
{
    static struct model model;
    MiniGLRixBackend backend;
    struct tile_case base = { 10U, 8U, GL_NEAREST, GL_NEAREST, 0x2900U, 0x2900U, 0.0f, 3U, 0U, 0U };
    struct tile_case thin = { 10U, 0U, GL_NEAREST_MIPMAP_NEAREST, GL_NEAREST, GL_REPEAT,
                              GL_REPEAT, 0.0f, 0U, 0U, 0U };
    MiniGLRixVertex a = tile_vertex(0.0f, 0.0f, 0.3011f, 0.0f, 1.0f);
    MiniGLRixVertex b = tile_vertex(120.0f, 0.0f, 0.3011f, 0.0f, 1.0f);
    MiniGLRixVertex c = tile_vertex(60.0f, 128.0f, 0.3011f, 377.6f, 1.0f);
    unsigned pieces, tiles;

    tile_backend(&backend, &model, RIX_DRV_TEXTURE_CAP_LOD);
    tile_upload(&backend, &base);
    tile_state(&backend, &base);
    assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_NONE);
    check_tile_quad(&backend, &base, 0.0f, 0.0f, 128.0f, 32.0f, 0.0013f, 0.0021f, 1.0013f,
                    1.0021f, &pieces, &tiles);
    tile_backend(&backend, &model, RIX_DRV_TEXTURE_CAP_LOD);
    tile_upload(&backend, &thin);
    tile_state(&backend, &thin);
    check_tile_triangle(&backend, &thin, &a, &b, &c, &pieces, &tiles);
}

/* A pool with room for one tile: the draw needs a second one while the
 * first is pinned, so it submits what it has, waits for it to be drawn and
 * goes on with the second, instead of failing part way through. */
static void test_tiled_draw_waits_for_a_full_pool(void)
{
    static struct model model;
    MiniGLRixBackend backend;
    MiniGLRixPlatform io;
    struct tile_case test = { 10U, 8U, GL_NEAREST, GL_NEAREST, 0x2900U, 0x2900U, 0.0f, 0U, 0U, 0U };
    MiniGLRixVertex a = tile_vertex(0.0f, 0.0f, 0.0f, 0.0f, 1.0f);
    MiniGLRixVertex b = tile_vertex(512.0f, 0.0f, 0.5f, 0.0f, 1.0f);
    MiniGLRixVertex c = tile_vertex(512.0f, 64.0f, 0.5f, 0.25f, 1.0f);

    init_backend(&backend, &model, 64U);
    io = platform(&model);
    io.texture_bytes = 65U * MINIGL_RIX_TEXTURE_PAGE_BYTES;
    io.level_source = tile_level_source;
    minigl_rix_backend_init(&backend, &io);
    assert(minigl_rix_backend_available(&backend));
    tile_upload(&backend, &test);
    tile_state(&backend, &test);
    assert(minigl_rix_backend_begin_draw(&backend, TILE_WIDTH, TILE_HEIGHT, 0x03000000U,
                                         0x03100000U));
    assert(minigl_rix_backend_add_triangle(&backend, &a, &b, &c));
    assert(backend.draw_submitted);
    assert(minigl_rix_backend_end_draw(&backend, 0x03000000U, 0x03100000U));
    assert(minigl_rix_backend_drain(&backend));
    assert(model.triangles_parsed >= 3U);
}

/* Tiles are built from the image when a draw needs them and dropped when the
 * texture changes; one a recorded draw samples stays until it retires.  A
 * tiled texture on unit 1, or mirrored on its wide axis, goes to the CPU. */
static void test_tiles_follow_texture_changes(void)
{
    static struct model model;
    MiniGLRixBackend backend;
    struct tile_case test = { 10U, 4U, GL_NEAREST, GL_NEAREST, GL_REPEAT, GL_REPEAT, 0.0f, 0U, 0U, 0U };
    MiniGLRixVertex a = tile_vertex(0.0f, 0.0f, 0.0f, 0.0f, 1.0f);
    MiniGLRixVertex b = tile_vertex(100.0f, 0.0f, 1.0f, 0.0f, 1.0f);
    MiniGLRixVertex c = tile_vertex(0.0f, 50.0f, 0.0f, 1.0f, 1.0f);
    ZZ9KMiniGLPacketSetState state = state16();
    size_t index;
    unsigned tiles = 0U, pinned = 0U;

    tile_backend(&backend, &model, RIX_DRV_TEXTURE_CAP_WRAP);
    tile_upload(&backend, &test);
    tile_state(&backend, &test);
    assert(minigl_rix_backend_begin_draw(&backend, TILE_WIDTH, TILE_HEIGHT, 0x03000000U,
                                         0x03100000U));
    assert(minigl_rix_backend_add_triangle(&backend, &a, &b, &c));
    assert(minigl_rix_backend_end_draw(&backend, 0x03000000U, 0x03100000U));
    for (index = 0U; index < MINIGL_RIX_MAX_TEXTURES; ++index)
        if (backend.textures[index].valid == MINIGL_RIX_TEXTURE_TILE) {
            ++tiles;
            pinned += backend.textures[index].pin_count != 0U;
        }
    assert(tiles >= 2U && pinned == tiles);
    /* Level 0 again: the recorded draw keeps its tiles, marked deleted. */
    assert(minigl_rix_backend_upload_texture(&backend, 1U, 0U, g_tile_image[0], 1024U, 16U,
                                              ZZ9K_MGL_TEX_INTERNAL_RGB));
    for (index = 0U; index < MINIGL_RIX_MAX_TEXTURES; ++index)
        if (backend.textures[index].valid == MINIGL_RIX_TEXTURE_TILE)
            assert(backend.textures[index].deleted);
    assert(minigl_rix_backend_drain(&backend));
    for (index = 0U; index < MINIGL_RIX_MAX_TEXTURES; ++index)
        assert(backend.textures[index].valid != MINIGL_RIX_TEXTURE_TILE);

    minigl_rix_backend_tex_params(&backend, 1U, GL_NEAREST, GL_NEAREST, 0x8370U, GL_REPEAT);
    assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_GL13_TEXTURE);
    minigl_rix_backend_tex_params(&backend, 1U, GL_NEAREST, GL_NEAREST, GL_REPEAT, 0x8370U);
    assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_NONE);
    state.enabled_flags = ZZ9K_MGL_STATE_TEXTURE_2D_0 | ZZ9K_MGL_STATE_TEXTURE_2D_1;
    state.tex_env_mode[0] = GL_REPLACE;
    state.tex_env_mode[1] = GL_MODULATE;
    minigl_rix_backend_bind_texture(&backend, 1U, 1U);
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_MULTITEXTURE);
    assert(!minigl_rix_backend_begin_draw(&backend, TILE_WIDTH, TILE_HEIGHT, 0x03000000U,
                                          0x03100000U));
}

/* The side of split filters (MiniGLRixFilterSplit) the CPU renderer takes at
 * descriptor sample (x, y) of the triangle `v`, from planes through its
 * vertices where the CPU has them: 0 magnified, 1 minified, -1 within 1/256
 * of the limit.  Without a bias (and so without GL 1.3 state) the classic
 * sampler draws, with the analytic gradient against rho^2 1 (2 for a LINEAR
 * magnification over a NEAREST_MIPMAP minification); with one the extended
 * sampler, with the step to the pixel to the right and to the one below
 * (descriptor y - 1, since descriptor y grows up the screen) against
 * 2^(2 (crossover - bias)). */
static int split_expected(const RixVertex *v, const struct tile_case *test, int x, int y)
{
    double px[3], py[3], a[3][3], p[3][3], at[3], dx[2], dy[2], fx[2], fy[2];
    double crossover = test->mag_filter == GL_LINEAR &&
                       (test->min_filter == GL_NEAREST_MIPMAP_NEAREST ||
                        test->min_filter == GL_NEAREST_MIPMAP_LINEAR) ? 0.5 : 0.0;
    double size[2] = { (double)(1U << test->width_log2), (double)(1U << test->height_log2) };
    double rho, limit, ratio;
    unsigned i, k;

    for (i = 0U; i < 3U; ++i) {
        px[i] = v[i].x;
        py[i] = v[i].y;
        a[0][i] = (double)v[i].s * v[i].w;
        a[1][i] = (double)v[i].t * v[i].w;
        a[2][i] = (double)v[i].q * v[i].w;
    }
    for (k = 0U; k < 3U; ++k) {
        tile_plane(px, py, a[k], p[k]);
        at[k] = p[k][0] * x + p[k][1] * y + p[k][2];
    }
    if (at[2] == 0.0)
        return -1;
    if (test->bias != 0.0f && (at[2] + p[2][0] == 0.0 || at[2] - p[2][1] == 0.0))
        return test->bias > crossover; /* no gradient: the LOD is the bias */
    if (at[2] + p[2][0] == 0.0 || at[2] - p[2][1] == 0.0)
        return -1;
    for (k = 0U; k < 2U; ++k) {
        dx[k] = (p[k][0] * at[2] - at[k] * p[2][0]) / (at[2] * at[2]) * size[k];
        dy[k] = (p[k][1] * at[2] - at[k] * p[2][1]) / (at[2] * at[2]) * size[k];
        fx[k] = ((at[k] + p[k][0]) / (at[2] + p[2][0]) - at[k] / at[2]) * size[k];
        fy[k] = ((at[k] - p[k][1]) / (at[2] - p[2][1]) - at[k] / at[2]) * size[k];
    }
    if (test->bias == 0.0f) {
        rho = fmax(dx[0] * dx[0] + dx[1] * dx[1], dy[0] * dy[0] + dy[1] * dy[1]);
        limit = crossover == 0.0 ? 1.0 : 2.0;
    } else {
        rho = fmax(fx[0] * fx[0] + fx[1] * fx[1], fy[0] * fy[0] + fy[1] * fy[1]);
        limit = pow(2.0, 2.0 * (crossover - (double)test->bias));
    }
    ratio = rho / limit;
    if (fabs(ratio - 1.0) < 1.0 / 256.0)
        return -1;
    return ratio > 1.0;
}

/* tile_state, with the GL 1.3 flag a LOD bias sets. */
static void split_state(MiniGLRixBackend *backend, const struct tile_case *test)
{
    ZZ9KMiniGLPacketSetState state = state16();

    state.enabled_flags = ZZ9K_MGL_STATE_TEXTURE_2D_0;
    state.tex_env_mode[0] = GL_REPLACE;
    state.lod_bias[0] = test->bias;
    state.gl13_flags = test->bias != 0.0f ? ZZ9K_MGL_GL13_LOD_BIAS : 0U;
    minigl_rix_backend_set_state(backend, &state);
}

/* Draws one triangle of texture 1, whose filters split, and checks every
 * sample: covered once, by an op that samples one side of the split with
 * that side's filters, the side the CPU renderer takes there.  Returns 0
 * when the backend refused the triangle and 2 when part of it was submitted
 * (both only allowed with `may_refuse`), 1 when it was checked. */
static int check_filter_triangle(MiniGLRixBackend *backend, const struct tile_case *test,
                                 const MiniGLRixVertex *a, const MiniGLRixVertex *b,
                                 const MiniGLRixVertex *c, int may_refuse,
                                 unsigned *compared, unsigned *sides)
{
    const MiniGLRixVertex *in[3] = { a, b, c };
    const RixScissor target = { 0U, 0U, TILE_WIDTH, TILE_HEIGHT, 1U };
    uint16_t level_filter = test->min_filter == GL_LINEAR ||
                            test->min_filter == GL_LINEAR_MIPMAP_NEAREST ||
                            test->min_filter == GL_LINEAR_MIPMAP_LINEAR ? GL_LINEAR : GL_NEAREST;
    RixVertex whole_v[3];
    RixTriangle whole;
    unsigned i;
    int x, y;

    for (i = 0U; i < 3U; ++i)
        whole_v[i] = (RixVertex){ in[i]->x - 0.5f, (float)TILE_HEIGHT - 0.5f - in[i]->y,
                                  in[i]->z, in[i]->reciprocal_w, in[i]->rgba,
                                  in[i]->s, in[i]->t, in[i]->q };
    if (!rix_setup_triangle(&whole, &whole_v[0], &whole_v[1], &whole_v[2], &target))
        return 1;
    assert(minigl_rix_backend_begin_draw(backend, TILE_WIDTH, TILE_HEIGHT, 0x03000000U,
                                         0x03100000U));
    if (!minigl_rix_backend_add_triangle(backend, a, b, c)) {
        if (!may_refuse)
            fprintf(stderr, "split draw filter %04x/%04x bias %f refused at stage %u\n",
                    test->min_filter, test->mag_filter, (double)test->bias,
                    backend->reject_stage);
        assert(may_refuse);
        minigl_rix_backend_abort_draw(backend);
        return 0;
    }
    if (backend->draw_submitted) {
        /* Part of it left the buffer this checks. */
        if (!may_refuse)
            fprintf(stderr, "split draw filter %04x/%04x bias %f submitted part: %u ops, "
                    "%u triangles\n", test->min_filter, test->mag_filter, (double)test->bias,
                    (unsigned)backend->op_count, (unsigned)backend->triangle_count);
        assert(may_refuse);
        minigl_rix_backend_abort_draw(backend);
        return 2;
    }
    /* Each side's rectangles in one op. */
    assert(backend->op_count - backend->draw_first_op <= 2U);
    for (y = 0; y < TILE_HEIGHT; ++y)
        for (x = 0; x < TILE_WIDTH; ++x) {
            int covered = 0, side = -1, want;
            size_t op_index, index;

            for (op_index = backend->draw_first_op; op_index < backend->op_count; ++op_index) {
                const MiniGLRixRecordedOp *op = &backend->ops[op_index];

                for (index = 0U; index < op->triangle_count; ++index) {
                    if (!descriptor_covers(&backend->triangles[op->first_triangle + index], x,
                                           y))
                        continue;
                    ++covered;
                    assert(op->filter_split == 1U || op->filter_split == 2U);
                    side = op->filter_split - 1;
                    if (side == 0)
                        assert(op->min_filter == test->mag_filter &&
                               op->mag_filter == test->mag_filter && !op->lod[0].enable);
                    else
                        assert(op->min_filter == test->min_filter &&
                               op->mag_filter == level_filter);
                }
            }
            assert(covered == descriptor_covers(&whole, x, y));
            if (covered == 0)
                continue;
            want = split_expected(whole_v, test, x, y);
            if (want < 0)
                continue;
            if (side != want) {
                fprintf(stderr, "split sample %d,%d filter %04x/%04x bias %f: side %d, CPU %d\n",
                        x, y, test->min_filter, test->mag_filter, (double)test->bias, side,
                        want);
                for (i = 0U; i < 3U; ++i)
                    fprintf(stderr, "  v %.9g %.9g s %.9g t %.9g w %.9g\n", (double)whole_v[i].x,
                            (double)whole_v[i].y, (double)whole_v[i].s, (double)whole_v[i].t,
                            (double)whole_v[i].w);
                assert(0);
            }
            ++*compared;
            *sides |= 1U << side;
        }
    minigl_rix_backend_abort_draw(backend);
    return 1;
}

/* A texture that magnifies with another filter than it minifies with is
 * drawn in rectangles, each with the filter the CPU renderer takes for all
 * of its samples: GLBench's tex.filter floor (64 texels over the width, w 1
 * at the bottom and 8 at the top), and random perspective triangles. */
static void test_split_filters_follow_the_cpu(void)
{
    static struct model model;
    MiniGLRixBackend backend;
    const struct tile_case cases[] = {
        { 6U, 6U, GL_NEAREST, GL_LINEAR, GL_REPEAT, GL_REPEAT, 0.0f, 0U, 0U, 0U },
        { 6U, 6U, GL_NEAREST_MIPMAP_NEAREST, GL_LINEAR, GL_REPEAT, GL_REPEAT, 0.0f, 0U, 0U, 0U },
        { 6U, 6U, GL_NEAREST_MIPMAP_LINEAR, GL_LINEAR, GL_REPEAT, GL_REPEAT, 0.0f, 0U, 0U, 0U },
        { 6U, 6U, GL_LINEAR, GL_NEAREST, GL_REPEAT, GL_REPEAT, 0.0f, 0U, 0U, 0U },
        { 6U, 6U, GL_LINEAR_MIPMAP_NEAREST, GL_NEAREST, GL_REPEAT, GL_REPEAT, 0.0f, 0U, 0U, 0U },
        { 6U, 6U, GL_LINEAR_MIPMAP_LINEAR, GL_NEAREST, GL_REPEAT, GL_REPEAT, 0.0f, 0U, 0U, 0U },
        { 6U, 6U, GL_LINEAR_MIPMAP_NEAREST, GL_NEAREST, GL_REPEAT, GL_REPEAT, 0.5f, 0U, 0U, 0U },
        { 6U, 5U, GL_NEAREST, GL_LINEAR, 0x812FU, GL_REPEAT, 0.0f, 0U, 0U, 0U },
    };
    uint32_t seed = 0x5eed1234U;
    unsigned n, compared, sides, checked = 0U, refused = 0U;

    tile_backend(&backend, &model, RIX_DRV_TEXTURE_CAP_LOD | RIX_DRV_TEXTURE_CAP_TRILINEAR);
    for (n = 0U; n < sizeof(cases) / sizeof(cases[0]); ++n) {
        const struct tile_case *test = &cases[n];
        MiniGLRixVertex bl = tile_vertex(0.0f, (float)TILE_HEIGHT, 0.0f, 0.0f, 1.0f);
        MiniGLRixVertex br = tile_vertex((float)TILE_WIDTH, (float)TILE_HEIGHT, 1.0f, 0.0f, 1.0f);
        MiniGLRixVertex tr = tile_vertex((float)TILE_WIDTH, 0.0f, 1.0f, 1.0f, 8.0f);
        MiniGLRixVertex tl = tile_vertex(0.0f, 0.0f, 0.0f, 1.0f, 8.0f);

        tile_upload(&backend, test);
        split_state(&backend, test);
        assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_NONE);
        compared = sides = 0U;
        assert(check_filter_triangle(&backend, test, &bl, &br, &tr, 0, &compared, &sides));
        assert(check_filter_triangle(&backend, test, &bl, &tr, &tl, 0, &compared, &sides));
        if (compared < TILE_WIDTH * TILE_HEIGHT / 2U || sides != 3U) {
            fprintf(stderr, "split floor filter %04x/%04x: %u compared, sides %u\n",
                    test->min_filter, test->mag_filter, compared, sides);
            assert(0);
        }
    }
    for (n = 0U; n < 96U; ++n) {
        const struct tile_case *test = &cases[n % (sizeof(cases) / sizeof(cases[0]))];
        MiniGLRixVertex v[3];
        unsigned i;

        tile_upload(&backend, test);
        split_state(&backend, test);
        /* One draw a statement, in the order x86-64 GCC took them. */
        for (i = 0U; i < 3U; ++i) {
            const float w = 1.0f + fabsf(tile_random(&seed, 7.0f));
            const float t = tile_random(&seed, 4.0f);
            const float s = tile_random(&seed, 4.0f);
            const float y = fabsf(tile_random(&seed, (float)TILE_HEIGHT));
            const float x = fabsf(tile_random(&seed, (float)TILE_WIDTH));

            v[i] = tile_vertex(x, y, s, t, w);
        }
        compared = sides = 0U;
        switch (check_filter_triangle(&backend, test, &v[0], &v[1], &v[2], 1, &compared,
                                      &sides)) {
        case 0: ++refused; break;
        case 1: ++checked; break;
        default: break;
        }
    }
    if (refused * 8U > n || checked * 2U < n) {
        fprintf(stderr, "split random: %u checked, %u refused of %u\n", checked, refused, n);
        assert(0);
    }
}

/* A footprint that is the same everywhere and exactly on the limit (an affine
 * triangle at one texel a pixel) is one rectangle, magnified as on the CPU,
 * not a rectangle per pixel.  Once part of a draw is submitted, a triangle
 * whose Q is negative everywhere is still drawn, and so is one whose planes
 * give no side: the CPU renderer would draw the submitted part again. */
static void test_split_filters_edge_footprints(void)
{
    static struct model model;
    MiniGLRixBackend backend;
    const struct tile_case test = { 6U, 6U, GL_NEAREST, GL_LINEAR, GL_REPEAT, GL_REPEAT,
                                    0.0f, 0U, 0U, 0U };
    MiniGLRixVertex a = tile_vertex(0.0f, 0.0f, 0.0f, 0.0f, 1.0f);
    MiniGLRixVertex b = tile_vertex(512.0f, 0.0f, 8.0f, 0.0f, 1.0f);
    MiniGLRixVertex c = tile_vertex(0.0f, 128.0f, 0.0f, 2.0f, 1.0f);
    MiniGLRixVertex bl = tile_vertex(0.0f, (float)TILE_HEIGHT, 0.0f, 0.0f, 1.0f);
    MiniGLRixVertex br = tile_vertex((float)TILE_WIDTH, (float)TILE_HEIGHT, 1.0f, 0.0f, 1.0f);
    MiniGLRixVertex tr = tile_vertex((float)TILE_WIDTH, 0.0f, 1.0f, 1.0f, 8.0f);
    MiniGLRixVertex tl = tile_vertex(0.0f, 0.0f, 0.0f, 1.0f, 8.0f);
    unsigned n, compared = 0U, sides = 0U, i;

    tile_backend(&backend, &model, RIX_DRV_TEXTURE_CAP_LOD | RIX_DRV_TEXTURE_CAP_TRILINEAR);
    tile_upload(&backend, &test);
    split_state(&backend, &test);
    assert(check_filter_triangle(&backend, &test, &a, &b, &c, 0, &compared, &sides) == 1);
    assert(minigl_rix_backend_begin_draw(&backend, TILE_WIDTH, TILE_HEIGHT, 0x03000000U,
                                         0x03100000U));
    assert(minigl_rix_backend_add_triangle(&backend, &a, &b, &c));
    assert(backend.op_count - backend.draw_first_op == 1U &&
           backend.ops[backend.draw_first_op].filter_split == 1U);
    assert(backend.triangle_count - backend.ops[backend.draw_first_op].first_triangle <= 2U);
    minigl_rix_backend_abort_draw(&backend);

    assert(minigl_rix_backend_begin_draw(&backend, TILE_WIDTH, TILE_HEIGHT, 0x03000000U,
                                         0x03100000U));
    for (n = 0U; n < 64U && !backend.draw_submitted; ++n)
        assert(minigl_rix_backend_add_triangle(&backend, &bl, &br, &tr) &&
               minigl_rix_backend_add_triangle(&backend, &bl, &tr, &tl));
    assert(backend.draw_submitted);
    a.q = b.q = c.q = -1.0f;
    assert(minigl_rix_backend_add_triangle(&backend, &a, &b, &c));
    for (i = 0U; i < 3U; ++i) {
        MiniGLRixVertex *v = i == 0U ? &a : i == 1U ? &b : &c;

        v->q = 1.0f;
        v->s = INFINITY;
    }
    assert(minigl_rix_backend_add_triangle(&backend, &a, &b, &c));
    minigl_rix_backend_abort_draw(&backend);

    /* With a LOD bias (the extended sampler) and part of the draw submitted:
     * Q = 8 - x in descriptor space, so at x = 7 Q is 1 and the pixel to the
     * right has Q 0.  The CPU samples that pixel with no gradient, so it is
     * drawn too. */
    {
        const struct tile_case biased = { 6U, 6U, GL_LINEAR_MIPMAP_NEAREST, GL_NEAREST,
                                          GL_REPEAT, GL_REPEAT, 0.5f, 0U, 0U, 0U };
        MiniGLRixVertex p = tile_vertex(0.5f, 0.0f, 0.0f, 0.0f, 1.0f);
        MiniGLRixVertex r = tile_vertex(7.75f, 0.0f, 0.5f, 0.0f, 1.0f);
        MiniGLRixVertex s = tile_vertex(7.75f, 12.0f, 0.5f, 0.5f, 1.0f);
        const int x = 7, y = (int)(TILE_HEIGHT - 0.5f - 1.5f);
        size_t first, k;
        int covered = 0;

        p.q = 8.0f;
        r.q = s.q = 0.75f;
        tile_upload(&backend, &biased);
        split_state(&backend, &biased);
        assert(minigl_rix_backend_begin_draw(&backend, TILE_WIDTH, TILE_HEIGHT, 0x03000000U,
                                             0x03100000U));
        for (n = 0U; n < 64U && !backend.draw_submitted; ++n)
            assert(minigl_rix_backend_add_triangle(&backend, &bl, &br, &tr) &&
                   minigl_rix_backend_add_triangle(&backend, &bl, &tr, &tl));
        assert(backend.draw_submitted);
        first = backend.triangle_count;
        assert(minigl_rix_backend_add_triangle(&backend, &p, &r, &s));
        for (k = first; k < backend.triangle_count; ++k)
            covered += descriptor_covers(&backend.triangles[k], x, y);
        assert(covered == 1);
        minigl_rix_backend_abort_draw(&backend);
    }
}

/* What a split-filter draw does not take: points and lines, whose footprint
 * the CPU renderer takes otherwise, LOD controls, a chain the classic CPU
 * sampler does not see whole, and a second texture. */
static void test_split_filters_refused(void)
{
    static struct model model;
    MiniGLRixBackend backend;
    const struct tile_case test = { 6U, 6U, GL_NEAREST, GL_LINEAR, GL_REPEAT, GL_REPEAT,
                                    0.0f, 0U, 0U, 0U };
    MiniGLRixTextureLod lod = { -1000.0f, 1000.0f, 0U, 6U, 1U, 0U, 1U };
    MiniGLRixVertex p = tile_vertex(20.0f, 20.0f, 0.5f, 0.5f, 1.0f);
    MiniGLRixVertex q = tile_vertex(80.0f, 30.0f, 0.7f, 0.5f, 1.0f);
    ZZ9KMiniGLPacketSetState state = state16();

    tile_backend(&backend, &model, RIX_DRV_TEXTURE_CAP_LOD | RIX_DRV_TEXTURE_CAP_TRILINEAR);
    tile_upload(&backend, &test);
    split_state(&backend, &test);
    assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_NONE);
    assert(minigl_rix_backend_begin_draw(&backend, TILE_WIDTH, TILE_HEIGHT, 0x03000000U,
                                         0x03100000U));
    assert(!minigl_rix_backend_add_point_square(&backend, 20, 20, 21, 21, &p));
    minigl_rix_backend_abort_draw(&backend);
    assert(minigl_rix_backend_begin_draw(&backend, TILE_WIDTH, TILE_HEIGHT, 0x03000000U,
                                         0x03100000U));
    assert(!minigl_rix_backend_add_line(&backend, &p, &q));
    minigl_rix_backend_abort_draw(&backend);

    lod.chain = 0U;
    minigl_rix_backend_tex_lod(&backend, 1U, &lod);
    assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_TEXTURE_FILTER);
    lod.chain = 1U;
    lod.controlled = 1U;
    minigl_rix_backend_tex_lod(&backend, 1U, &lod);
    assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_TEXTURE_FILTER);
    lod.controlled = 0U;
    minigl_rix_backend_tex_lod(&backend, 1U, &lod);
    assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_NONE);
    state.enabled_flags = ZZ9K_MGL_STATE_TEXTURE_2D_0 | ZZ9K_MGL_STATE_TEXTURE_2D_1 |
                          ZZ9K_MGL_STATE_DEPTH_TEST | ZZ9K_MGL_STATE_DEPTH_WRITE;
    state.tex_env_mode[0] = GL_REPLACE;
    state.tex_env_mode[1] = GL_MODULATE;
    minigl_rix_backend_bind_texture(&backend, 1U, 1U);
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_eval_fallback(&backend) != ZZ9K_MGL_FALLBACK_NONE);
    assert(!minigl_rix_backend_begin_draw(&backend, TILE_WIDTH, TILE_HEIGHT, 0x03000000U,
                                          0x03100000U));
}

/* Consecutive ops with identical state emit it once; a state change emits
 * again.  Counted by feature-enable writes: one per emitted state plus the
 * fence's. */
static void test_repeated_state_is_emitted_once(void)
{
    MiniGLRixBackend backend;
    static struct model model;
    ZZ9KMiniGLPacketSetState state = state16();
    MiniGLRixVertex a = vertex(10.0f, 10.0f, 0xff0000ffU);
    MiniGLRixVertex b = vertex(60.0f, 10.0f, 0x00ff00ffU);
    MiniGLRixVertex c = vertex(10.0f, 60.0f, 0x0000ffffU);
    uint32_t *command;
    size_t word;
    unsigned draw, enables = 0U;

    init_backend(&backend, &model, TEXTURE_SLOTS);
    for (draw = 0U; draw < 3U; ++draw) {
        if (draw == 2U)
            state.enabled_flags |= ZZ9K_MGL_STATE_DEPTH_TEST;
        minigl_rix_backend_set_state(&backend, &state);
        assert(minigl_rix_backend_begin_draw(&backend, 64U, 64U, 0x03000000U, 0x03100000U));
        assert(minigl_rix_backend_add_triangle(&backend, &a, &b, &c));
        assert(minigl_rix_backend_end_draw(&backend, 0x03000000U, 0x03100000U));
    }
    assert(minigl_rix_backend_drain(&backend));
    command = (uint32_t *)model.command[0];
    for (word = 0U; word < COMMAND_WORDS; ++word)
        if (command[word] == (RIX_OP_RENDER_CONFIG | RIX_REG_FEATURE_ENABLE))
            ++enables;
    assert(enables == 3U);
}
static void test_depth_mapping_and_ordering(void)
{
    static struct model model;
    MiniGLRixBackend backend;
    ZZ9KMiniGLPacketSetState state;
    MiniGLRixVertex a = vertex(10.0f, 10.0f, 0xff0000ffU);
    MiniGLRixVertex b = vertex(60.0f, 10.0f, 0x00ff00ffU);
    MiniGLRixVertex c = vertex(10.0f, 60.0f, 0x0000ffffU);

    init_backend(&backend, &model, TEXTURE_SLOTS);
    state = state16();
    state.depth_bits = 24U;
    state.enabled_flags = ZZ9K_MGL_STATE_DEPTH_TEST | ZZ9K_MGL_STATE_DEPTH_WRITE;
    state.depth_func = ZZ9K_MGL_WIRE_LESS;
    state.depth_far = 0x00ffffffU;
    minigl_rix_backend_set_state(&backend, &state);

    /* 24-bit depth context takes RasterIX path */
    assert(minigl_rix_backend_begin_draw(&backend, 64U, 64U, 0x03000000U, 0x03100000U));
    assert(minigl_rix_backend_add_triangle(&backend, &a, &b, &c));
    assert(minigl_rix_backend_end_draw(&backend, 0x03000000U, 0x03100000U));

    /* 24-bit clear depth normalisation: 0x00ffffff maps to 0xffff */
    assert(minigl_rix_backend_clear(&backend, 64U, 64U, 0x03000000U, 0x03100000U,
                                    GL_DEPTH_BUFFER_BIT, 0U, 0x00ffffffU));
    assert(minigl_rix_backend_drain(&backend));

    /* Test LESS/LEQUAL ordering preserved after quantization */
    uint32_t z24_1 = 0x00800000U;
    uint32_t z24_2 = 0x00800100U;
    uint16_t z16_1 = (uint16_t)(z24_1 >> 8U);
    uint16_t z16_2 = (uint16_t)(z24_2 >> 8U);
    assert(z16_1 < z16_2);
    assert(z16_1 <= z16_2);

    uint32_t z24_same1 = 0x00800010U;
    uint32_t z24_same2 = 0x00800080U;
    uint16_t z16_same1 = (uint16_t)(z24_same1 >> 8U);
    uint16_t z16_same2 = (uint16_t)(z24_same2 >> 8U);
    assert(z16_same1 == z16_same2);
    assert(!(z16_same2 < z16_same1));
    assert(z16_same2 <= z16_same1);

    /* Custom depth range */
    state.depth_near = 0x00333333U;
    state.depth_far  = 0x00ccccccU;
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_begin_draw(&backend, 64U, 64U, 0x03000000U, 0x03100000U));
    assert(minigl_rix_backend_add_triangle(&backend, &a, &b, &c));
    assert(minigl_rix_backend_end_draw(&backend, 0x03000000U, 0x03100000U));
    assert(minigl_rix_backend_drain(&backend));
}

/* The depth plane value of the first triangle descriptor in command buffer 0. */
static float first_triangle_depth(const struct model *model)
{
    const uint32_t *command = (const uint32_t *)model->command[0];
    size_t word;

    for (word = 0U; word < COMMAND_WORDS;) {
        uint32_t op = command[word] & 0xf0000000U;

        if (command[word] == (RIX_OP_TRIANGLE_STREAM | RIX_TRIANGLE_WORDS * 4U)) {
            float depth;

            memcpy(&depth, &command[word + 1U + RIX_WORD_DEPTH], sizeof(depth));
            return depth;
        }
        word += op == RIX_OP_RENDER_CONFIG ? 2U :
                op == RIX_OP_TRIANGLE_STREAM ? 1U + (command[word] & 0x3ffU) / 4U :
                op == RIX_OP_FOG_LUT_STREAM ? 65U :
                op == RIX_OP_TEXTURE_STREAM ? 1U + (command[word] & 0x7ffffU) : 1U;
    }
    assert(!"no triangle descriptor");
    return 0.0f;
}

/* One triangle whose third vertex has depth zc, drawn with the given offset
 * enables, factor and units, as a polygon or as a point's square.  Returns
 * whether RasterIX took it, with the depth plane value it received. */
static int offset_triangle(uint32_t offset_flags, float factor, float units, float zc,
                           int point, float *depth)
{
    static struct model model;
    MiniGLRixBackend backend;
    ZZ9KMiniGLPacketSetState state = state16();
    MiniGLRixVertex a = vertex(10.0f, 10.0f, 0xffffffffU);
    MiniGLRixVertex b = vertex(60.0f, 10.0f, 0xffffffffU);
    MiniGLRixVertex c = vertex(10.0f, 60.0f, 0xffffffffU);
    int added;

    c.z = zc;
    init_backend(&backend, &model, TEXTURE_SLOTS);
    state.enabled_flags = ZZ9K_MGL_STATE_DEPTH_TEST | ZZ9K_MGL_STATE_DEPTH_WRITE | offset_flags;
    state.depth_far = 0x00ffffffU;
    state.polygon_offset_factor = factor;
    state.polygon_offset_units = units;
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_NONE);
    assert(minigl_rix_backend_begin_draw(&backend, 64U, 64U, 0x03000000U, 0x03100000U));
    backend.primitive_triangles = (uint8_t)point;
    added = minigl_rix_backend_add_triangle(&backend, &a, &b, &c);
    backend.primitive_triangles = 0U;
    if (!added) {
        minigl_rix_backend_abort_draw(&backend);
        return 0;
    }
    assert(minigl_rix_backend_end_draw(&backend, 0x03000000U, 0x03100000U));
    assert(minigl_rix_backend_drain(&backend));
    *depth = first_triangle_depth(&model);
    return 1;
}

static float offset_triangle_depth(uint32_t offset_flags, float factor, float units, float zc)
{
    float depth;

    assert(offset_triangle(offset_flags, factor, units, zc, 0, &depth));
    return depth;
}

/* glPolygonOffset draws on RasterIX: a filled triangle's depth moves by
 * factor * max(|dz/dx|, |dz/dy|) + units / 65535, and offset values without
 * GL_POLYGON_OFFSET_FILL, or with only the line and point enables, move
 * nothing.  A point's square keeps its depth.  A plane the bias pushes past
 * 1 keeps its slope (RasterIX saturates per fragment), and a bias of 1 or
 * more in either direction gives the flat plane every fragment clamps to. */
static void test_polygon_offset_biases_fill_depth(void)
{
    const float flat = offset_triangle_depth(0U, 0.0f, 0.0f, 0.5f);
    /* dz/dy = 0.25 over 50 rows. */
    const float sloped = offset_triangle_depth(0U, 0.0f, 0.0f, 0.75f);
    float depth;

    assert(offset_triangle_depth(0U, 4.0f, 8.0f, 0.5f) == flat);
    assert(offset_triangle_depth(ZZ9K_MGL_STATE_POLYGON_OFFSET_LINE |
                                 ZZ9K_MGL_STATE_POLYGON_OFFSET_POINT,
                                 4.0f, 8.0f, 0.5f) == flat);
    assert(fabsf(offset_triangle_depth(ZZ9K_MGL_STATE_POLYGON_OFFSET_FILL, 0.0f, 655.35f, 0.5f) -
                 (flat + 0.01f)) < 1e-5f);
    assert(fabsf(offset_triangle_depth(ZZ9K_MGL_STATE_POLYGON_OFFSET_FILL, 2.0f, 0.0f, 0.75f) -
                 (sloped + 0.01f)) < 1e-5f);
    assert(fabsf(offset_triangle_depth(ZZ9K_MGL_STATE_POLYGON_OFFSET_FILL, -2.0f, -655.35f, 0.75f) -
                 (sloped - 0.02f)) < 1e-5f);
    assert(offset_triangle(ZZ9K_MGL_STATE_POLYGON_OFFSET_FILL, 0.0f, 655.35f, 0.5f, 1, &depth));
    assert(depth == flat);
    /* 0.995 + 0.01 leaves [0, 1] at the third vertex only: the plane is
     * moved, not tilted. */
    {
        const float edge = offset_triangle_depth(0U, 0.0f, 0.0f, 0.995f);

        assert(offset_triangle(ZZ9K_MGL_STATE_POLYGON_OFFSET_FILL, 0.0f, 655.35f, 0.995f, 0,
                               &depth));
        assert(fabsf(depth - (edge + 0.01f)) < 1e-5f);
    }
    /* A bias of 0.6 takes that vertex to 1.595, still a moved plane. */
    assert(offset_triangle(ZZ9K_MGL_STATE_POLYGON_OFFSET_FILL, 0.0f, 39321.0f, 0.995f, 0, &depth));
    {
        const float edge = offset_triangle_depth(0U, 0.0f, 0.0f, 0.995f);

        assert(fabsf(depth - (edge + 0.6f)) < 1e-4f);
    }
    assert(offset_triangle_depth(ZZ9K_MGL_STATE_POLYGON_OFFSET_FILL, 0.0f, -98302.5f, 0.75f) ==
           0.0f);
    assert(offset_triangle_depth(ZZ9K_MGL_STATE_POLYGON_OFFSET_FILL, 0.0f, 98302.5f, 0.75f) ==
           1.0f);
}

/* RasterIX masks whole bytes of its RGB565 pixels, so a colour mask that
 * keeps some of red, green and blue but not all stays on the CPU, for draws
 * and clears.  Alpha alone does not matter: RGB565 stores none. */
static void test_partial_rgb_mask_stays_on_cpu(void)
{
    static const struct { uint32_t mask; int hardware; } cases[] = {
        { 0xfU, 1 }, { 0x7U, 1 }, { 0x8U, 1 }, { 0x0U, 1 },
        { 0xdU, 0 }, { 0xeU, 0 }, { 0xbU, 0 }, { 0x1U, 0 }, { 0x6U, 0 }
    };
    static struct model model;
    MiniGLRixBackend backend;
    ZZ9KMiniGLPacketSetState state = state16();
    size_t k;

    init_backend(&backend, &model, TEXTURE_SLOTS);
    for (k = 0U; k < sizeof(cases) / sizeof(cases[0]); ++k) {
        int clear_hardware = cases[k].hardware && (cases[k].mask & 7U) == 7U;

        state.color_mask = cases[k].mask;
        minigl_rix_backend_set_state(&backend, &state);
        assert(minigl_rix_backend_begin_draw(&backend, 64U, 64U, 0x03000000U, 0x03100000U) ==
               cases[k].hardware);
        if (cases[k].hardware)
            assert(minigl_rix_backend_end_draw(&backend, 0x03000000U, 0x03100000U));
        assert(minigl_rix_backend_clear(&backend, 64U, 64U, 0x03000000U, 0x03100000U,
                                        GL_COLOR_BUFFER_BIT, 0U, 0U) == clear_hardware);
        assert(minigl_rix_backend_drain(&backend));
    }
}

/* ---- Fog on RasterIX ---- */

#define FOG_EXP 0x0800U
#define FOG_EXP2 0x0801U
#define FOG_COLOR 0x336699ffU

static void fog_identity(float m[16])
{
    memset(m, 0, 16U * sizeof(float));
    m[0] = m[5] = m[10] = m[15] = 1.0f;
}

/* glFrustum with a symmetric window: the fourth row is (0, 0, -1, 0). */
static void fog_frustum(float m[16], float near_distance, float far_distance)
{
    memset(m, 0, 16U * sizeof(float));
    m[0] = 1.0f;
    m[5] = 1.0f;
    m[10] = -(far_distance + near_distance) / (far_distance - near_distance);
    m[11] = -1.0f;
    m[14] = -2.0f * far_distance * near_distance / (far_distance - near_distance);
}

/* The backend's near distance of a frustum, and the plane factor it derives. */
static float fog_near_of(const float projection[16])
{
    return projection[14] / (projection[10] - 1.0f);
}

static float fog_plane_factor(const float projection[16])
{
    return fog_near_of(projection) * 0.25f;
}

/* The fog base distance b the backend picks (p = b / d): a quarter of the
 * near distance n, or for a linear fog that is 1 up to its start, half the
 * start but no more than n. */
static float fog_base_of(const float projection[16], uint32_t mode, float start, float end)
{
    float near_distance = fog_near_of(projection);
    float base = near_distance * 0.25f;

    if (mode == GL_LINEAR && start < end && start * 0.5f > base)
        base = start * 0.5f < near_distance ? start * 0.5f : near_distance;
    return base;
}

/* The CPU rasterizer's fog factor (apply_fog in minigl_raster.c). */
static float fog_expected(uint32_t mode, float start, float end, float density, float distance)
{
    float f;

    if (mode == FOG_EXP)
        f = expf(-density * distance);
    else if (mode == FOG_EXP2)
        f = expf(-(density * distance) * (density * distance));
    else
        f = (end - distance) / (end - start);
    return f < 0.0f ? 0.0f : (f > 1.0f ? 1.0f : f);
}

static ZZ9KMiniGLPacketSetState fog_state(uint32_t mode, float start, float end, float density)
{
    ZZ9KMiniGLPacketSetState state = state16();

    state.enabled_flags = ZZ9K_MGL_STATE_FOG;
    state.fog_mode = mode;
    state.fog_start = start;
    state.fog_end = end;
    state.fog_density = density;
    state.fog_color = FOG_COLOR;
    return state;
}

#define FOG_SCAN_TRIANGLES 16U

struct fog_scan {
    unsigned colors, luts, triangles, feature_writes, fog_feature_writes;
    uint32_t features, color, lut[64];
    /* Per triangle: its w plane and the x and y gradients of it as float
     * bits, the feature word in force, and the fog colour and table writes
     * that came before it. */
    uint32_t w[FOG_SCAN_TRIANGLES][3];
    uint32_t features_before[FOG_SCAN_TRIANGLES];
    unsigned colors_before[FOG_SCAN_TRIANGLES], luts_before[FOG_SCAN_TRIANGLES];
    uint32_t color_before[FOG_SCAN_TRIANGLES], fragment_before[FOG_SCAN_TRIANGLES];
    uint32_t environment_before[FOG_SCAN_TRIANGLES], fragment, environment;
    uint32_t words[FOG_SCAN_TRIANGLES][RIX_TRIANGLE_WORDS];
};

static void fog_scan_buffer(const struct model *model, unsigned buffer, struct fog_scan *scan)
{
    const uint32_t *command = (const uint32_t *)model->command[buffer];
    size_t word;

    memset(scan, 0, sizeof(*scan));
    for (word = 0U; word < COMMAND_WORDS;) {
        uint32_t op = command[word] & 0xf0000000U;

        if (command[word] == (RIX_OP_RENDER_CONFIG | RIX_REG_FEATURE_ENABLE)) {
            scan->features = command[word + 1U];
            ++scan->feature_writes;
            if ((scan->features & RIX_FEATURE_FOG) != 0U)
                ++scan->fog_feature_writes;
        } else if (command[word] == (RIX_OP_RENDER_CONFIG | RIX_REG_FOG_COLOR)) {
            scan->color = command[word + 1U];
            ++scan->colors;
        } else if (command[word] == (RIX_OP_RENDER_CONFIG | RIX_REG_FRAGMENT_PIPELINE)) {
            scan->fragment = command[word + 1U];
        } else if (command[word] == (RIX_OP_RENDER_CONFIG | RIX_REG_TMU0_TEX_ENV)) {
            scan->environment = command[word + 1U];
        } else if (op == RIX_OP_FOG_LUT_STREAM) {
            memcpy(scan->lut, &command[word + 1U], sizeof(scan->lut));
            ++scan->luts;
        } else if (command[word] == (RIX_OP_TRIANGLE_STREAM | RIX_TRIANGLE_WORDS * 4U)) {
            if (scan->triangles < FOG_SCAN_TRIANGLES) {
                unsigned t = scan->triangles;

                scan->w[t][0] = command[word + 1U + RIX_WORD_DEPTH + 1U];
                scan->w[t][1] = command[word + 1U + RIX_WORD_DEPTH_X + 1U];
                scan->w[t][2] = command[word + 1U + RIX_WORD_DEPTH_Y + 1U];
                scan->features_before[t] = scan->features;
                scan->colors_before[t] = scan->colors;
                scan->luts_before[t] = scan->luts;
                scan->color_before[t] = scan->color;
                scan->fragment_before[t] = scan->fragment;
                scan->environment_before[t] = scan->environment;
                memcpy(scan->words[t], &command[word + 1U], sizeof(scan->words[t]));
            }
            ++scan->triangles;
        }
        word += op == RIX_OP_RENDER_CONFIG ? 2U :
                op == RIX_OP_TRIANGLE_STREAM ? 1U + (command[word] & 0x3ffU) / 4U :
                op == RIX_OP_FOG_LUT_STREAM ? 65U :
                op == RIX_OP_TEXTURE_STREAM ? 1U + (command[word] & 0x7ffffU) : 1U;
    }
}

static void fog_scan_stream(const struct model *model, struct fog_scan *scan)
{
    fog_scan_buffer(model, 0U, scan);
}

static float fog_float(uint32_t bits)
{
    float value;

    memcpy(&value, &bits, sizeof(value));
    return value;
}

static void fog_draw_triangle(MiniGLRixBackend *backend, const float w[3])
{
    MiniGLRixVertex a = vertex(10.0f, 10.0f, 0xff0000ffU);
    MiniGLRixVertex b = vertex(60.0f, 10.0f, 0x00ff00ffU);
    MiniGLRixVertex c = vertex(10.0f, 60.0f, 0x0000ffffU);

    a.reciprocal_w = w[0];
    b.reciprocal_w = w[1];
    c.reciprocal_w = w[2];
    assert(minigl_rix_backend_begin_draw(backend, 64U, 64U, 0x03000000U, 0x03100000U));
    assert(minigl_rix_backend_add_triangle(backend, &a, &b, &c));
    assert(minigl_rix_backend_end_draw(backend, 0x03000000U, 0x03100000U));
}

/* One triangle with reciprocal w `w` under the given matrices and state.
 * Returns the backend's fallback reason; when it is none the draw has been
 * recorded and replayed into `scan`, otherwise begin_draw refused it. */
static uint32_t fog_run(const ZZ9KMiniGLPacketSetState *state, const float *modelview,
                        const float *projection, const float w[3], struct fog_scan *scan)
{
    static struct model model;
    MiniGLRixBackend backend;
    uint32_t reason;

    init_backend(&backend, &model, TEXTURE_SLOTS);
    minigl_rix_backend_set_projection(&backend, modelview, projection);
    minigl_rix_backend_set_state(&backend, state);
    reason = minigl_rix_backend_eval_fallback(&backend);
    if (reason != ZZ9K_MGL_FALLBACK_NONE) {
        assert(!minigl_rix_backend_begin_draw(&backend, 64U, 64U, 0x03000000U, 0x03100000U));
        return reason;
    }
    fog_draw_triangle(&backend, w);
    assert(minigl_rix_backend_drain(&backend));
    fog_scan_stream(&model, scan);
    return reason;
}

/* GL fog on a perspective projection draws on RasterIX: the fog feature bit,
 * the fog colour, and a table of the CPU's factor at the distances the plane
 * stands for.  Point i of the table is W = 2^i, which is the eye distance
 * b * 2^i for the fog base b (n / 4 for exponential fog; for the linear fog
 * here, which starts at 4, the near distance). */
static void test_fog_draws_on_rasterix(void)
{
    static const struct { uint32_t mode; float start, end, density; } fogs[] = {
        { GL_LINEAR, 4.0f, 40.0f, 0.0f },
        { FOG_EXP, 0.0f, 0.0f, 0.5f },
        { FOG_EXP2, 0.0f, 0.0f, 0.3f },
    };
    /* Near distances of 1 and 0.25: the table follows the projection. */
    static const float nears[] = { 1.0f, 0.25f };
    const float constant_w[3] = { 0.25f, 0.25f, 0.25f };
    float modelview[16], projection[16];
    size_t fog, near_index;

    fog_identity(modelview);
    for (near_index = 0U; near_index < 2U; ++near_index) {
        fog_frustum(projection, nears[near_index], 64.0f);
        for (fog = 0U; fog < sizeof(fogs) / sizeof(fogs[0]); ++fog) {
            ZZ9KMiniGLPacketSetState state = fog_state(fogs[fog].mode, fogs[fog].start,
                                                       fogs[fog].end, fogs[fog].density);
            struct fog_scan scan;
            float base = fog_base_of(projection, fogs[fog].mode, fogs[fog].start,
                                     fogs[fog].end);
            unsigned i;

            assert(fog_run(&state, modelview, projection, constant_w, &scan) ==
                   ZZ9K_MGL_FALLBACK_NONE);
            assert((scan.features_before[0] & RIX_FEATURE_FOG) != 0U);
            assert(scan.colors == 1U && scan.color == FOG_COLOR);
            assert(scan.luts == 1U && scan.triangles == 1U);
            for (i = 0U; i < 33U; ++i) {
                float expected = fog_expected(fogs[fog].mode, fogs[fog].start, fogs[fog].end,
                                              fogs[fog].density, ldexpf(base, (int)i));
                float value = (float)(int32_t)scan.lut[2U * i + 1U] / 1073741824.0f;

                assert(fabsf(value - expected) < 1e-5f);
                if (i < 32U) {
                    float next = fog_expected(fogs[fog].mode, fogs[fog].start, fogs[fog].end,
                                              fogs[fog].density, ldexpf(base, (int)i + 1));

                    assert(fabsf((float)(int32_t)scan.lut[2U * i] / 4194304.0f -
                                 (next - expected)) < 1e-5f);
                }
            }
        }
    }
}

/* A fogged lightmap draw takes three passes over all its triangles: unit 0
 * fogged toward black, unit 1 multiplied in without fog, and black fogged
 * toward the fog colour added from the first pass's triangles. */
static void test_fogged_lightmap_adds_the_fog_last(void)
{
    static struct model model;
    MiniGLRixBackend backend;
    ZZ9KMiniGLPacketSetState state = fog_state(GL_LINEAR, 4.0f, 40.0f, 0.0f);
    MiniGLRixVertex v[4] = {
        vertex(10.0f, 10.0f, 0xff8040ffU), vertex(60.0f, 10.0f, 0xff8040ffU),
        vertex(10.0f, 60.0f, 0xff8040ffU), vertex(60.0f, 60.0f, 0xff8040ffU)
    };
    static const uint32_t texels[16] = { 0x808080ffU };
    float modelview[16], projection[16];
    struct fog_scan scan;
    size_t estimate;
    unsigned i;

    fog_identity(modelview);
    fog_frustum(projection, 1.0f, 64.0f);
    init_backend(&backend, &model, TEXTURE_SLOTS);
    minigl_rix_backend_set_projection(&backend, modelview, projection);
    for (i = 1U; i <= 2U; ++i) {
        assert(minigl_rix_backend_upload_texture(&backend, i, 0U, texels, 4U, 4U,
                                                 ZZ9K_MGL_TEX_INTERNAL_RGB));
        minigl_rix_backend_tex_params(&backend, i, GL_LINEAR, GL_LINEAR, GL_REPEAT, GL_REPEAT);
        minigl_rix_backend_bind_texture(&backend, i - 1U, i);
    }
    state.enabled_flags |= ZZ9K_MGL_STATE_TEXTURE_2D_0 | ZZ9K_MGL_STATE_TEXTURE_2D_1 |
                           ZZ9K_MGL_STATE_DEPTH_TEST | ZZ9K_MGL_STATE_DEPTH_WRITE;
    state.depth_func = ZZ9K_MGL_WIRE_LEQUAL;
    state.tex_env_mode[0] = state.tex_env_mode[1] = GL_MODULATE;
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_NONE);
    for (i = 0U; i < 4U; ++i) {
        v[i].reciprocal_w = 0.1f + 0.05f * (float)i;
        v[i].s1 = 0.25f * (float)i;
    }
    assert(minigl_rix_backend_begin_draw(&backend, 64U, 64U, 0x03000000U, 0x03100000U));
    assert(minigl_rix_backend_add_triangle(&backend, &v[0], &v[1], &v[2]));
    assert(minigl_rix_backend_add_triangle(&backend, &v[2], &v[1], &v[3]));
    assert(minigl_rix_backend_end_draw(&backend, 0x03000000U, 0x03100000U));
    estimate = backend.command_words_estimate;
    assert(minigl_rix_backend_drain(&backend));
    fog_scan_stream(&model, &scan);
    assert(scan.triangles == 6U && scan.luts == 1U && scan.colors == 2U);
    for (i = 0U; i < 6U; ++i) {
        const unsigned pass = i / 2U;

        assert(scan.luts_before[i] == 1U);
        assert(((scan.features_before[i] & RIX_FEATURE_FOG) != 0U) == (pass != 1U));
        assert(((scan.features_before[i] & RIX_FEATURE_BLEND) != 0U) == (pass != 0U));
        assert(scan.color_before[i] == (pass == 2U ? FOG_COLOR : (FOG_COLOR & 0xffU)));
        assert(scan.fragment_before[i] == scan.fragment_before[pass * 2U]);
    }
    assert(scan.fragment_before[0] != scan.fragment_before[2] &&
           scan.fragment_before[2] != scan.fragment_before[4]);
    assert(scan.environment_before[4] != scan.environment_before[0]);
    assert(memcmp(scan.words[4], scan.words[0], 2U * sizeof(scan.words[0])) == 0);
    assert(memcmp(scan.words[2], scan.words[0], sizeof(scan.words[0])) != 0);
    assert(backend.submitted_command_words[0] <= estimate + 64U);

    /* Without a batched first pass, and under a projection whose distance each
     * primitive brings, the terms cannot be separated. */
    state.depth_func = ZZ9K_MGL_WIRE_GEQUAL;
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_FOG);
    state.depth_func = ZZ9K_MGL_WIRE_LEQUAL;
    minigl_rix_backend_set_state(&backend, &state);
    minigl_rix_backend_set_projection(&backend, modelview, modelview);
    assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_FOG);
}

/* The w plane carries reciprocal w times s * n / 4, so the plane is 0.25 at the
 * near distance and falls off as 1 / distance, whatever the projection's n. */
static void test_fog_plane_is_scaled_reciprocal_w(void)
{
    const ZZ9KMiniGLPacketSetState fogged = fog_state(FOG_EXP, 0.0f, 0.0f, 0.5f);
    ZZ9KMiniGLPacketSetState plain = fogged;
    const float constant_w[3] = { 0.25f, 0.25f, 0.25f };
    /* Distances 1, 2 and 4 of a near distance of 1: a plane that varies. */
    const float varying_w[3] = { 1.0f, 0.5f, 0.25f };
    float modelview[16], projection[16];
    struct fog_scan on, off;
    unsigned i;

    plain.enabled_flags &= ~ZZ9K_MGL_STATE_FOG;
    fog_identity(modelview);
    fog_frustum(projection, 2.0f, 64.0f);
    {
        const float k = fog_plane_factor(projection);

        assert(fog_run(&fogged, modelview, projection, constant_w, &on) == ZZ9K_MGL_FALLBACK_NONE);
        assert(fog_float(on.w[0][0]) == 0.25f * k);
        assert(fog_run(&fogged, modelview, projection, varying_w, &on) == ZZ9K_MGL_FALLBACK_NONE);
        assert(fog_run(&plain, modelview, projection, varying_w, &off) == ZZ9K_MGL_FALLBACK_NONE);
        for (i = 0U; i < 3U; ++i) {
            float expected = fog_float(off.w[0][i]) * k;

            assert(fabsf(fog_float(on.w[0][i]) - expected) <= 1e-5f * fabsf(expected));
        }
    }
    /* A vertex at the near plane (clip w 2) gets 0.25: below the 0.5 from which
     * the unit reads no fog, and nothing nearer is visible. */
    {
        const float at_near[3] = { 0.5f, 0.5f, 0.5f };

        assert(fog_run(&fogged, modelview, projection, at_near, &on) == ZZ9K_MGL_FALLBACK_NONE);
        assert(fog_float(on.w[0][0]) == 0.5f * fog_plane_factor(projection));
        assert(fog_float(on.w[0][0]) < 0.5f);
    }
}

/* The fog unit's lookup (FunctionInterpolator.v): the plane value, truncated to
 * S1.15, is a float x = 1 / W.  From 0.5 up the factor is 1, at or below
 * zero it is 0, and otherwise entry 126 - exponent(x) is interpolated on the
 * top 8 mantissa bits, linearly in x. */
static float fog_unit_factor(const uint32_t lut[64], float plane)
{
    int32_t q = (int32_t)floorf(plane * 32768.0f);
    float x;
    uint32_t bits, entry, mantissa;
    int32_t m, b, value;

    if (q <= 0)
        return 0.0f;
    x = (float)q / 32768.0f;
    if (x >= 0.5f)
        return 1.0f;
    memcpy(&bits, &x, sizeof(bits));
    entry = 126U - ((bits >> 23) & 0xffU);
    mantissa = (bits >> 15) & 0xffU;
    m = (int32_t)lut[2U * entry] >> 8;
    b = (int32_t)lut[2U * entry + 1U] >> 8;
    value = m * (int32_t)(256U - mantissa) + b;
    return value < 0 ? 0.0f : (float)value / 4194304.0f;
}

/* What the unit makes of the plane the backend writes, against the CPU's
 * factor: geometry on the near plane is fogged like the CPU fogs it (a plane of
 * exactly 0.5 would read as no fog), and the table points are met exactly. */
static void test_fog_unit_reads_the_plane_the_backend_writes(void)
{
    static const float distances[] = { 1.0f, 2.0f, 4.0f, 8.0f, 16.0f };
    float modelview[16], projection[16];
    unsigned i, mode;

    fog_identity(modelview);
    /* Near 1, far 3, linear fog 0 to 0.5: everything on or past the near plane
     * is fully fogged. */
    fog_frustum(projection, 1.0f, 3.0f);
    for (i = 0U; i < 3U; ++i) {
        ZZ9KMiniGLPacketSetState state = fog_state(GL_LINEAR, 0.0f, 0.5f, 0.0f);
        const float w[3] = { 1.0f / distances[i], 1.0f / distances[i], 1.0f / distances[i] };
        struct fog_scan scan;

        assert(fog_run(&state, modelview, projection, w, &scan) == ZZ9K_MGL_FALLBACK_NONE);
        assert(fog_float(scan.w[0][0]) < 0.5f);
        assert(fog_unit_factor(scan.lut, fog_float(scan.w[0][0])) < 1e-3f);
    }
    fog_frustum(projection, 1.0f, 64.0f);
    for (mode = 0U; mode < 3U; ++mode) {
        const uint32_t modes[3] = { GL_LINEAR, FOG_EXP, FOG_EXP2 };
        ZZ9KMiniGLPacketSetState state = fog_state(modes[mode], 1.0f, 40.0f, 0.3f);

        for (i = 0U; i < sizeof(distances) / sizeof(distances[0]); ++i) {
            const float w[3] = { 1.0f / distances[i], 1.0f / distances[i], 1.0f / distances[i] };
            struct fog_scan scan;
            float expected = fog_expected(modes[mode], 1.0f, 40.0f, 0.3f, distances[i]);
            float got;

            assert(fog_run(&state, modelview, projection, w, &scan) == ZZ9K_MGL_FALLBACK_NONE);
            got = fog_unit_factor(scan.lut, fog_float(scan.w[0][0]));
            assert(fabsf(got - expected) < 5e-3f);
        }
    }
}


/* The largest difference between the unit's factor and the CPU's over eye
 * distances from `from` to `to` (geometric steps), for a draw whose plane is
 * `near_plane` at the distance `near_distance`. */
static float fog_unit_error(const struct fog_scan *scan, float near_plane, float near_distance,
                            float start, float end, float from, float to)
{
    float worst = 0.0f;
    unsigned k;

    for (k = 0U; k <= 4096U; ++k) {
        float distance = from * powf(to / from, (float)k / 4096.0f);
        float got = fog_unit_factor(scan->lut, near_plane * near_distance / distance);
        float error = fabsf(got - fog_expected(GL_LINEAR, start, end, 0.0f, distance));

        if (error > worst)
            worst = error;
    }
    return worst;
}

/* Linear fog is 1 up to its start, so one that starts at twice the near
 * distance n or later puts b = n in the plane instead of n / 4: the plane is
 * n / d, 1 on the near plane, the table points are n * 2^i and the plane
 * reads zero from n * 2^15 instead of n * 2^13.  A fog from 0.3 to 1 times a
 * far plane at 10000 n, past the old reach, draws on RasterIX; through the
 * unit model it matches the CPU at the table points and stays within the
 * octave interpolation and the S1.15 step of the plane everywhere else.  A far
 * plane at 50000 n is past the new reach and stays on the CPU. */
static void test_fog_linear_base(void)
{
    float modelview[16], projection[16];
    struct fog_scan scan;
    ZZ9KMiniGLPacketSetState state;
    unsigned i;

    fog_identity(modelview);
    fog_frustum(projection, 0.1f, 1000.0f);
    state = fog_state(GL_LINEAR, 300.0f, 1000.0f, 0.0f);
    {
        /* Every vertex on the near plane: reciprocal clip w 1 / n. */
        const float at_near[3] = { 10.0f, 10.0f, 10.0f };

        assert(fog_run(&state, modelview, projection, at_near, &scan) ==
               ZZ9K_MGL_FALLBACK_NONE);
    }
    assert(fabsf(fog_float(scan.w[0][0]) - 1.0f) < 1e-6f);
    for (i = 0U; i < 33U; ++i) {
        float expected = fog_expected(GL_LINEAR, 300.0f, 1000.0f, 0.0f, ldexpf(0.1f, (int)i));

        assert(fabsf((float)(int32_t)scan.lut[2U * i + 1U] / 1073741824.0f - expected) < 1e-5f);
        if (i >= 12U && i <= 13U) {
            /* Distances 409.6 and 819.2, inside the fog: the plane steps
             * there are exact powers of two. */
            assert(fabsf(fog_unit_factor(scan.lut, ldexpf(1.0f, -(int)i)) - expected) < 1e-3f);
        }
    }
    assert(fog_unit_error(&scan, fog_float(scan.w[0][0]), 0.1f, 300.0f, 1000.0f,
                          0.1f, 1000.0f) < 0.25f);

    /* The same fog shape at far / n = 100 has 128 times the plane steps
     * across its band: what remains is the table's octave interpolation. */
    fog_frustum(projection, 1.0f, 100.0f);
    state = fog_state(GL_LINEAR, 30.0f, 100.0f, 0.0f);
    {
        const float at_near[3] = { 1.0f, 1.0f, 1.0f };

        assert(fog_run(&state, modelview, projection, at_near, &scan) ==
               ZZ9K_MGL_FALLBACK_NONE);
    }
    assert(fabsf(fog_float(scan.w[0][0]) - 1.0f) < 1e-6f);
    assert(fog_unit_error(&scan, 1.0f, 1.0f, 30.0f, 100.0f, 1.0f, 100.0f) < 0.15f);

    /* A start below 2 n takes half the start: the plane reads 0.5, which is
     * no fog, exactly at the start. */
    state = fog_state(GL_LINEAR, 1.0f, 50.0f, 0.0f);
    {
        const float at_near[3] = { 1.0f, 1.0f, 1.0f };

        assert(fog_run(&state, modelview, projection, at_near, &scan) ==
               ZZ9K_MGL_FALLBACK_NONE);
    }
    assert(fog_float(scan.w[0][0]) == 0.5f);
    assert(fog_unit_factor(scan.lut, 0.5f) == 1.0f);

    /* Past n * 2^15 the plane reads zero while the CPU still lets light
     * through. */
    fog_frustum(projection, 0.1f, 5000.0f);
    state = fog_state(GL_LINEAR, 1500.0f, 5000.0f, 0.0f);
    {
        const float w[3] = { 1.0f, 1.0f, 1.0f };

        assert(fog_run(&state, modelview, projection, w, &scan) == ZZ9K_MGL_FALLBACK_FOG);
    }
}

/* A draw without fog is what it was: no fog bit, colour or table, and the
 * reciprocal w untouched, with or without a perspective projection and after
 * fog was on. */
static void test_fog_off_draws_unchanged(void)
{
    static struct model model;
    MiniGLRixBackend backend;
    ZZ9KMiniGLPacketSetState state = fog_state(FOG_EXP, 0.0f, 0.0f, 0.5f);
    const float w[3] = { 0.75f, 0.5f, 0.25f };
    float modelview[16], projection[16];
    struct fog_scan scan, reference;
    unsigned i;

    fog_identity(modelview);
    fog_frustum(projection, 1.0f, 64.0f);
    state.enabled_flags = 0U;
    assert(fog_run(&state, modelview, projection, w, &reference) == ZZ9K_MGL_FALLBACK_NONE);
    assert((reference.features_before[0] & RIX_FEATURE_FOG) == 0U);
    assert(reference.colors == 0U && reference.luts == 0U);

    /* No projection known: the same words. */
    assert(fog_run(&state, modelview, modelview, w, &scan) == ZZ9K_MGL_FALLBACK_NONE);
    assert(memcmp(&scan, &reference, sizeof(scan)) == 0);

    /* Fog on, then off again on the same backend. */
    state.enabled_flags = ZZ9K_MGL_STATE_FOG;
    init_backend(&backend, &model, TEXTURE_SLOTS);
    minigl_rix_backend_set_projection(&backend, modelview, projection);
    minigl_rix_backend_set_state(&backend, &state);
    fog_draw_triangle(&backend, w);
    state.enabled_flags = 0U;
    minigl_rix_backend_set_state(&backend, &state);
    fog_draw_triangle(&backend, w);
    assert(minigl_rix_backend_drain(&backend));
    fog_scan_stream(&model, &scan);
    assert(scan.triangles == 2U && scan.luts == 1U && scan.luts_before[1] == 1U);
    assert(scan.w[0][0] != reference.w[0][0]);
    /* The second triangle is the unfogged one: its w plane is the plain
     * reciprocal w, and the last state wrote no fog bit. */
    for (i = 0U; i < 3U; ++i)
        assert(scan.w[1][i] == reference.w[0][i]);
    assert((scan.features_before[0] & RIX_FEATURE_FOG) != 0U);
    assert((scan.features_before[1] & RIX_FEATURE_FOG) == 0U);
}

/* Fog stays on the CPU where the plane cannot stand for the eye distance, for
 * a mode GL does not have, for a second pass and for a fog the plane cannot
 * reproduce; each draw then reports the fog reason and is refused. */
static void test_fog_cpu_cases(void)
{
    const float w[3] = { 0.25f, 0.25f, 0.25f };
    float modelview[16], bent[16], projection[16], ortho[16], off_axis[16], oblique[16];
    float infinite[16], backwards[16];
    struct fog_scan scan;
    ZZ9KMiniGLPacketSetState state = fog_state(FOG_EXP, 0.0f, 0.0f, 0.5f);

    fog_identity(modelview);
    fog_identity(bent);
    bent[3] = 0.1f;
    fog_frustum(projection, 1.0f, 64.0f);
    fog_identity(ortho);
    ortho[10] = -0.02f;
    ortho[14] = -1.0f;
    memcpy(off_axis, projection, sizeof(off_axis));
    off_axis[8] = 0.5f;
    off_axis[9] = -0.25f;
    memcpy(oblique, projection, sizeof(oblique));
    oblique[2] = 0.1f;
    /* gluPerspective with an infinite far plane. */
    memcpy(infinite, projection, sizeof(infinite));
    infinite[10] = -1.0f;
    infinite[14] = -2.0f;
    /* The fourth row (0, 0, +1, 0): the clip w grows with z, not with -z. */
    memcpy(backwards, projection, sizeof(backwards));
    backwards[11] = 1.0f;

    /* Draws: a frustum, one with an off-centre window (it moves x and y only)
     * and an infinite far plane under a fog that is gone long before. */
    assert(fog_run(&state, modelview, projection, w, &scan) == ZZ9K_MGL_FALLBACK_NONE);
    assert(fog_run(&state, modelview, off_axis, w, &scan) == ZZ9K_MGL_FALLBACK_NONE);
    assert(fog_run(&state, modelview, infinite, w, &scan) == ZZ9K_MGL_FALLBACK_NONE);
    assert(fog_float(scan.w[0][0]) == 0.25f * fog_plane_factor(infinite));

    /* Orthographic projections (an identity one too) take each vertex's
     * distance (test_fog_orthographic_distances).  Other projections, or a
     * modelview that changes w, stay on the CPU. */
    assert(fog_run(&state, modelview, ortho, w, &scan) == ZZ9K_MGL_FALLBACK_NONE);
    assert(fog_run(&state, modelview, modelview, w, &scan) == ZZ9K_MGL_FALLBACK_NONE);
    assert(fog_run(&state, bent, ortho, w, &scan) == ZZ9K_MGL_FALLBACK_FOG);
    assert(fog_run(&state, modelview, oblique, w, &scan) == ZZ9K_MGL_FALLBACK_FOG);
    assert(fog_run(&state, modelview, backwards, w, &scan) == ZZ9K_MGL_FALLBACK_FOG);
    assert(fog_run(&state, bent, projection, w, &scan) == ZZ9K_MGL_FALLBACK_FOG);

    /* Modes GL does not have. */
    state.fog_mode = 0U;
    assert(fog_run(&state, modelview, projection, w, &scan) == ZZ9K_MGL_FALLBACK_FOG);
    state.fog_mode = 0x2600U;
    assert(fog_run(&state, modelview, projection, w, &scan) == ZZ9K_MGL_FALLBACK_FOG);
    state.fog_mode = FOG_EXP;

    /* Past b * 2^15 the plane reads zero, which fogs fully: n * 2^13 for
     * exponential fog.  An unbounded far plane lets a draw get there, so a fog
     * that is still visible stays on the CPU; the bounded frustum never gets
     * there. */
    state.fog_density = 1e-5f;
    assert(fog_run(&state, modelview, projection, w, &scan) == ZZ9K_MGL_FALLBACK_NONE);
    assert(fog_run(&state, modelview, infinite, w, &scan) == ZZ9K_MGL_FALLBACK_FOG);
    state.fog_density = 0.0f;
    assert(fog_run(&state, modelview, infinite, w, &scan) == ZZ9K_MGL_FALLBACK_FOG);
    state.fog_mode = FOG_EXP2;
    state.fog_density = 1e-4f;
    assert(fog_run(&state, modelview, infinite, w, &scan) == ZZ9K_MGL_FALLBACK_FOG);
    state.fog_density = 3e-4f;
    assert(fog_run(&state, modelview, infinite, w, &scan) == ZZ9K_MGL_FALLBACK_NONE);
    /* Linear fog from 100 takes the base n = 1, so its reach is 32768. */
    state = fog_state(GL_LINEAR, 100.0f, 40000.0f, 0.0f);
    assert(fog_run(&state, modelview, infinite, w, &scan) == ZZ9K_MGL_FALLBACK_FOG);
    state.fog_end = 32000.0f;
    assert(fog_run(&state, modelview, infinite, w, &scan) == ZZ9K_MGL_FALLBACK_NONE);
    /* From 0.25 it takes n / 4 again, and its reach is 8192. */
    state = fog_state(GL_LINEAR, 0.25f, 20000.0f, 0.0f);
    assert(fog_run(&state, modelview, infinite, w, &scan) == ZZ9K_MGL_FALLBACK_FOG);
    state.fog_end = 8000.0f;
    assert(fog_run(&state, modelview, infinite, w, &scan) == ZZ9K_MGL_FALLBACK_NONE);
    /* A fog that comes back past the end. */
    state.fog_start = 16000.0f;
    state.fog_end = 100.0f;
    assert(fog_run(&state, modelview, infinite, w, &scan) == ZZ9K_MGL_FALLBACK_FOG);
    /* A fog that rises past the end but is still small at the reach: the whole
     * tail up to the far plane counts, not only its first point.  Beyond the
     * reach the plane reads zero, so geometry at 1e6 would be fogged fully. */
    {
        float deep[16];

        fog_frustum(deep, 1.0f, 2000000.0f);
        state = fog_state(GL_LINEAR, 1000000.0f, 100.0f, 0.0f);
        assert(fog_expected(GL_LINEAR, 1000000.0f, 100.0f, 0.0f, 8192.0f) < 1.0f / 64.0f);
        assert(fog_run(&state, modelview, deep, w, &scan) == ZZ9K_MGL_FALLBACK_FOG);
        assert(fog_run(&state, modelview, infinite, w, &scan) == ZZ9K_MGL_FALLBACK_FOG);
        /* The same far plane with a fog that falls to nothing is fine. */
        state = fog_state(GL_LINEAR, 100.0f, 8000.0f, 0.0f);
        assert(fog_run(&state, modelview, deep, w, &scan) == ZZ9K_MGL_FALLBACK_NONE);
    }

    /* A second pass would fog its terms separately. */
    state = fog_state(FOG_EXP, 0.0f, 0.0f, 0.5f);
    state.enabled_flags |= ZZ9K_MGL_STATE_TEXTURE_2D_0 | ZZ9K_MGL_STATE_TEXTURE_2D_1;
    assert(fog_run(&state, modelview, projection, w, &scan) == ZZ9K_MGL_FALLBACK_FOG);
    state = fog_state(FOG_EXP, 0.0f, 0.0f, 0.5f);
    state.gl13_flags = ZZ9K_MGL_GL13_SECONDARY;
    assert(fog_run(&state, modelview, projection, w, &scan) == ZZ9K_MGL_FALLBACK_FOG);
}

/* Under an orthographic projection each triangle is fogged at the distance of
 * its vertices: the plane is the constant 1/4 and the op's table holds the
 * CPU's factor of that distance at every point.  A triangle at another
 * distance continues the draw in an op with its own table, a later draw at the
 * same distance keeps the table, and a triangle whose vertices lie at
 * different distances sends the draw to the CPU until part of it has been
 * submitted. */
static void test_fog_orthographic_distances(void)
{
    static struct model model;
    MiniGLRixBackend backend;
    ZZ9KMiniGLPacketSetState state = fog_state(FOG_EXP2, 0.0f, 0.0f, 1.6651f);
    float modelview[16], ortho[16];
    MiniGLRixVertex a = vertex(10.0f, 10.0f, 0xff0000ffU);
    MiniGLRixVertex b = vertex(60.0f, 10.0f, 0x00ff00ffU);
    MiniGLRixVertex c = vertex(10.0f, 60.0f, 0x0000ffffU);
    MiniGLRixVertex d = vertex(60.0f, 60.0f, 0xffffffffU);
    struct fog_scan scan;
    float expected;
    unsigned t, i;

    fog_identity(modelview);
    fog_identity(ortho);
    ortho[10] = -0.02f;
    ortho[14] = -1.0f;
    init_backend(&backend, &model, TEXTURE_SLOTS);
    minigl_rix_backend_set_projection(&backend, modelview, ortho);
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_NONE);
    a.fog = b.fog = c.fog = d.fog = 0.5f;
    assert(minigl_rix_backend_begin_draw(&backend, 64U, 64U, 0x03000000U, 0x03100000U));
    assert(minigl_rix_backend_add_triangle(&backend, &a, &b, &c));
    assert(minigl_rix_backend_add_triangle(&backend, &b, &d, &c));
    a.fog = b.fog = c.fog = d.fog = 1.5f;
    assert(minigl_rix_backend_add_triangle(&backend, &a, &b, &c));
    assert(minigl_rix_backend_end_draw(&backend, 0x03000000U, 0x03100000U));
    /* A second draw at 1.5 keeps the table it finds. */
    assert(minigl_rix_backend_begin_draw(&backend, 64U, 64U, 0x03000000U, 0x03100000U));
    assert(minigl_rix_backend_add_point_square(&backend, 20, 20, 23, 23, &d));
    assert(minigl_rix_backend_end_draw(&backend, 0x03000000U, 0x03100000U));
    assert(minigl_rix_backend_drain(&backend));
    fog_scan_stream(&model, &scan);
    assert(scan.triangles >= 4U && scan.luts == 2U);
    for (t = 0U; t < 4U; ++t) {
        assert(fog_float(scan.w[t][0]) == 0.25f);
        assert(fog_float(scan.w[t][1]) == 0.0f && fog_float(scan.w[t][2]) == 0.0f);
        assert(scan.luts_before[t] == (t < 2U ? 1U : 2U));
        assert((scan.features_before[t] & RIX_FEATURE_FOG) != 0U);
    }
    /* The last table, at 1.5: the factor in each of its 32 entries, with no
     * slope, which the unit reads at the plane's 1/4. */
    expected = fog_expected(FOG_EXP2, 0.0f, 0.0f, 1.6651f, 1.5f);
    for (i = 0U; i < 32U; ++i) {
        assert(scan.lut[2U * i] == 0U);
        assert(fabsf((float)(int32_t)scan.lut[2U * i + 1U] / 1073741824.0f - expected) < 1e-5f);
    }
    assert(fabsf(fog_unit_factor(scan.lut, 0.25f) - expected) < 2e-3f);

    /* Vertices at two distances, or at one distance on both sides of the eye
     * (the CPU interpolates the signed coordinate through 0): the CPU, with
     * the fog reason's stage. */
    init_backend(&backend, &model, TEXTURE_SLOTS);
    minigl_rix_backend_set_projection(&backend, modelview, ortho);
    minigl_rix_backend_set_state(&backend, &state);
    a.fog = 0.5f;
    assert(minigl_rix_backend_begin_draw(&backend, 64U, 64U, 0x03000000U, 0x03100000U));
    assert(!minigl_rix_backend_add_triangle(&backend, &a, &b, &c));
    assert(backend.reject_stage == MINIGL_RIX_REJECT_FOG);
    assert(!minigl_rix_backend_add_line(&backend, &a, &b));
    a.fog = -1.5f;
    assert(!minigl_rix_backend_add_triangle(&backend, &a, &b, &c));
    assert(backend.reject_stage == MINIGL_RIX_REJECT_FOG);
    minigl_rix_backend_abort_draw(&backend);
    /* All on the other side: fogged by the magnitude. */
    a.fog = b.fog = c.fog = -1.5f;
    assert(minigl_rix_backend_begin_draw(&backend, 64U, 64U, 0x03000000U, 0x03100000U));
    assert(minigl_rix_backend_add_triangle(&backend, &a, &b, &c));
    assert(minigl_rix_backend_end_draw(&backend, 0x03000000U, 0x03100000U));
    assert(minigl_rix_backend_drain(&backend));
    fog_scan_stream(&model, &scan);
    assert(scan.luts == 1U &&
           fabsf((float)(int32_t)scan.lut[1] / 1073741824.0f - expected) < 1e-5f);
    /* Once part of the draw is submitted, such a triangle takes the distance
     * of its first vertex rather than drawing the submitted part twice. */
    a.fog = 0.5f;
    assert(minigl_rix_backend_begin_draw(&backend, 64U, 64U, 0x03000000U, 0x03100000U));
    backend.draw_submitted = 1U;
    assert(minigl_rix_backend_add_triangle(&backend, &a, &b, &c));
    assert(backend.ops[backend.op_count - 1U].fog_distance == 0.5f);
    assert(minigl_rix_backend_end_draw(&backend, 0x03000000U, 0x03100000U));
    assert(minigl_rix_backend_drain(&backend));
}

/* Orthographic fog at 0.5 under EXP2 0.5: the factor a table of `scan` must
 * hold in every entry. */
static int fog_ortho_table_is(const struct fog_scan *scan, float distance)
{
    float expected = fog_expected(FOG_EXP2, 0.0f, 0.0f, 1.6651f, distance);
    unsigned i;

    for (i = 0U; i < 32U; ++i)
        if (scan->lut[2U * i] != 0U ||
            fabsf((float)(int32_t)scan->lut[2U * i + 1U] / 1073741824.0f - expected) >= 1e-5f)
            return 0;
    return 1;
}

/* An orthographic fog draw longer than one command buffer continues in the
 * next with the table of its distance, and with asynchronous feeding, which
 * writes a recorded op straight into the packet, the op is written only once
 * its first primitive has given the table. */
static void test_fog_orthographic_continues(void)
{
    static struct model model;
    MiniGLRixBackend backend;
    MiniGLRixPlatform io;
    ZZ9KMiniGLPacketSetState state = fog_state(FOG_EXP2, 0.0f, 0.0f, 1.6651f);
    float modelview[16], ortho[16];
    MiniGLRixVertex a = vertex(10.0f, 10.0f, 0xff0000ffU);
    MiniGLRixVertex b = vertex(60.0f, 10.0f, 0x00ff00ffU);
    MiniGLRixVertex c = vertex(10.0f, 60.0f, 0x0000ffffU);
    struct fog_scan first, second;
    unsigned i;

    fog_identity(modelview);
    fog_identity(ortho);
    ortho[10] = -0.02f;
    ortho[14] = -1.0f;
    a.fog = b.fog = c.fog = 0.5f;
    init_backend(&backend, &model, TEXTURE_SLOTS);
    minigl_rix_backend_set_projection(&backend, modelview, ortho);
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_begin_draw(&backend, 64U, 64U, 0x03000000U, 0x03100000U));
    for (i = 0U; i < 800U && !backend.draw_submitted; ++i)
        assert(minigl_rix_backend_add_triangle(&backend, &a, &b, &c));
    assert(backend.draw_submitted);
    assert(minigl_rix_backend_add_triangle(&backend, &a, &b, &c));
    assert(minigl_rix_backend_end_draw(&backend, 0x03000000U, 0x03100000U));
    assert(minigl_rix_backend_drain(&backend));
    fog_scan_buffer(&model, 0U, &first);
    fog_scan_buffer(&model, 1U, &second);
    assert(first.luts == 1U && fog_ortho_table_is(&first, 0.5f));
    assert(second.luts == 1U && second.triangles >= 1U && fog_ortho_table_is(&second, 0.5f));

    memset(&model, 0, sizeof(model));
    model.texture_bytes = sizeof(model.textures);
    model.csr[RIX_DRV_CSR_IDENTITY / 4U] = RIX_DRV_IDENTITY_VALUE;
    model.csr[RIX_DRV_CSR_VERSION / 4U] = RIX_DRV_VERSION_VALUE;
    model.csr[RIX_DRV_CSR_STATUS / 4U] = RIX_DRV_STATUS_IDLE;
    model.fifo_vacancy = FIFO_CAPACITY;
    model.complete_packets = 1U;
    io = platform(&model);
    io.async_feed = 1U;
    io.command_buffer_count = 2U;
    minigl_rix_backend_init(&backend, &io);
    minigl_rix_backend_set_projection(&backend, modelview, ortho);
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_begin_draw(&backend, 64U, 64U, 0x03000000U, 0x03100000U));
    assert(minigl_rix_backend_add_triangle(&backend, &a, &b, &c));
    assert(minigl_rix_backend_end_draw(&backend, 0x03000000U, 0x03100000U));
    assert(minigl_rix_backend_drain(&backend));
    fog_scan_buffer(&model, 0U, &first);
    assert(first.luts == 1U && first.triangles == 1U && fog_ortho_table_is(&first, 0.5f));
}

/* A clear is not fogged and does not depend on the projection. */
static void test_fog_does_not_hold_back_clears(void)
{
    static struct model model;
    MiniGLRixBackend backend;
    ZZ9KMiniGLPacketSetState state = fog_state(FOG_EXP, 0.0f, 0.0f, 0.5f);
    float modelview[16], ortho[16];
    struct fog_scan scan;

    /* A modelview that changes w keeps fog on the CPU. */
    fog_identity(modelview);
    modelview[3] = 0.1f;
    fog_identity(ortho);
    ortho[10] = -0.02f;
    init_backend(&backend, &model, TEXTURE_SLOTS);
    minigl_rix_backend_set_projection(&backend, modelview, ortho);
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_FOG);
    assert(minigl_rix_backend_clear(&backend, 64U, 64U, 0x03000000U, 0x03100000U,
                                    GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT, 0U, 0U));
    assert(minigl_rix_backend_drain(&backend));
    fog_scan_stream(&model, &scan);
    assert(scan.fog_feature_writes == 0U && scan.colors == 0U && scan.luts == 0U);
}

/* The colour and the table are written when they change, before the triangles
 * that use them, and not for a state that changes something else. */
static void test_fog_registers_follow_changes(void)
{
    static struct model model;
    MiniGLRixBackend backend;
    ZZ9KMiniGLPacketSetState state = fog_state(FOG_EXP, 5.0f, 50.0f, 0.5f);
    const float w[3] = { 0.25f, 0.25f, 0.25f };
    float modelview[16], projection[16], closer[16];
    struct fog_scan scan;
    /* Cumulative colour and table writes before draw i. */
    static const unsigned colors[] = { 1U, 1U, 1U, 2U, 2U, 2U, 2U, 2U, 3U, 3U };
    static const unsigned luts[] = { 1U, 1U, 2U, 2U, 3U, 3U, 4U, 4U, 5U, 5U };
    unsigned draw;

    fog_identity(modelview);
    fog_frustum(projection, 1.0f, 64.0f);
    fog_frustum(closer, 0.5f, 64.0f);
    init_backend(&backend, &model, TEXTURE_SLOTS);
    minigl_rix_backend_set_projection(&backend, modelview, projection);
    for (draw = 0U; draw < 10U; ++draw) {
        switch (draw) {
        case 1: state.depth_func = ZZ9K_MGL_WIRE_LEQUAL; break;      /* not fog */
        case 2: state.fog_density = 0.25f; break;                    /* table */
        case 3: state.fog_color = 0x112233ffU; break;                /* colour */
        case 4: state.fog_mode = FOG_EXP2; break;                    /* table */
        case 5: state.fog_start = 1.0f; state.fog_end = 9.0f; break; /* unused by exp2 */
        case 6: minigl_rix_backend_set_projection(&backend, modelview, closer); break;
        case 7: state.enabled_flags &= ~ZZ9K_MGL_STATE_FOG; break;   /* fog off */
        case 8: state.enabled_flags |= ZZ9K_MGL_STATE_FOG; break;    /* after an unfogged op */
        default: break;
        }
        if (draw == 9U)
            state.depth_func = ZZ9K_MGL_WIRE_LESS;                   /* not fog */
        minigl_rix_backend_set_state(&backend, &state);
        fog_draw_triangle(&backend, w);
    }
    assert(minigl_rix_backend_drain(&backend));
    fog_scan_stream(&model, &scan);
    assert(scan.triangles == 10U);
    for (draw = 0U; draw < 10U; ++draw) {
        assert(scan.colors_before[draw] == colors[draw]);
        assert(scan.luts_before[draw] == luts[draw]);
    }
    assert(scan.color == 0x112233ffU);
}


static void test_fallback_reasons_and_logging(void)
{
    static struct model model;
    MiniGLRixBackend backend;
    ZZ9KMiniGLPacketSetState state;

    init_backend(&backend, &model, TEXTURE_SLOTS);
    state = state16();
    state.depth_bits = 24U;
    minigl_rix_backend_set_state(&backend, &state);

    assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_NONE);

    state.reserved = ZZ9K_MGL_STATE_FLAG_FORCE_CPU;
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_FORCED_CPU);
    state.reserved = 0U;

    state.depth_bits = 32U;
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_NONE);
    state.depth_bits = 24U;

    /* The backend has been told no projection: fog stays on the CPU (the fog
     * tests above cover the perspective case). */
    state.enabled_flags |= ZZ9K_MGL_STATE_FOG;
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_FOG);
    state.enabled_flags &= ~ZZ9K_MGL_STATE_FOG;

    /* Both units without the depth test the lightmap path needs. */
    state.enabled_flags |= ZZ9K_MGL_STATE_TEXTURE_2D_0 | ZZ9K_MGL_STATE_TEXTURE_2D_1;
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_MULTITEXTURE);
    state.enabled_flags &= ~(ZZ9K_MGL_STATE_TEXTURE_2D_0 | ZZ9K_MGL_STATE_TEXTURE_2D_1);

    state.polygon_mode = 0x1b01U;
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_POLYGON_MODE);
    state.polygon_mode = 0U;

    /* GL_MIN needs the image's equation field, which this one lacks; without
     * blending the equation does not apply. */
    state.blend_equation = 0x8007U;
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_NONE);
    state.enabled_flags |= ZZ9K_MGL_STATE_BLEND;
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_BLEND_EQUATION);
    state.blend_equation = ZZ9K_MGL_WIRE_FUNC_ADD;
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_NONE);
    state.enabled_flags &= ~ZZ9K_MGL_STATE_BLEND;

    /* Wire state only the CPU renders: each bit has its own reason, a 3D
     * texture names the draw first, and the draw is refused before it
     * records anything. */
    state.feature_flags = ZZ9K_MGL_FEATURE_STIPPLE;
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_POLYGON_STIPPLE);
    assert(!minigl_rix_backend_begin_draw(&backend, 64U, 64U, 0x03000000U, 0x03100000U));
    assert(backend.reject_stage == MINIGL_RIX_REJECT_STATE);
    state.feature_flags |= ZZ9K_MGL_FEATURE_LOGIC_OP;
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_LOGIC_OP);
    state.feature_flags |= ZZ9K_MGL_FEATURE_STENCIL;
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_STENCIL);
    state.feature_flags |= ZZ9K_MGL_FEATURE_TEXTURE_3D;
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_TEXTURE_3D);
    state.feature_flags = 0U;
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_NONE);

    state.enabled_flags |= ZZ9K_MGL_STATE_TEXTURE_2D_0;
    minigl_rix_backend_bind_texture(&backend, 0U, 99U);
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_RESIDENCY_EXHAUSTED);

    assert(strcmp(minigl_rix_backend_fallback_name(ZZ9K_MGL_FALLBACK_NONE), "none") == 0);
    assert(strcmp(minigl_rix_backend_fallback_name(ZZ9K_MGL_FALLBACK_DEPTH_BITS), "depth bits") == 0);
    assert(strcmp(minigl_rix_backend_fallback_name(ZZ9K_MGL_FALLBACK_FOG), "fog") == 0);
    assert(strcmp(minigl_rix_backend_fallback_name(ZZ9K_MGL_FALLBACK_MULTITEXTURE), "multitexture") == 0);
    assert(strcmp(minigl_rix_backend_fallback_name(ZZ9K_MGL_FALLBACK_POLYGON_OFFSET), "polygon offset") == 0);
    assert(strcmp(minigl_rix_backend_fallback_name(ZZ9K_MGL_FALLBACK_POLYGON_MODE), "polygon mode") == 0);
    assert(strcmp(minigl_rix_backend_fallback_name(ZZ9K_MGL_FALLBACK_BLEND_EQUATION), "blend equation") == 0);
    assert(strcmp(minigl_rix_backend_fallback_name(ZZ9K_MGL_FALLBACK_TEXTURE_FILTER), "texture filter") == 0);
    assert(strcmp(minigl_rix_backend_fallback_name(ZZ9K_MGL_FALLBACK_RESIDENCY_EXHAUSTED), "residency exhausted") == 0);
    assert(strcmp(minigl_rix_backend_fallback_name(ZZ9K_MGL_FALLBACK_BACKEND_DISABLED_OR_ABSENT), "backend disabled/absent") == 0);
    assert(strcmp(minigl_rix_backend_fallback_name(ZZ9K_MGL_FALLBACK_FORCED_CPU), "forced CPU") == 0);
    assert(strcmp(minigl_rix_backend_fallback_name(ZZ9K_MGL_FALLBACK_DRAW_REJECTED), "draw rejected") == 0);
    assert(strcmp(minigl_rix_backend_fallback_name(ZZ9K_MGL_FALLBACK_STENCIL), "stencil") == 0);
    assert(strcmp(minigl_rix_backend_fallback_name(ZZ9K_MGL_FALLBACK_LOGIC_OP), "logic op") == 0);
    assert(strcmp(minigl_rix_backend_fallback_name(ZZ9K_MGL_FALLBACK_POLYGON_STIPPLE), "polygon stipple") == 0);
    assert(strcmp(minigl_rix_backend_fallback_name(ZZ9K_MGL_FALLBACK_TEXTURE_3D), "3D texture") == 0);
    assert(strcmp(minigl_rix_backend_fallback_name(ZZ9K_MGL_FALLBACK_DRAW_IMAGE), "raster image") == 0);
}
static void test_timeout_diagnostics(void)
{
    static struct model model;
    MiniGLRixBackend backend;
    ZZ9KMiniGLPacketSetState state = state16();
    MiniGLRixVertex a = vertex(10.0f, 10.0f, 0xff0000ffU);
    MiniGLRixVertex b = vertex(60.0f, 10.0f, 0x00ff00ffU);
    MiniGLRixVertex c = vertex(10.0f, 60.0f, 0x0000ffffU);

    init_backend(&backend, &model, TEXTURE_SLOTS);
    model.complete_packets = 0U;
    g_diagnostic_snapshots = 0U;
    g_rix_test_log = count_log;
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_begin_draw(&backend, 64U, 64U, 0x03000000U, 0x03100000U));
    assert(minigl_rix_backend_add_triangle(&backend, &a, &b, &c));
    assert(minigl_rix_backend_end_draw(&backend, 0x03000000U, 0x03100000U));
    assert(!minigl_rix_backend_drain(&backend));
    assert(g_diagnostic_snapshots == 1U);
    assert(model.invalidates != 0U);
    g_rix_test_log = NULL;
}

static void init_dma_backend(MiniGLRixBackend *backend, struct model *model,
                             int fail, int async)
{
    MiniGLRixPlatform io;

    memset(model, 0, sizeof(*model));
    model->texture_bytes = TEXTURE_SLOTS * MINIGL_RIX_TEXTURE_PAGE_BYTES;
    model->complete_packets = 1U;
    model->fifo_vacancy = FIFO_CAPACITY;
    model->dma_fail = fail;
    model->csr[RIX_DRV_CSR_IDENTITY / 4U] = RIX_DRV_IDENTITY_VALUE;
    model->csr[RIX_DRV_CSR_VERSION / 4U] = RIX_DRV_VERSION_VALUE;
    model->csr[RIX_DRV_CSR_STATUS / 4U] = RIX_DRV_STATUS_IDLE;
    io = platform(model);
    io.dma_stream = dma_stream;
    if (async) {
        io.dma_start_async = dma_start_async;
        io.dma_retire = dma_retire;
    }
    minigl_rix_backend_init(backend, &io);
    assert(minigl_rix_backend_available(backend));
}

static void test_dma_self_test_gates_transport(void)
{
    static struct model model;
    MiniGLRixBackend backend;
    ZZ9KMiniGLPacketSetState state = state16();
    MiniGLRixVertex a = vertex(10.0f, 10.0f, 0xff0000ffU);
    MiniGLRixVertex b = vertex(60.0f, 10.0f, 0x00ff00ffU);
    MiniGLRixVertex c = vertex(10.0f, 60.0f, 0x0000ffffU);
    unsigned dma_packets;
    int async;

    g_self_test_failures = 0U;
    g_diagnostic_snapshots = 0U;
    g_rix_test_log = count_log;

    /* A delivered DMA packet lands the self-test fence and keeps the PL330. */
    init_dma_backend(&backend, &model, 0, 0);
    assert(backend.driver.dma_stream != NULL);
    assert(model.dma_packets == 1U && model.packet_count == 1U);
    assert(*(uint16_t *)(void *)(model.command[0] + COMMAND_BYTES -
                                 MINIGL_RIX_TEXTURE_PAGE_BYTES) == 0xa55aU);
    assert(g_self_test_failures == 0U && g_diagnostic_snapshots == 0U);
    dma_packets = model.dma_packets;
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_begin_draw(&backend, 64U, 64U, 0x03000000U, 0x03100000U));
    assert(minigl_rix_backend_add_triangle(&backend, &a, &b, &c));
    assert(minigl_rix_backend_end_draw(&backend, 0x03000000U, 0x03100000U));
    assert(minigl_rix_backend_drain(&backend));
    assert(model.dma_packets > dma_packets);

    /* A failed DMA packet falls back to MMIO after a reset, not to the CPU,
     * whichever DMA entry points the platform offered. */
    for (async = 0; async < 2; ++async) {
        g_self_test_failures = 0U;
        g_diagnostic_snapshots = 0U;
        init_dma_backend(&backend, &model, 1, async);
        assert(model.dma_packets == 1U && model.packet_count == 0U);
        assert(g_self_test_failures == 1U && g_diagnostic_snapshots == 1U);
        assert(model.csr[RIX_DRV_CSR_CONTROL / 4U] == RIX_DRV_CONTROL_ENABLE);
        assert(model.fifo_words == 0U && model.fifo_vacancy == FIFO_CAPACITY);
        minigl_rix_backend_set_state(&backend, &state);
        assert(minigl_rix_backend_begin_draw(&backend, 64U, 64U, 0x03000000U, 0x03100000U));
        assert(minigl_rix_backend_add_triangle(&backend, &a, &b, &c));
        assert(minigl_rix_backend_end_draw(&backend, 0x03000000U, 0x03100000U));
        assert(minigl_rix_backend_drain(&backend));
        assert(model.dma_packets == 1U && model.packet_count >= 1U);
    }
    g_rix_test_log = NULL;
}
/* A passed transport self-test retires its fence before the command buffer
 * can be reused. A queued frame has not reached RasterIX, so reset must not
 * wait on the self-test fence or quarantine its allocations. */
static void test_self_test_retirement_clears_published_fence(void)
{
    static struct model model;
    MiniGLRixPlatform io;
    MiniGLRixBackend backend;
    ZZ9KMiniGLPacketSetState state = state16();
    card_pool_t pool;
    rasterix_fence_guard_hooks_t hooks = guard_hooks;
    uint32_t allocation;

    hooks.context = &model;
    memset(&model, 0, sizeof(model));
    model.texture_bytes = TEXTURE_SLOTS * MINIGL_RIX_TEXTURE_PAGE_BYTES;
    model.complete_packets = 1U;
    model.fifo_vacancy = FIFO_CAPACITY;
    model.csr[RIX_DRV_CSR_IDENTITY / 4U] = RIX_DRV_IDENTITY_VALUE;
    model.csr[RIX_DRV_CSR_VERSION / 4U] = RIX_DRV_VERSION_VALUE;
    model.csr[RIX_DRV_CSR_STATUS / 4U] = RIX_DRV_STATUS_IDLE;
    io = platform(&model);
    io.dma_stream = dma_stream;
    io.async_feed = 1U;
    io.command_buffer_count = 2U;
    minigl_rix_backend_init(&backend, &io);
    assert(minigl_rix_backend_available(&backend));
    assert(model.publish_count == 1U);
    assert(model.retired_publications == 1U);
    assert(model.published_address == 0U && model.published_sequence == 0U);

    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_clear(&backend, 64U, 64U, 0x03000000U,
                                    0x03100000U, GL_COLOR_BUFFER_BIT, 0U, 0U));
    assert(minigl_rix_backend_submit(&backend));
    assert(backend.ring_state[0] == MINIGL_RIX_RING_QUEUED);
    minigl_rix_backend_reset(&backend);
    assert(model.published_address == 0U && model.published_sequence == 0U);
    assert(model.retired_publications != 0U && model.quarantined_mask == 0U);
    card_pool_init(&pool);
    assert(card_pool_add_range(&pool, 0x10000000U, 0x10020000U, 0U) == 0);
    card_pool_open_range(&pool, 0U);
    allocation = card_pool_alloc(&pool, CARD_POOL_PAGE_BYTES,
                                 CARD_POOL_OWNER(CARD_POOL_CLASS_MINIGL, 1U));
    assert(allocation != 0U);
    rasterix_fence_guard_pool(&pool, 1, &hooks, 100U);
    assert(model.guard_sleeps == 0U);
    assert(card_pool_free(&pool, allocation,
                          CARD_POOL_OWNER(CARD_POOL_CLASS_MINIGL, 1U)) == 1);
}

/* A DDR envelope accepted during the actual transport self-test remains
 * owned across a second initialization of the same context. */
static void test_failed_memfetch_self_test_retains_list(void)
{
    static struct model model;
    MiniGLRixBackend backend;
    MiniGLRixPlatform io;
    uint16_t *fence;
    unsigned packets;

    memset(&model, 0, sizeof(model));
    model.texture_bytes = TEXTURE_SLOTS * MINIGL_RIX_TEXTURE_PAGE_BYTES;
    model.fifo_vacancy = FIFO_CAPACITY;
    model.csr[RIX_DRV_CSR_IDENTITY / 4U] = RIX_DRV_IDENTITY_VALUE;
    model.csr[RIX_DRV_CSR_VERSION / 4U] = RIX_DRV_VERSION_VALUE;
    model.csr[RIX_DRV_CSR_STATUS / 4U] = RIX_DRV_STATUS_IDLE;
    model.fail_memfetch_commit = 1;
    io = platform(&model);
    io.submit_mode = RIX_DRV_SUBMIT_MEMFETCH;
    minigl_rix_backend_init(&backend, &io);
    assert(!minigl_rix_backend_available(&backend));
    assert(backend.pending[0] && backend.pending_fence[0] == 0xa55aU);
    packets = model.packet_count;
    assert(packets == 1U);
    fence = (uint16_t *)(void *)(model.command[0] + COMMAND_BYTES -
                                 MINIGL_RIX_TEXTURE_PAGE_BYTES);
    assert(*fence == 0U);

    minigl_rix_backend_reinit(&backend, &io);
    assert(backend.pending[0] && backend.pending_fence[0] == 0xa55aU);
    assert(model.packet_count == packets);
    assert(minigl_rix_backend_abort_feed(&backend) == RIX_DRV_FEED_BLOCKED);
    *fence = 0xa55aU;
    assert(minigl_rix_backend_abort_feed(&backend) == RIX_DRV_FEED_DONE);
}

static void test_surface_handoff_and_recorded_texture_state(void)
{
    static struct model model;
    MiniGLRixBackend backend;
    ZZ9KMiniGLPacketSetState state = state16();
    MiniGLRixVertex a = vertex(10.0f, 10.0f, 0xff0000ffU);
    MiniGLRixVertex b = vertex(60.0f, 10.0f, 0x00ff00ffU);
    MiniGLRixVertex c = vertex(10.0f, 60.0f, 0x0000ffffU);
    uint32_t image[4] = { 0xffffffffU, 0U, 0U, 0U };
    uint32_t surface[2] = { 0xf80000ffU, 0x0000ffffU };
    uint16_t old_slot;
    uint32_t old_incarnation;
    size_t slot;
    unsigned cleans_before;

    init_backend(&backend, &model, TEXTURE_SLOTS);
    cleans_before = model.cleans;
    assert(minigl_rix_backend_prepare_target(&backend, surface, 2U));
    assert(model.cleans == cleans_before + 1U &&
           model.cleaned_address == (uintptr_t)surface);
    assert(model.cleaned_bytes == 2U * sizeof(uint16_t));
    assert(minigl_rix_backend_make_cpu_visible(&backend, surface, 2U));
    assert(surface[0] == 0xff0000ffU && surface[1] == 0x0000ffffU);

    state.enabled_flags = ZZ9K_MGL_STATE_TEXTURE_2D_0;
    state.tex_env_mode[0] = 0x1e01U;
    minigl_rix_backend_set_state(&backend, &state);
    minigl_rix_backend_bind_texture(&backend, 0U, 99U);
    assert(minigl_rix_backend_clear(&backend, 64U, 64U, 0x03000000U, 0x03100000U,
                                    GL_COLOR_BUFFER_BIT, 0U, 0U));
    assert(backend.ops[0].texture_slot == UINT16_MAX);
    assert(minigl_rix_backend_drain(&backend));

    assert(minigl_rix_backend_upload_texture(&backend, 7U, 0U, image, 2U, 2U,
                                              ZZ9K_MGL_TEX_INTERNAL_RGB));
    minigl_rix_backend_tex_params(&backend, 7U, GL_NEAREST, GL_NEAREST,
                                  0x2901U, 0x2901U);
    state.enabled_flags = ZZ9K_MGL_STATE_TEXTURE_2D_0;
    state.tex_env_mode[0] = 0x1e01U;
    minigl_rix_backend_set_state(&backend, &state);
    minigl_rix_backend_bind_texture(&backend, 0U, 7U);
    assert(minigl_rix_backend_begin_draw(&backend, 64U, 64U, 0x03000000U, 0x03100000U));
    old_slot = backend.ops[0].texture_slot;
    old_incarnation = backend.ops[0].texture_incarnation;
    minigl_rix_backend_tex_params(&backend, 7U, GL_LINEAR, GL_LINEAR,
                                  0x812fU, 0x812fU);
    assert(backend.ops[0].min_filter == GL_NEAREST &&
           backend.ops[0].wrap_s == 0x2901U);
    assert(minigl_rix_backend_add_triangle(&backend, &a, &b, &c));
    assert(minigl_rix_backend_end_draw(&backend, 0x03000000U, 0x03100000U));
    minigl_rix_backend_delete_texture(&backend, 7U);
    assert(minigl_rix_backend_upload_texture(&backend, 7U, 0U, image, 2U, 2U,
                                              ZZ9K_MGL_TEX_INTERNAL_RGB));
    assert(backend.textures[old_slot].deleted &&
           backend.textures[old_slot].incarnation == old_incarnation);
    for (slot = 0U; slot < MINIGL_RIX_MAX_TEXTURES; ++slot)
        if (backend.textures[slot].valid && !backend.textures[slot].deleted &&
            backend.textures[slot].id == 7U)
            break;
    assert(slot < MINIGL_RIX_MAX_TEXTURES &&
           backend.textures[slot].incarnation != old_incarnation);
    assert(backend.ops[0].texture_slot == old_slot &&
           backend.ops[0].texture_incarnation == old_incarnation);
    assert(minigl_rix_backend_drain(&backend));
}

static void test_zero_fence_remains_pending(void)
{
    static struct model model;
    MiniGLRixBackend backend;
    ZZ9KMiniGLPacketSetState state = state16();
    MiniGLRixVertex a = vertex(10.0f, 10.0f, 0xff0000ffU);
    MiniGLRixVertex b = vertex(60.0f, 10.0f, 0x00ff00ffU);
    MiniGLRixVertex c = vertex(10.0f, 60.0f, 0x0000ffffU);

    init_backend(&backend, &model, TEXTURE_SLOTS);
    backend.driver.submitted_target = UINT32_MAX;
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_begin_draw(&backend, 64U, 64U, 0x03000000U, 0x03100000U));
    assert(minigl_rix_backend_add_triangle(&backend, &a, &b, &c));
    assert(minigl_rix_backend_end_draw(&backend, 0x03000000U, 0x03100000U));
    assert(minigl_rix_backend_drain(&backend));
    assert(!backend.pending[0] && backend.pending_fence[0] == 0U);
}

static void test_abort_draw_rolls_back_recording(void)
{
    static struct model model;
    MiniGLRixBackend backend;
    ZZ9KMiniGLPacketSetState state = state16();
    MiniGLRixVertex a = vertex(10.0f, 10.0f, 0xff0000ffU);
    MiniGLRixVertex b = vertex(60.0f, 10.0f, 0x00ff00ffU);
    MiniGLRixVertex c = vertex(10.0f, 60.0f, 0x0000ffffU);

    init_backend(&backend, &model, TEXTURE_SLOTS);
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_begin_draw(&backend, 64U, 64U, 0x03000000U, 0x03100000U));
    assert(minigl_rix_backend_add_triangle(&backend, &a, &b, &c));
    minigl_rix_backend_abort_draw(&backend);
    assert(!backend.collecting && backend.op_count == 0U && backend.triangle_count == 0U);
    assert(backend.command_words_estimate == 12U);
    assert(minigl_rix_backend_drain(&backend));
}

static void test_disabled_backend_is_one_shot(void)
{
    static struct model model;
    MiniGLRixBackend backend;
    ZZ9KMiniGLPacketSetState state = state16();
    MiniGLRixVertex a = vertex(10.0f, 10.0f, 0xff0000ffU);
    MiniGLRixVertex b = vertex(60.0f, 10.0f, 0x00ff00ffU);
    MiniGLRixVertex c = vertex(10.0f, 60.0f, 0x0000ffffU);
    unsigned reads_after_disable;

    init_backend(&backend, &model, TEXTURE_SLOTS);
    model.complete_packets = 0U;
    g_disabled_logs = 0U;
    g_rix_test_log = count_log;
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_begin_draw(&backend, 64U, 64U, 0x03000000U, 0x03100000U));
    assert(minigl_rix_backend_add_triangle(&backend, &a, &b, &c));
    assert(minigl_rix_backend_end_draw(&backend, 0x03000000U, 0x03100000U));
    assert(!minigl_rix_backend_drain(&backend));
    assert(!minigl_rix_backend_available(&backend));
    reads_after_disable = model.csr_reads;
    assert(!minigl_rix_backend_drain(&backend));
    assert(model.csr_reads == reads_after_disable);
    assert(g_disabled_logs == 1U);
    g_rix_test_log = NULL;
}

static void test_two_texture_multipass_recording(void)
{
    static struct model model;
    MiniGLRixBackend backend;
    ZZ9KMiniGLPacketSetState state = state16();
    MiniGLRixVertex a = vertex(10.0f, 10.0f, 0xffffffffU);
    MiniGLRixVertex b = vertex(60.0f, 10.0f, 0xffffffffU);
    MiniGLRixVertex c = vertex(10.0f, 60.0f, 0xffffffffU);
    MiniGLRixVertex d = vertex(60.0f, 60.0f, 0xffffffffU);
    uint32_t diffuse[16] = { 0xff8040ffU };
    uint32_t lightmap[16] = { 0x808080ffU };
    uint32_t *command;
    size_t word;
    unsigned triangles = 0U;
    unsigned streams = 0U;

    init_backend(&backend, &model, TEXTURE_SLOTS);
    assert(minigl_rix_backend_upload_texture(&backend, 1U, 0U, diffuse, 4U, 4U,
                                              ZZ9K_MGL_TEX_INTERNAL_RGB));
    assert(minigl_rix_backend_upload_texture(&backend, 2U, 0U, lightmap, 4U, 4U,
                                              ZZ9K_MGL_TEX_INTERNAL_RGB));
    minigl_rix_backend_tex_params(&backend, 1U, GL_NEAREST, GL_NEAREST,
                                  GL_REPEAT, GL_REPEAT);
    minigl_rix_backend_tex_params(&backend, 2U, GL_NEAREST, GL_NEAREST,
                                  GL_REPEAT, GL_REPEAT);
    minigl_rix_backend_bind_texture(&backend, 0U, 1U);
    minigl_rix_backend_bind_texture(&backend, 1U, 2U);
    state.enabled_flags = ZZ9K_MGL_STATE_TEXTURE_2D_0 |
                          ZZ9K_MGL_STATE_TEXTURE_2D_1 |
                          ZZ9K_MGL_STATE_DEPTH_TEST |
                          ZZ9K_MGL_STATE_DEPTH_WRITE;
    state.depth_func = ZZ9K_MGL_WIRE_LEQUAL;
    state.tex_env_mode[0] = GL_REPLACE;
    state.tex_env_mode[1] = GL_MODULATE;
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_NONE);
    state.depth_func = ZZ9K_MGL_WIRE_LESS;
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_MULTITEXTURE);
    state.depth_func = ZZ9K_MGL_WIRE_LEQUAL;
    minigl_rix_backend_set_state(&backend, &state);
    a.s1 = 0.0f; a.t1 = 0.0f;
    b.s1 = 1.0f; b.t1 = 0.0f;
    c.s1 = 0.0f; c.t1 = 1.0f;
    d.s1 = 1.0f; d.t1 = 1.0f;
    assert(minigl_rix_backend_begin_draw(&backend, 64U, 64U, 0x03000000U, 0x03100000U));
    assert(minigl_rix_backend_add_triangle(&backend, &a, &b, &c));
    assert(minigl_rix_backend_add_triangle(&backend, &b, &d, &c));
    assert(backend.ops[0].two_pass);
    assert(backend.ops[0].texture_slot != backend.ops[0].texture1_slot);
    assert(minigl_rix_backend_end_draw(&backend, 0x03000000U, 0x03100000U));
    assert(minigl_rix_backend_drain(&backend));
    command = (uint32_t *)model.command[0];
    for (word = 0U; word < COMMAND_WORDS;) {
        uint32_t op = command[word] & 0xf0000000U;

        if (command[word] == (RIX_OP_TRIANGLE_STREAM | RIX_TRIANGLE_WORDS * 4U))
            ++triangles;
        else if (op == RIX_OP_TEXTURE_STREAM)
            ++streams;
        word += op == RIX_OP_RENDER_CONFIG ? 2U :
                op == RIX_OP_TRIANGLE_STREAM ? 1U + (command[word] & 0x3ffU) / 4U :
                op == RIX_OP_FOG_LUT_STREAM ? 65U :
                op == RIX_OP_TEXTURE_STREAM ? 1U + (command[word] & 0x7ffffU) : 1U;
    }
    assert(triangles == 4U);
    /* One state block and page list per pass for the whole draw, not per
     * triangle: each page list also invalidates the RasterIX texture cache. */
    assert(streams == 2U);

    state.enabled_flags |= ZZ9K_MGL_STATE_BLEND;
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_MULTITEXTURE);
    state.enabled_flags &= ~ZZ9K_MGL_STATE_BLEND;
    state.tex_env_mode[1] = GL_DECAL;
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_MULTITEXTURE);
}

/* Draws a textured quad as one draw: unit 0 alone, or unit 1 alone with unit
 * 0 bound to another texture and its coordinates and environment set to
 * values that must not be read. */
static void unit_draw(MiniGLRixBackend *backend, struct model *model, int unit1)
{
    ZZ9KMiniGLPacketSetState state = state16();
    MiniGLRixVertex v[4] = {
        vertex(10.0f, 10.0f, 0xc08040ffU), vertex(60.0f, 10.0f, 0x40c080ffU),
        vertex(10.0f, 60.0f, 0x8040c0ffU), vertex(60.0f, 60.0f, 0xffffffffU),
    };
    uint32_t first[16], second[16];
    unsigned i;

    for (i = 0U; i < 16U; ++i) {
        first[i] = 0x10203040U * (i + 1U) | 0xffU;
        second[i] = 0x0a141e28U * (i + 3U) | 0xffU;
    }
    init_backend(backend, model, TEXTURE_SLOTS);
    assert(minigl_rix_backend_upload_texture(backend, 1U, 0U, first, 4U, 4U,
                                              ZZ9K_MGL_TEX_INTERNAL_RGB));
    assert(minigl_rix_backend_upload_texture(backend, 2U, 0U, second, 4U, 4U,
                                              ZZ9K_MGL_TEX_INTERNAL_RGB));
    minigl_rix_backend_tex_params(backend, 1U, GL_NEAREST, GL_NEAREST, GL_REPEAT, GL_REPEAT);
    minigl_rix_backend_tex_params(backend, 2U, GL_LINEAR, GL_LINEAR, GL_REPEAT, GL_REPEAT);
    for (i = 0U; i < 4U; ++i) {
        float s = (float)(i & 1U) * 1.5f - 0.25f, t = (float)(i >> 1) * 0.75f;

        v[i].s = unit1 ? 7.0f : s;
        v[i].t = unit1 ? -3.0f : t;
        v[i].q = unit1 ? 0.5f : 1.0f;
        v[i].s1 = unit1 ? s : 5.0f;
        v[i].t1 = unit1 ? t : 9.0f;
        v[i].q1 = unit1 ? 1.0f : 0.25f;
    }
    state.enabled_flags = unit1 ? ZZ9K_MGL_STATE_TEXTURE_2D_1 : ZZ9K_MGL_STATE_TEXTURE_2D_0;
    state.tex_env_mode[unit1] = GL_DECAL;
    state.tex_env_color[unit1] = 0x336699ccU;
    state.tex_env_mode[!unit1] = GL_REPLACE;
    state.tex_env_color[!unit1] = 0xff00ffffU;
    if (unit1) {
        /* Unit 1 is bound before and after the state that makes it the
         * only one; unit 0 keeps a texture that must not be drawn. */
        minigl_rix_backend_bind_texture(backend, 1U, 1U);
        minigl_rix_backend_set_state(backend, &state);
        minigl_rix_backend_bind_texture(backend, 1U, 2U);
        minigl_rix_backend_bind_texture(backend, 0U, 1U);
    } else {
        minigl_rix_backend_bind_texture(backend, 0U, 2U);
        minigl_rix_backend_bind_texture(backend, 1U, 1U);
        minigl_rix_backend_set_state(backend, &state);
    }
    assert(minigl_rix_backend_eval_fallback(backend) == ZZ9K_MGL_FALLBACK_NONE);
    assert(minigl_rix_backend_begin_draw(backend, 64U, 64U, 0x03000000U, 0x03100000U));
    assert(minigl_rix_backend_add_triangle(backend, &v[0], &v[1], &v[2]));
    assert(minigl_rix_backend_add_line(backend, &v[1], &v[3]));
    assert(minigl_rix_backend_add_point_square(backend, 30, 30, 33, 33, &v[3]));
    assert(!backend->ops[0].two_pass);
    assert(minigl_rix_backend_end_draw(backend, 0x03000000U, 0x03100000U));
    assert(minigl_rix_backend_drain(backend));
}

/* Unit 1 with unit 0 off draws on TMU0 exactly as the same texture,
 * environment and coordinates on unit 0 do; GL_COMBINE or a cube map on unit
 * 1 still stays on the CPU, and enabling both units again restores the
 * bindings. */
static void test_unit1_alone_draws_as_unit0(void)
{
    static struct model unit0_model, unit1_model;
    MiniGLRixBackend unit0, unit1;
    ZZ9KMiniGLPacketSetState state = state16();

    unit_draw(&unit0, &unit0_model, 0);
    unit_draw(&unit1, &unit1_model, 1);
    assert(memcmp(unit0_model.command[0], unit1_model.command[0],
                  COMMAND_WORDS * sizeof(uint32_t)) == 0);

    state.enabled_flags = ZZ9K_MGL_STATE_TEXTURE_2D_1;
    state.gl13_flags = ZZ9K_MGL_GL13_COMBINE;
    minigl_rix_backend_set_state(&unit1, &state);
    assert(minigl_rix_backend_eval_fallback(&unit1) == ZZ9K_MGL_FALLBACK_GL13_TEXTURE);
    state.gl13_flags = ZZ9K_MGL_GL13_CUBE;
    minigl_rix_backend_set_state(&unit1, &state);
    assert(minigl_rix_backend_eval_fallback(&unit1) == ZZ9K_MGL_FALLBACK_GL13_TEXTURE);
    state.gl13_flags = 0U;
    state.enabled_flags = ZZ9K_MGL_STATE_TEXTURE_2D_0 | ZZ9K_MGL_STATE_TEXTURE_2D_1;
    minigl_rix_backend_set_state(&unit1, &state);
    assert(unit1.bound_texture == 1U && unit1.bound_texture1 == 2U);
}

/* A triangle RasterIX setup finds empty (collinear at 1/32 px) draws
 * nothing on the engine: it is dropped and the draw stays on RasterIX
 * instead of failing over to the CPU for the rest of the frame. */
static void test_empty_triangle_stays_on_rasterix(void)
{
    MiniGLRixBackend backend;
    static struct model model;
    ZZ9KMiniGLPacketSetState state = state16();
    MiniGLRixVertex a = vertex(10.0f, 10.0f, 0xff0000ffU);
    MiniGLRixVertex b = vertex(60.0f, 10.0f, 0x00ff00ffU);
    MiniGLRixVertex c = vertex(10.0f, 60.0f, 0x0000ffffU);
    MiniGLRixVertex sliver = vertex(35.0f, 10.001f, 0x0000ffffU);

    init_backend(&backend, &model, TEXTURE_SLOTS);
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_begin_draw(&backend, 64U, 64U, 0x03000000U, 0x03100000U));
    assert(minigl_rix_backend_add_triangle(&backend, &a, &b, &sliver));
    assert(backend.triangle_count == 0U);
    assert(minigl_rix_backend_add_triangle(&backend, &a, &b, &c));
    assert(backend.triangle_count == 1U);
    assert(minigl_rix_backend_end_draw(&backend, 0x03000000U, 0x03100000U));
    assert(minigl_rix_backend_drain(&backend));
    assert(minigl_rix_backend_available(&backend));
    assert(model.packet_count >= 1U);
}

static void test_probe_version_compatibility(void)
{
    static const uint32_t accepted[] = { 0x00020000U, 0x00020001U, 0x00020007U };
    static const uint32_t rejected[] = { 0x00010007U, 0x00030000U };
    struct model model;
    MiniGLRixPlatform io;
    unsigned int index;

    for (index = 0U; index < sizeof(accepted) / sizeof(accepted[0]); ++index) {
        memset(&model, 0, sizeof(model));
        io = platform(&model);
        model.csr[RIX_DRV_CSR_IDENTITY / 4U] = RIX_DRV_IDENTITY_VALUE;
        model.csr[RIX_DRV_CSR_VERSION / 4U] = accepted[index];
        assert(minigl_rix_backend_probe_platform(&io));
    }
    for (index = 0U; index < sizeof(rejected) / sizeof(rejected[0]); ++index) {
        memset(&model, 0, sizeof(model));
        io = platform(&model);
        model.csr[RIX_DRV_CSR_IDENTITY / 4U] = RIX_DRV_IDENTITY_VALUE;
        model.csr[RIX_DRV_CSR_VERSION / 4U] = rejected[index];
        assert(!minigl_rix_backend_probe_platform(&io));
    }
}

/* Inline packets (the default submit mode) still wait for a feed step after
 * submit; only DDR lists are handed over by submit itself (see
 * test_submit_feeds_ddr_lists_eagerly_in_order). */
static void test_async_submit_queues_before_feed(void)
{
    static struct model model;
    MiniGLRixBackend backend;
    MiniGLRixPlatform io;
    ZZ9KMiniGLPacketSetState state = state16();

    memset(&model, 0, sizeof(model));
    model.texture_bytes = sizeof(model.textures);
    model.csr[RIX_DRV_CSR_IDENTITY / 4U] = RIX_DRV_IDENTITY_VALUE;
    model.csr[RIX_DRV_CSR_VERSION / 4U] = RIX_DRV_VERSION_VALUE;
    model.csr[RIX_DRV_CSR_STATUS / 4U] = RIX_DRV_STATUS_IDLE;
    model.fifo_vacancy = FIFO_CAPACITY;
    model.complete_packets = 1U;
    io = platform(&model);
    io.async_feed = 1U;
    io.command_buffer_count = 2U;
    minigl_rix_backend_init(&backend, &io);
    model.publish_count = 0U;
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_clear(&backend, 64U, 64U, 0x03000000U,
                                    0x03100000U, GL_COLOR_BUFFER_BIT, 0U, 0U));
    assert(minigl_rix_backend_submit(&backend));
    assert(backend.ring_state[0] == MINIGL_RIX_RING_QUEUED);
    assert(model.publish_count == 0U);
    assert(minigl_rix_backend_try_feed(&backend, RIX_DRV_FEED_SOURCE_SVC) !=
           RIX_DRV_FEED_ERROR);
    assert(model.publish_count == 1U);
}

static void test_async_memfetch_keeps_ring_and_fence_lifecycle(void)
{
    static struct model model;
    MiniGLRixBackend backend;
    MiniGLRixPlatform io;
    ZZ9KMiniGLPacketSetState state = state16();
    unsigned cleans;

    memset(&model, 0, sizeof(model));
    model.texture_bytes = sizeof(model.textures);
    model.csr[RIX_DRV_CSR_IDENTITY / 4U] = RIX_DRV_IDENTITY_VALUE;
    model.csr[RIX_DRV_CSR_VERSION / 4U] = RIX_DRV_VERSION_VALUE;
    model.csr[RIX_DRV_CSR_STATUS / 4U] = RIX_DRV_STATUS_IDLE;
    model.fifo_vacancy = FIFO_CAPACITY;
    model.complete_packets = 1U;
    io = platform(&model);
    io.async_feed = 1U;
    io.command_buffer_count = 2U;
    io.submit_mode = RIX_DRV_SUBMIT_MEMFETCH;
    minigl_rix_backend_init(&backend, &io);
    assert(minigl_rix_backend_available(&backend));
    assert(model.packet_count == 1U); /* Transport self-test. */

    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_clear(&backend, 64U, 64U, 0x03000000U,
                                    0x03100000U, GL_COLOR_BUFFER_BIT, 0U, 0U));
    cleans = model.cleans;
    assert(minigl_rix_backend_submit(&backend));
    assert(model.cleans > cleans);
    assert((backend.submitted_command_words[0] & 15U) == 0U);
    assert(model.cleaned_bytes ==
           backend.submitted_command_words[0] * sizeof(uint32_t));
    /* Submit itself handed the list over: one two-word envelope, no wait for
     * a later feed step. */
    assert(backend.ring_state[0] == MINIGL_RIX_RING_RENDERING);
    assert(model.packet_count == 2U);
    assert(model.last_tlf == 2U * sizeof(uint32_t));
    assert((model.packet[0] & 0xf0000000U) == RIX_DRV_MEMFETCH_ENVELOPE);
    assert(model.packet[1] == model.command_address[0]);
    assert(minigl_rix_backend_try_feed(&backend, RIX_DRV_FEED_SOURCE_SVC) ==
           RIX_DRV_FEED_DONE);
    assert(model.packet_count == 2U);
    /* Retirement is demand-driven: the present poll observes fence and idle. */
    assert(minigl_rix_backend_poll(&backend));
    assert(backend.ring_state[0] == MINIGL_RIX_RING_FREE);
}
static void init_async_memfetch_backend(MiniGLRixBackend *backend,
                                        struct model *model)
{
    MiniGLRixPlatform io;

    memset(model, 0, sizeof(*model));
    model->texture_bytes = sizeof(model->textures);
    model->csr[RIX_DRV_CSR_IDENTITY / 4U] = RIX_DRV_IDENTITY_VALUE;
    model->csr[RIX_DRV_CSR_VERSION / 4U] = RIX_DRV_VERSION_VALUE;
    model->csr[RIX_DRV_CSR_STATUS / 4U] = RIX_DRV_STATUS_IDLE;
    model->fifo_vacancy = FIFO_CAPACITY;
    model->complete_packets = 1U;
    io = platform(model);
    io.async_feed = 1U;
    io.command_buffer_count = 2U;
    io.submit_mode = RIX_DRV_SUBMIT_MEMFETCH;
    minigl_rix_backend_init(backend, &io);
    assert(minigl_rix_backend_available(backend));
    model->publish_count = 0U;
    model->retired_publications = 0U;
}

static void test_async_memfetch_error_publishes_accepted_envelope(void)
{
    static struct model model;
    MiniGLRixBackend backend;
    ZZ9KMiniGLPacketSetState state = state16();

    init_async_memfetch_backend(&backend, &model);
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_clear(&backend, 64U, 64U, 0x03000000U,
                                    0x03100000U, GL_COLOR_BUFFER_BIT, 0U, 0U));
    /* A DDR list is fed at submit time: the FIFO error that follows the
     * accepted envelope surfaces from submit itself. */
    model.fail_memfetch_after_packet = model.packet_count + 1U;
    assert(!minigl_rix_backend_submit(&backend));
    assert(backend.error);
    assert(model.publish_count == 1U && model.published_address != 0U);
    assert(minigl_rix_backend_try_feed(&backend, RIX_DRV_FEED_SOURCE_SVC) ==
           RIX_DRV_FEED_ERROR);
}

static void test_async_memfetch_abort_publishes_accepted_envelope(void)
{
    static struct model model;
    MiniGLRixBackend backend;
    ZZ9KMiniGLPacketSetState state = state16();

    init_async_memfetch_backend(&backend, &model);
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_clear(&backend, 64U, 64U, 0x03000000U,
                                    0x03100000U, GL_COLOR_BUFFER_BIT, 0U, 0U));
    /* Submit hands the list over at once; a full FIFO blocks that feed, which
     * is not a submit failure. */
    model.fifo_vacancy = 1U;
    assert(minigl_rix_backend_submit(&backend));
    assert(!backend.error);
    assert(backend.ring_state[0] == MINIGL_RIX_RING_FEEDING);
    model.fifo_vacancy = FIFO_CAPACITY;
    model.complete_packets = 0U;
    assert(minigl_rix_backend_abort_feed(&backend) == RIX_DRV_FEED_BLOCKED);
    assert(model.publish_count == 1U && model.published_address != 0U);
}

static void test_queued_work_does_not_keep_a_retired_fence_published(void)
{
    static struct model model;
    MiniGLRixBackend backend;
    ZZ9KMiniGLPacketSetState state = state16();
    card_pool_t pool;
    rasterix_fence_guard_hooks_t hooks = guard_hooks;
    uint32_t allocation;
    uint8_t stalled;
    uint8_t first;

    init_async_memfetch_backend(&backend, &model);
    hooks.context = &model;
    minigl_rix_backend_set_state(&backend, &state);
    model.complete_packets = 0U;
    assert(minigl_rix_backend_clear(&backend, 64U, 64U, 0x03000000U,
                                    0x03100000U, GL_COLOR_BUFFER_BIT, 0U, 0U));
    assert(minigl_rix_backend_submit(&backend));
    for (first = 0U; first < 2U; ++first)
        if (backend.ring_state[first] == MINIGL_RIX_RING_RENDERING)
            break;
    assert(first < 2U);
    /* The first list's fence has landed and the engine is idle.  The next
     * submit retires it before handing over its own list, whose feed stalls
     * on a full FIFO before the first envelope is accepted: the stalled list
     * must not keep the retired fence published. */
    *(uint16_t *)(void *)(model.command[first] + COMMAND_BYTES -
                          MINIGL_RIX_TEXTURE_PAGE_BYTES) =
        (uint16_t)backend.pending_fence[first];
    model.fifo_vacancy = 0U;
    backend.driver.fifo_vacancy_estimate = 0U;
    assert(minigl_rix_backend_clear(&backend, 64U, 64U, 0x03200000U,
                                    0x03300000U, GL_COLOR_BUFFER_BIT, 0U, 0U));
    assert(minigl_rix_backend_submit(&backend));
    for (stalled = 0U; stalled < 2U; ++stalled)
        if (backend.ring_state[stalled] == MINIGL_RIX_RING_FEEDING)
            break;
    assert(stalled < 2U);
    assert(backend.ring_state[1U - stalled] == MINIGL_RIX_RING_FREE);
    assert(model.published_address == 0U && model.published_sequence == 0U);
    assert(minigl_rix_backend_try_feed(&backend, RIX_DRV_FEED_SOURCE_PARKED) ==
           RIX_DRV_FEED_BLOCKED);
    assert(backend.ring_state[stalled] == MINIGL_RIX_RING_FEEDING);
    assert(model.published_address == 0U && model.published_sequence == 0U);

    assert(minigl_rix_backend_clear(&backend, 64U, 64U, 0x03400000U,
                                    0x03500000U, GL_COLOR_BUFFER_BIT, 0U, 0U));
    assert(minigl_rix_backend_submit(&backend));
    assert(backend.ring_state[1U - stalled] == MINIGL_RIX_RING_QUEUED);
    assert(minigl_rix_backend_abort_feed(&backend) == RIX_DRV_FEED_BLOCKED);
    minigl_rix_backend_abandon(&backend);

    card_pool_init(&pool);
    assert(card_pool_add_range(&pool, 0x10000000U, 0x10020000U, 0U) == 0);
    card_pool_open_range(&pool, 0U);
    allocation = card_pool_alloc(&pool, CARD_POOL_PAGE_BYTES,
                                 CARD_POOL_OWNER(CARD_POOL_CLASS_MINIGL, 2U));
    assert(allocation != 0U);
    rasterix_fence_guard_pool(&pool, 1, &hooks, 100U);
    assert(model.quarantined_mask == 0U);
    assert(model.guard_sleeps == 0U);
    assert(card_pool_free(&pool, allocation,
                          CARD_POOL_OWNER(CARD_POOL_CLASS_MINIGL, 2U)) == 1);
}


/* An ordinary untextured batch: an 18-word setup, then 40-word triangle
 * commands, more than one 16 KiB DDR chunk.  Chunk ends fall inside
 * triangles; the parser continues across envelopes, so every triangle and
 * the frame fence must arrive and the backend must stay enabled. */
static void test_memfetch_triangle_batch_spans_envelopes(void)
{
    static struct model model;
    MiniGLRixBackend backend;
    MiniGLRixPlatform io;
    ZZ9KMiniGLPacketSetState state = state16();
    MiniGLRixVertex a = vertex(2.0f, 2.0f, 0xff0000ffU);
    MiniGLRixVertex b = vertex(60.0f, 2.0f, 0x00ff00ffU);
    MiniGLRixVertex c = vertex(2.0f, 60.0f, 0x0000ffffU);
    unsigned index;
    int result;

    memset(&model, 0, sizeof(model));
    model.texture_bytes = sizeof(model.textures);
    model.csr[RIX_DRV_CSR_IDENTITY / 4U] = RIX_DRV_IDENTITY_VALUE;
    model.csr[RIX_DRV_CSR_VERSION / 4U] = RIX_DRV_VERSION_VALUE;
    model.csr[RIX_DRV_CSR_STATUS / 4U] = RIX_DRV_STATUS_IDLE;
    model.fifo_vacancy = FIFO_CAPACITY;
    model.complete_packets = 1U;
    io = platform(&model);
    io.async_feed = 1U;
    io.command_buffer_count = 2U;
    io.submit_mode = RIX_DRV_SUBMIT_MEMFETCH;
    minigl_rix_backend_init(&backend, &io);
    assert(minigl_rix_backend_available(&backend));
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_begin_draw(&backend, 64U, 64U, 0x03000000U,
                                         0x03100000U));
    for (index = 0U; index < 103U; ++index)
        assert(minigl_rix_backend_add_triangle(&backend, &a, &b, &c));
    /* The idle kick in end_draw submits the batch (nothing else is queued or
     * rendering) and submit feeds the whole list: both envelopes are
     * accepted without any later feed step, the parser continuing inside the
     * triangle the first chunk ends in. */
    model.packet_count = 0U;
    model.triangles_parsed = 0U;
    model.publish_count = 0U;
    assert(minigl_rix_backend_end_draw(&backend, 0x03000000U, 0x03100000U));
    assert(minigl_rix_backend_submit(&backend));
    assert(backend.submitted_command_words[0] >
           RIX_DRV_MEMFETCH_CHUNK_WORDS);
    assert(backend.ring_state[0] == MINIGL_RIX_RING_RENDERING);
    assert(model.publish_count != 0U && model.published_address != 0U);
    result = minigl_rix_backend_try_feed(&backend, RIX_DRV_FEED_SOURCE_SVC);
    assert(result == RIX_DRV_FEED_DONE);
    assert(minigl_rix_backend_available(&backend));
    assert(model.packet_count == 2U);
    assert(model.triangles_parsed == 103U);
    assert(model.parse_skip == 0U && model.parse_reg == 0U);
    assert(minigl_rix_backend_poll(&backend));
    assert(backend.ring_state[0] == MINIGL_RIX_RING_FREE);
}

/* A FIFO error following the first accepted envelope cannot make a synchronous
 * multi-envelope submission relinquish its list before the fence is observed. */
static void test_failed_sync_memfetch_submit_retains_list(void)
{
    static struct model model;
    MiniGLRixBackend backend;
    MiniGLRixPlatform io;
    ZZ9KMiniGLPacketSetState state = state16();
    MiniGLRixVertex a = vertex(2.0f, 2.0f, 0xff0000ffU);
    MiniGLRixVertex b = vertex(60.0f, 2.0f, 0x00ff00ffU);
    MiniGLRixVertex c = vertex(2.0f, 60.0f, 0x0000ffffU);
    uint16_t *fence;
    unsigned index;

    memset(&model, 0, sizeof(model));
    model.texture_bytes = sizeof(model.textures);
    model.csr[RIX_DRV_CSR_IDENTITY / 4U] = RIX_DRV_IDENTITY_VALUE;
    model.csr[RIX_DRV_CSR_VERSION / 4U] = RIX_DRV_VERSION_VALUE;
    model.csr[RIX_DRV_CSR_STATUS / 4U] = RIX_DRV_STATUS_IDLE;
    model.fifo_vacancy = FIFO_CAPACITY;
    model.complete_packets = 1U;
    io = platform(&model);
    io.submit_mode = RIX_DRV_SUBMIT_MEMFETCH;
    minigl_rix_backend_init(&backend, &io);
    assert(minigl_rix_backend_available(&backend));
    model.complete_packets = 0U;
    model.fail_memfetch_after_packet = model.packet_count + 1U;
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_begin_draw(&backend, 64U, 64U, 0x03000000U,
                                         0x03100000U));
    for (index = 0U; index < 103U; ++index)
        assert(minigl_rix_backend_add_triangle(&backend, &a, &b, &c));
    assert(minigl_rix_backend_end_draw(&backend, 0x03000000U, 0x03100000U));
    assert(!minigl_rix_backend_submit(&backend));
    assert(backend.pending[0] && backend.pending_fence[0] != 0U);
    assert(minigl_rix_backend_abort_feed(&backend) == RIX_DRV_FEED_BLOCKED);
    fence = (uint16_t *)(void *)(model.command[0] + COMMAND_BYTES -
                                 MINIGL_RIX_TEXTURE_PAGE_BYTES);
    *fence = (uint16_t)backend.pending_fence[0];
    assert(minigl_rix_backend_abort_feed(&backend) == RIX_DRV_FEED_DONE);
}

/* A forced stop in memfetch mode cannot recall the list: it pushes the rest
 * of the list being fed and reports DONE only once the list's fence has
 * landed with the engine idle. */
static void test_memfetch_abort_waits_for_list_fence(void)
{
    static struct model model;
    MiniGLRixBackend backend;
    MiniGLRixPlatform io;
    ZZ9KMiniGLPacketSetState state = state16();
    MiniGLRixVertex a = vertex(2.0f, 2.0f, 0xff0000ffU);
    MiniGLRixVertex b = vertex(60.0f, 2.0f, 0x00ff00ffU);
    MiniGLRixVertex c = vertex(2.0f, 60.0f, 0x0000ffffU);
    unsigned index;

    memset(&model, 0, sizeof(model));
    model.texture_bytes = sizeof(model.textures);
    model.csr[RIX_DRV_CSR_IDENTITY / 4U] = RIX_DRV_IDENTITY_VALUE;
    model.csr[RIX_DRV_CSR_VERSION / 4U] = RIX_DRV_VERSION_VALUE;
    model.csr[RIX_DRV_CSR_STATUS / 4U] = RIX_DRV_STATUS_IDLE;
    model.fifo_vacancy = FIFO_CAPACITY;
    model.complete_packets = 1U;
    io = platform(&model);
    io.async_feed = 1U;
    io.command_buffer_count = 2U;
    io.submit_mode = RIX_DRV_SUBMIT_MEMFETCH;
    minigl_rix_backend_init(&backend, &io);
    assert(minigl_rix_backend_available(&backend));
    model.complete_packets = 0U; /* The GPU has not reached the fence yet. */
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_begin_draw(&backend, 64U, 64U, 0x03000000U,
                                         0x03100000U));
    for (index = 0U; index < 103U; ++index)
        assert(minigl_rix_backend_add_triangle(&backend, &a, &b, &c));
    /* The first envelope is accepted at submit time and the FIFO then stalls,
     * leaving the list half fed. */
    model.packet_count = 0U;
    model.stall_after_packet = 1U;
    backend.driver.fifo_vacancy_estimate = 2U;
    assert(minigl_rix_backend_end_draw(&backend, 0x03000000U, 0x03100000U));
    assert(minigl_rix_backend_submit(&backend));
    assert(model.packet_count == 1U);
    assert(backend.ring_state[0] == MINIGL_RIX_RING_FEEDING);
    model.stall_after_packet = 0U;
    model.fifo_vacancy = FIFO_CAPACITY;

    model.fifo[RIX_DRV_FIFO_TDFR / 4U] = 0U;
    assert(minigl_rix_backend_abort_feed(&backend) == RIX_DRV_FEED_BLOCKED);
    assert(model.packet_count == 2U);       /* the list was finished */
    assert(model.fifo[RIX_DRV_FIFO_TDFR / 4U] == 0U);
    assert(backend.ring_state[0] == MINIGL_RIX_RING_RENDERING);
    minigl_rix_backend_quarantine_outstanding(&backend);
    assert(model.quarantined_mask == 7U);
    assert(minigl_rix_backend_abort_feed(&backend) == RIX_DRV_FEED_BLOCKED);
    *(uint16_t *)(void *)(model.command[0] + COMMAND_BYTES -
                          MINIGL_RIX_TEXTURE_PAGE_BYTES) =
        (uint16_t)backend.pending_fence[0];
    assert(minigl_rix_backend_abort_feed(&backend) == RIX_DRV_FEED_DONE);
    assert(backend.ring_state[0] == MINIGL_RIX_RING_FREE);
}

/* GL calls step the feeder on every SVC boundary.  With nothing left to
 * feed and only rendering buffers, such a step must not touch RasterIX,
 * maintain the cache or read a timer; only a caller that needs a buffer
 * back (a PARKED step) polls the fence. */
static void test_idle_feed_steps_touch_no_hardware(void)
{
    unsigned mode;

    for (mode = RIX_DRV_SUBMIT_INLINE; mode <= RIX_DRV_SUBMIT_MEMFETCH; ++mode) {
        static struct model model;
        MiniGLRixBackend backend;
        MiniGLRixPlatform io;
        ZZ9KMiniGLPacketSetState state = state16();
        unsigned step;

        memset(&model, 0, sizeof(model));
        model.texture_bytes = sizeof(model.textures);
        model.csr[RIX_DRV_CSR_IDENTITY / 4U] = RIX_DRV_IDENTITY_VALUE;
        model.csr[RIX_DRV_CSR_VERSION / 4U] = RIX_DRV_VERSION_VALUE;
        model.csr[RIX_DRV_CSR_STATUS / 4U] = RIX_DRV_STATUS_IDLE;
        model.fifo_vacancy = FIFO_CAPACITY;
        model.complete_packets = 1U; /* Only the transport self-test fence lands. */
        io = platform(&model);
        io.async_feed = 1U;
        io.command_buffer_count = 2U;
        io.submit_mode = (uint8_t)mode;
        minigl_rix_backend_init(&backend, &io);
        assert(minigl_rix_backend_available(&backend));
        model.complete_packets = 0U;
        minigl_rix_backend_set_state(&backend, &state);
        assert(minigl_rix_backend_clear(&backend, 64U, 64U, 0x03000000U,
                                        0x03100000U, GL_COLOR_BUFFER_BIT, 0U, 0U));
        assert(minigl_rix_backend_submit(&backend));
        /* DDR lists are handed over by submit; inline packets wait for a
         * feed step. */
        assert(backend.ring_state[0] == (mode == RIX_DRV_SUBMIT_MEMFETCH ?
                                         MINIGL_RIX_RING_RENDERING :
                                         MINIGL_RIX_RING_QUEUED));
        assert(minigl_rix_backend_try_feed(&backend, RIX_DRV_FEED_SOURCE_SVC) ==
               RIX_DRV_FEED_DONE);
        assert(backend.ring_state[0] == MINIGL_RIX_RING_RENDERING);

        model.csr_reads = 0U;
        model.fifo_reads = 0U;
        model.invalidates = 0U;
        for (step = 0U; step < 1000U; ++step) {
            assert(minigl_rix_backend_try_feed(&backend, step & 1U ?
                                               RIX_DRV_FEED_SOURCE_SVC :
                                               RIX_DRV_FEED_SOURCE_SCHEDULER) ==
                   RIX_DRV_FEED_DONE);
            assert(!minigl_rix_backend_feed_pending(&backend));
            assert(minigl_rix_backend_work_outstanding(&backend));
        }
        assert(model.csr_reads == 0U && model.fifo_reads == 0U);
        assert(model.invalidates == 0U);
        assert(backend.ring_state[0] == MINIGL_RIX_RING_RENDERING);

        /* The fence lands: an ordinary step still does not look... */
        *(uint16_t *)(void *)(model.command[0] + COMMAND_BYTES -
                              MINIGL_RIX_TEXTURE_PAGE_BYTES) =
            (uint16_t)backend.pending_fence[0];
        assert(minigl_rix_backend_try_feed(&backend, RIX_DRV_FEED_SOURCE_SVC) ==
               RIX_DRV_FEED_DONE);
        assert(backend.ring_state[0] == MINIGL_RIX_RING_RENDERING);
        assert(model.invalidates == 0U && model.csr_reads == 0U);
        /* ...a waiter observes fence and idle once. */
        assert(minigl_rix_backend_try_feed(&backend, RIX_DRV_FEED_SOURCE_PARKED) ==
               RIX_DRV_FEED_DONE);
        assert(backend.ring_state[0] == MINIGL_RIX_RING_FREE);
        assert(model.invalidates == 1U && model.csr_reads == 1U);
        assert(!minigl_rix_backend_work_outstanding(&backend));
    }
}

/* Filling the async ring must park until the feeder retires a buffer, rather
 * than failing an otherwise valid third submission in host builds. */
static void test_async_full_ring_parks(void)
{
    static struct model model;
    MiniGLRixBackend backend;
    MiniGLRixPlatform io;
    ZZ9KMiniGLPacketSetState state = state16();
    unsigned frame;

    memset(&model, 0, sizeof(model));
    model.texture_bytes = sizeof(model.textures);
    model.csr[RIX_DRV_CSR_IDENTITY / 4U] = RIX_DRV_IDENTITY_VALUE;
    model.csr[RIX_DRV_CSR_VERSION / 4U] = RIX_DRV_VERSION_VALUE;
    model.csr[RIX_DRV_CSR_STATUS / 4U] = RIX_DRV_STATUS_IDLE;
    model.fifo_vacancy = FIFO_CAPACITY;
    model.complete_packets = 1U;
    io = platform(&model);
    io.async_feed = 1U;
    io.command_buffer_count = 2U;
    io.yield_wait = yield_feed_and_retire;
    model.yield_backend = &backend;
    minigl_rix_backend_init(&backend, &io);
    minigl_rix_backend_set_state(&backend, &state);
    for (frame = 0U; frame < 3U; ++frame) {
        assert(minigl_rix_backend_clear(&backend, 64U, 64U, 0x03000000U,
                                        0x03100000U, GL_COLOR_BUFFER_BIT,
                                        frame, 0U));
        assert(minigl_rix_backend_submit(&backend));
    }
    assert(model.yield_calls != 0U);
}

static void test_async_texture_reuse_parks(void)
{
    static struct model model;
    static uint32_t texture[16U * 16U];
    MiniGLRixBackend backend;
    MiniGLRixPlatform io;
    ZZ9KMiniGLPacketSetState state = state16();

    memset(&model, 0, sizeof(model));
    model.texture_bytes = MINIGL_RIX_TEXTURE_PAGE_BYTES;
    model.csr[RIX_DRV_CSR_IDENTITY / 4U] = RIX_DRV_IDENTITY_VALUE;
    model.csr[RIX_DRV_CSR_VERSION / 4U] = RIX_DRV_VERSION_VALUE;
    model.csr[RIX_DRV_CSR_STATUS / 4U] = RIX_DRV_STATUS_IDLE;
    model.fifo_vacancy = FIFO_CAPACITY;
    model.complete_packets = 1U;
    io = platform(&model);
    io.async_feed = 1U;
    io.command_buffer_count = 2U;
    io.yield_wait = yield_feed_and_retire;
    model.yield_backend = &backend;
    minigl_rix_backend_init(&backend, &io);
    assert(minigl_rix_backend_upload_texture(&backend, 1U, 0U, texture, 16U, 16U,
                                              ZZ9K_MGL_TEX_INTERNAL_RGB));
    minigl_rix_backend_tex_params(&backend, 1U, GL_NEAREST, GL_NEAREST,
                                  GL_REPEAT, GL_REPEAT);
    minigl_rix_backend_bind_texture(&backend, 0U, 1U);
    state.enabled_flags = ZZ9K_MGL_STATE_TEXTURE_2D_0;
    minigl_rix_backend_set_state(&backend, &state);
    assert(submit_texture(&backend, 1U));
    assert(minigl_rix_backend_upload_texture(&backend, 1U, 0U, texture, 16U, 16U,
                                              ZZ9K_MGL_TEX_INTERNAL_RGB));
    assert(model.yield_calls != 0U);
}

static void test_async_target_reuse_parks(void)
{
    static struct model model;
    static uint32_t target[512] __attribute__((aligned(MINIGL_RIX_TEXTURE_PAGE_BYTES)));
    MiniGLRixBackend backend;
    MiniGLRixPlatform io;
    ZZ9KMiniGLPacketSetState state = state16();

    memset(&model, 0, sizeof(model));
    model.texture_bytes = sizeof(model.textures);
    model.csr[RIX_DRV_CSR_IDENTITY / 4U] = RIX_DRV_IDENTITY_VALUE;
    model.csr[RIX_DRV_CSR_VERSION / 4U] = RIX_DRV_VERSION_VALUE;
    model.csr[RIX_DRV_CSR_STATUS / 4U] = RIX_DRV_STATUS_IDLE;
    model.fifo_vacancy = FIFO_CAPACITY;
    model.complete_packets = 1U;
    io = platform(&model);
    io.async_feed = 1U;
    io.command_buffer_count = 2U;
    io.yield_wait = yield_feed_and_retire;
    model.yield_backend = &backend;
    minigl_rix_backend_init(&backend, &io);
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_clear(&backend, 2U, 2U, (uint32_t)(uintptr_t)target,
                                    0x03100000U, GL_COLOR_BUFFER_BIT, 0U, 0U));
    assert(minigl_rix_backend_submit(&backend));
    assert(minigl_rix_backend_prepare_target(&backend, target, 4U));
    assert(model.yield_calls != 0U);
}

static void test_async_feeds_submission_order_after_slot_reuse(void)
{
    static struct model model;
    MiniGLRixBackend backend;
    MiniGLRixPlatform io;
    ZZ9KMiniGLPacketSetState state = state16();

    memset(&model, 0, sizeof(model));
    model.texture_bytes = sizeof(model.textures);
    model.csr[RIX_DRV_CSR_IDENTITY / 4U] = RIX_DRV_IDENTITY_VALUE;
    model.csr[RIX_DRV_CSR_VERSION / 4U] = RIX_DRV_VERSION_VALUE;
    model.csr[RIX_DRV_CSR_STATUS / 4U] = RIX_DRV_STATUS_IDLE;
    model.fifo_vacancy = FIFO_CAPACITY;
    model.complete_packets = 1U;
    io = platform(&model);
    io.async_feed = 1U;
    io.command_buffer_count = 2U;
    io.owner_generation = 17U;
    minigl_rix_backend_init(&backend, &io);
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_clear(&backend, 64U, 64U, 0x03000000U,
                                    0x03100000U, GL_COLOR_BUFFER_BIT, 1U, 0U));
    assert(minigl_rix_backend_submit(&backend));
    assert(minigl_rix_backend_clear(&backend, 64U, 64U, 0x03000000U,
                                    0x03100000U, GL_COLOR_BUFFER_BIT, 2U, 0U));
    assert(minigl_rix_backend_submit(&backend));
    assert(minigl_rix_backend_try_feed(&backend, RIX_DRV_FEED_SOURCE_SVC) ==
           RIX_DRV_FEED_DONE);
    assert(backend.feed_buffer == 0U);
    /* Simulate slot 0's observed fence retirement without giving the feeder
     * another chance to start slot 1 before slot 0 is reused. */
    backend.ring_state[0] = MINIGL_RIX_RING_FREE;
    backend.pending[0] = 0U;
    backend.pending_fence[0] = 0U;
    assert(minigl_rix_backend_clear(&backend, 64U, 64U, 0x03000000U,
                                    0x03100000U, GL_COLOR_BUFFER_BIT, 3U, 0U));
    assert(minigl_rix_backend_submit(&backend));
    assert(backend.ring_state[0] == MINIGL_RIX_RING_QUEUED);
    assert(backend.ring_state[1] == MINIGL_RIX_RING_QUEUED);
    assert(minigl_rix_backend_try_feed(&backend, RIX_DRV_FEED_SOURCE_SCHEDULER) ==
           RIX_DRV_FEED_DONE);
    assert(backend.feed_buffer == 1U);
}

static void test_async_stale_generation_is_not_fed(void)
{
    static struct model model;
    MiniGLRixBackend backend;
    MiniGLRixPlatform io;
    ZZ9KMiniGLPacketSetState state = state16();

    memset(&model, 0, sizeof(model));
    model.texture_bytes = sizeof(model.textures);
    model.csr[RIX_DRV_CSR_IDENTITY / 4U] = RIX_DRV_IDENTITY_VALUE;
    model.csr[RIX_DRV_CSR_VERSION / 4U] = RIX_DRV_VERSION_VALUE;
    model.csr[RIX_DRV_CSR_STATUS / 4U] = RIX_DRV_STATUS_IDLE;
    model.fifo_vacancy = FIFO_CAPACITY;
    model.complete_packets = 1U;
    io = platform(&model);
    io.async_feed = 1U;
    io.command_buffer_count = 2U;
    io.owner_generation = 21U;
    minigl_rix_backend_init(&backend, &io);
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_clear(&backend, 64U, 64U, 0x03000000U,
                                    0x03100000U, GL_COLOR_BUFFER_BIT, 0U, 0U));
    assert(minigl_rix_backend_submit(&backend));
    backend.platform.owner_generation = 22U;
    assert(minigl_rix_backend_try_feed(&backend, RIX_DRV_FEED_SOURCE_SVC) ==
           RIX_DRV_FEED_ERROR);
    assert(model.packet_count == 0U);
    assert(backend.error);
}

/* A feed error is terminal: callers that were prepared to park must observe
 * backend failure instead of continuing to wait on a ring entry which can no
 * longer advance. */
static void test_async_feed_error_terminates_waits(void)
{
    static struct model model;
    MiniGLRixBackend backend;
    MiniGLRixPlatform io;
    ZZ9KMiniGLPacketSetState state = state16();

    memset(&model, 0, sizeof(model));
    model.texture_bytes = sizeof(model.textures);
    model.csr[RIX_DRV_CSR_IDENTITY / 4U] = RIX_DRV_IDENTITY_VALUE;
    model.csr[RIX_DRV_CSR_VERSION / 4U] = RIX_DRV_VERSION_VALUE;
    model.csr[RIX_DRV_CSR_STATUS / 4U] = RIX_DRV_STATUS_IDLE;
    model.fifo_vacancy = FIFO_CAPACITY;
    model.complete_packets = 1U;
    model.dma_launch_error = 1;
    io = platform(&model);
    io.async_feed = 1U;
    io.command_buffer_count = 2U;
    io.dma_ready = dma_ready;
    io.dma_start_nonblocking = dma_start_nonblocking;
    io.dma_complete = dma_retire;
    minigl_rix_backend_init(&backend, &io);
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_clear(&backend, 64U, 64U, 0x03000000U,
                                    0x03100000U, GL_COLOR_BUFFER_BIT, 0U, 0U));
    assert(minigl_rix_backend_submit(&backend));
    assert(minigl_rix_backend_try_feed(&backend, RIX_DRV_FEED_SOURCE_SVC) ==
           RIX_DRV_FEED_ERROR);
    assert(!minigl_rix_backend_feed_pending(&backend));
    assert(!minigl_rix_backend_drain(&backend));
}

static void test_async_abort_preserves_staged_and_rendering_buffers(void)
{
    struct model model;
    MiniGLRixBackend backend;
    MiniGLRixPlatform io;
    ZZ9KMiniGLPacketSetState state = state16();

    memset(&model, 0, sizeof(model));
    model.command_count = MINIGL_RIX_COMMAND_BUFFERS;
    model.texture_bytes = sizeof(model.textures);
    model.complete_packets = 0U;
    model.fifo_vacancy = FIFO_CAPACITY;
    model.csr[RIX_DRV_CSR_IDENTITY / 4U] = RIX_DRV_IDENTITY_VALUE;
    model.csr[RIX_DRV_CSR_VERSION / 4U] = RIX_DRV_VERSION_VALUE;
    model.csr[RIX_DRV_CSR_STATUS / 4U] = RIX_DRV_STATUS_IDLE;
    io = platform(&model);
    io.async_feed = 1U;
    io.command_buffer_count = MINIGL_RIX_COMMAND_BUFFERS;
    io.dma_ready = dma_ready;
    io.dma_start_nonblocking = dma_start_state;
    io.dma_complete = dma_state;
    io.dma_abort = dma_abort_state;
    minigl_rix_backend_init(&backend, &io);
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_clear(&backend, 64U, 64U, 0x03000000U,
                                    0x03100000U, GL_COLOR_BUFFER_BIT, 0U, 0U));
    assert(minigl_rix_backend_submit(&backend));

    model.dma_launch_error = RIX_DRV_DMA_PENDING;
    model.dma_fail = RIX_DRV_DMA_PENDING;
    assert(minigl_rix_backend_try_feed(&backend, RIX_DRV_FEED_SOURCE_SVC) ==
           RIX_DRV_FEED_BLOCKED);
    assert(backend.ring_state[0] == MINIGL_RIX_RING_FEEDING);
    assert(minigl_rix_backend_abort_feed(&backend) == RIX_DRV_FEED_BLOCKED);
    assert(backend.ring_state[0] == MINIGL_RIX_RING_FEEDING);
    model.dma_fail = RIX_DRV_DMA_COMPLETE;
    assert(minigl_rix_backend_abort_feed(&backend) == RIX_DRV_FEED_DONE);
    assert(backend.ring_state[0] == MINIGL_RIX_RING_FEEDING);

    minigl_rix_backend_abandon(&backend);
    memset(&model, 0, sizeof(model));
    model.command_count = MINIGL_RIX_COMMAND_BUFFERS;
    model.texture_bytes = sizeof(model.textures);
    model.complete_packets = 1U;
    model.fifo_vacancy = FIFO_CAPACITY;
    model.csr[RIX_DRV_CSR_IDENTITY / 4U] = RIX_DRV_IDENTITY_VALUE;
    model.csr[RIX_DRV_CSR_VERSION / 4U] = RIX_DRV_VERSION_VALUE;
    model.csr[RIX_DRV_CSR_STATUS / 4U] = RIX_DRV_STATUS_IDLE;
    io = platform(&model);
    io.async_feed = 1U;
    io.command_buffer_count = MINIGL_RIX_COMMAND_BUFFERS;
    minigl_rix_backend_init(&backend, &io);
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_clear(&backend, 64U, 64U, 0x03000000U,
                                    0x03100000U, GL_COLOR_BUFFER_BIT, 0U, 0U));
    assert(minigl_rix_backend_submit(&backend));
    assert(minigl_rix_backend_try_feed(&backend, RIX_DRV_FEED_SOURCE_SVC) ==
           RIX_DRV_FEED_DONE);
    assert((model.fifo[RIX_DRV_FIFO_ISR / 4U] & RIX_DRV_FIFO_ISR_TSE) == 0U);
}

static void init_async8(MiniGLRixBackend *backend, struct model *model, int delayed_dma)
{
    MiniGLRixPlatform io;
    ZZ9KMiniGLPacketSetState state = state16();

    memset(model, 0, sizeof(*model));
    model->command_count = MINIGL_RIX_COMMAND_BUFFERS;
    model->texture_bytes = sizeof(model->textures);
    model->fifo_vacancy = FIFO_CAPACITY;
    model->csr[RIX_DRV_CSR_IDENTITY / 4U] = RIX_DRV_IDENTITY_VALUE;
    model->csr[RIX_DRV_CSR_VERSION / 4U] = RIX_DRV_VERSION_VALUE;
    model->csr[RIX_DRV_CSR_STATUS / 4U] = RIX_DRV_STATUS_IDLE;
    model->dma_launch_state = RIX_DRV_DMA_COMPLETE;
    model->dma_complete_state = RIX_DRV_DMA_COMPLETE;
    model->dma_abort_state = RIX_DRV_DMA_COMPLETE;
    io = platform(model);
    io.async_feed = 1U;
    io.command_buffer_count = MINIGL_RIX_COMMAND_BUFFERS;
    if (delayed_dma) {
        io.dma_ready = dma_ready;
        io.dma_start_nonblocking = dma_start_delayed;
        io.dma_complete = dma_complete_delayed;
        io.dma_abort = dma_abort_delayed;
    }
    minigl_rix_backend_init(backend, &io);
    minigl_rix_backend_set_state(backend, &state);
}

static void queue_async_clear(MiniGLRixBackend *backend, uint32_t color)
{
    assert(minigl_rix_backend_clear(backend, 64U, 64U, 0x03000000U,
                                    0x03100000U, GL_COLOR_BUFFER_BIT, color, 0U));
    assert(minigl_rix_backend_submit(backend));
}

static void assert_async_rebind_feeds_cleanly(MiniGLRixBackend *backend,
                                              struct model *model)
{
    init_async8(backend, model, 0);
    queue_async_clear(backend, 0U);
    assert(minigl_rix_backend_try_feed(backend, RIX_DRV_FEED_SOURCE_SVC) ==
           RIX_DRV_FEED_DONE);
    *(uint16_t *)(void *)(model->command[0] + COMMAND_BYTES -
                          MINIGL_RIX_TEXTURE_PAGE_BYTES) =
        (uint16_t)backend->pending_fence[0];
    assert(minigl_rix_backend_try_feed(backend, RIX_DRV_FEED_SOURCE_PARKED) ==
           RIX_DRV_FEED_DONE);
    assert(backend->ring_state[0] == MINIGL_RIX_RING_FREE);
    assert((model->fifo[RIX_DRV_FIFO_ISR / 4U] & RIX_DRV_FIFO_ISR_TSE) == 0U);
}

/* A stop may arrive with only a header staged, with PL330 outstanding, just
 * after its TLF, or while RasterIX executes.  No slot may be released until
 * the applicable hardware proof (DMA abort or fence+idle) has occurred. */
static void test_async_abort_waits_for_every_inflight_stage(void)
{
    enum { HEADER_STAGED, DMA_PENDING, TLF_COMMITTED, RENDERING };
    unsigned stage;

    for (stage = HEADER_STAGED; stage <= RENDERING; ++stage) {
        MiniGLRixBackend backend;
        struct model model;

        init_async8(&backend, &model, 1);
        queue_async_clear(&backend, stage);
        if (stage == HEADER_STAGED) {
            model.dma_launch_state = RIX_DRV_DMA_PENDING;
            assert(minigl_rix_backend_try_feed(&backend, RIX_DRV_FEED_SOURCE_SVC) ==
                   RIX_DRV_FEED_BLOCKED);
            assert(backend.feed.pending_launch);
        } else {
            model.dma_launch_state = RIX_DRV_DMA_COMPLETE;
            model.dma_complete_state = RIX_DRV_DMA_PENDING;
            assert(minigl_rix_backend_try_feed(&backend, RIX_DRV_FEED_SOURCE_SVC) ==
                   RIX_DRV_FEED_PROGRESS);
            assert(backend.feed.pending_dma);
            if (stage >= TLF_COMMITTED) {
                model.dma_complete_state = RIX_DRV_DMA_COMPLETE;
                assert(minigl_rix_backend_try_feed(&backend, RIX_DRV_FEED_SOURCE_SVC) ==
                       RIX_DRV_FEED_DONE);
                assert(model.packet_count == 1U);
                assert(backend.ring_state[0] == MINIGL_RIX_RING_RENDERING);
                if (stage == RENDERING)
                    assert(minigl_rix_backend_try_feed(
                               &backend, RIX_DRV_FEED_SOURCE_SCHEDULER) ==
                           RIX_DRV_FEED_DONE);
            }
        }
        assert(backend.ring_state[0] != MINIGL_RIX_RING_FREE);
        assert(backend.pending_color_address[0] == 0x03000000U);
        if (stage < TLF_COMMITTED) {
            model.dma_abort_state = RIX_DRV_DMA_PENDING;
            assert(minigl_rix_backend_abort_feed(&backend) == RIX_DRV_FEED_BLOCKED);
            assert(backend.ring_state[0] == MINIGL_RIX_RING_FEEDING);
            model.dma_abort_state = RIX_DRV_DMA_COMPLETE;
            assert(minigl_rix_backend_abort_feed(&backend) == RIX_DRV_FEED_DONE);
        } else {
            assert(minigl_rix_backend_abort_feed(&backend) == RIX_DRV_FEED_DONE);
            *(uint16_t *)(void *)(model.command[0] + COMMAND_BYTES -
                                  MINIGL_RIX_TEXTURE_PAGE_BYTES) =
                (uint16_t)backend.pending_fence[0];
            assert(minigl_rix_backend_try_feed(&backend, RIX_DRV_FEED_SOURCE_PARKED) ==
                   RIX_DRV_FEED_DONE);
            assert(backend.ring_state[0] == MINIGL_RIX_RING_FREE);
        }
        assert(backend.ring_state[0] != MINIGL_RIX_RING_FREE ||
               stage >= TLF_COMMITTED);
        minigl_rix_backend_abandon(&backend);
        assert_async_rebind_feeds_cleanly(&backend, &model);
    }
}

static void test_async_drain_waits_for_fence_and_idle(void)
{
    unsigned order;

    for (order = 0U; order != 2U; ++order) {
        MiniGLRixBackend backend;
        struct model model;

        init_async8(&backend, &model, 0);
        model.yield_backend = &backend;
        backend.platform.yield_wait = yield_delayed_completion;
        model.csr[RIX_DRV_CSR_STATUS / 4U] = RIX_DRV_STATUS_BUSY;
        model.fence_after_rendering_yields = order == 0U ? 1U : 2U;
        model.idle_after_yields = order == 0U ? 0U : 1U;
        model.idle_after_fence_yields = order == 0U ? 1U : 0U;
        queue_async_clear(&backend, order);
        assert(minigl_rix_backend_drain(&backend));
        assert(model.fence_signaled);
        assert(model.csr[RIX_DRV_CSR_STATUS / 4U] == RIX_DRV_STATUS_IDLE);
        assert(backend.ring_state[0] == MINIGL_RIX_RING_FREE);
    }
}
static int test_cannot_park(void *ctx)
{
    (void)ctx;
    return 0;
}

static void test_async_drain_cannot_park_does_bounded_feed_and_returns_incomplete(void)
{
    MiniGLRixBackend backend;
    struct model model;

    init_async8(&backend, &model, 0);
    backend.platform.can_park = test_cannot_park;
    model.yield_backend = &backend;
    backend.platform.yield_wait = yield_delayed_completion;
    model.csr[RIX_DRV_CSR_STATUS / 4U] = RIX_DRV_STATUS_BUSY;
    queue_async_clear(&backend, 0);
    assert(minigl_rix_backend_drain(&backend) == 0);
    assert(backend.error == 0);
    assert(minigl_rix_backend_work_outstanding(&backend));
}

static void test_async_feed_mmio_when_dma_start_nonblocking_null(void)
{
    MiniGLRixBackend backend;
    struct model model;

    init_async8(&backend, &model, 0);
    backend.platform.dma_start_nonblocking = NULL;
    backend.platform.dma_complete = NULL;
    queue_async_clear(&backend, 0);
    assert(minigl_rix_backend_try_feed(&backend, RIX_DRV_FEED_SOURCE_SVC) == RIX_DRV_FEED_DONE);
    assert(backend.error == 0);
    assert(backend.ring_state[0] == MINIGL_RIX_RING_RENDERING);
}

static void arm_parked_feed_error(MiniGLRixBackend *backend, struct model *model)
{
    model->yield_backend = backend;
    backend->platform.yield_wait = yield_delayed_completion;
    model->dma_launch_state = RIX_DRV_DMA_PENDING;
    model->fail_feed_on_yield = 1;
}

static void test_async_feed_error_wakes_parked_waiters(void)
{
    static uint32_t target[512] __attribute__((aligned(MINIGL_RIX_TEXTURE_PAGE_BYTES)));
    static uint32_t texture[16U * 16U];
    MiniGLRixBackend backend;
    struct model model;
    unsigned index;

    init_async8(&backend, &model, 1);
    for (index = 0U; index < MINIGL_RIX_COMMAND_BUFFERS; ++index)
        queue_async_clear(&backend, index);
    arm_parked_feed_error(&backend, &model);
    assert(minigl_rix_backend_clear(&backend, 64U, 64U, 0x03000000U,
                                    0x03100000U, GL_COLOR_BUFFER_BIT, 9U, 0U));
    assert(!minigl_rix_backend_submit(&backend));
    assert(backend.error && model.yield_calls != 0U);

    init_async8(&backend, &model, 1);
    queue_async_clear(&backend, 0U);
    arm_parked_feed_error(&backend, &model);
    assert(!minigl_rix_backend_drain(&backend));
    assert(backend.error && model.yield_calls != 0U);

    init_async8(&backend, &model, 1);
    assert(minigl_rix_backend_prepare_target(&backend, target, 4U));
    queue_async_clear(&backend, 0U);
    arm_parked_feed_error(&backend, &model);
    assert(!minigl_rix_backend_make_cpu_visible(&backend, target, 4U));
    assert(backend.error && model.yield_calls != 0U);

    init_async8(&backend, &model, 1);
    assert(minigl_rix_backend_clear(&backend, 64U, 64U, (uint32_t)(uintptr_t)target,
                                    0x03100000U, GL_COLOR_BUFFER_BIT, 0U, 0U));
    assert(minigl_rix_backend_submit(&backend));
    arm_parked_feed_error(&backend, &model);
    assert(!minigl_rix_backend_prepare_target(&backend, target, 4U));
    assert(backend.error && model.yield_calls != 0U);

    init_async8(&backend, &model, 1);
    model.texture_bytes = MINIGL_RIX_TEXTURE_PAGE_BYTES;
    backend.platform.texture_bytes = model.texture_bytes;
    assert(minigl_rix_backend_upload_texture(&backend, 1U, 0U, texture, 16U, 16U,
                                              ZZ9K_MGL_TEX_INTERNAL_RGB));
    minigl_rix_backend_tex_params(&backend, 1U, GL_NEAREST, GL_NEAREST,
                                  GL_REPEAT, GL_REPEAT);
    assert(submit_texture(&backend, 1U));
    arm_parked_feed_error(&backend, &model);
    assert(!minigl_rix_backend_upload_texture(&backend, 1U, 0U, texture, 16U, 16U,
                                               ZZ9K_MGL_TEX_INTERNAL_RGB));
    assert(backend.error && model.yield_calls != 0U);
}

/* This is the unbind path's contract: a normal teardown drains every sealed
 * entry instead of throwing the queued frames away. */
static void test_async_unbind_drain_renders_all_queued_work(void)
{
    MiniGLRixBackend backend;
    struct model model;
    unsigned index;

    init_async8(&backend, &model, 0);
    model.yield_backend = &backend;
    backend.platform.yield_wait = yield_delayed_completion;
    model.fence_after_yields = 1U;
    model.idle_after_yields = 1U;
    for (index = 0U; index < MINIGL_RIX_COMMAND_BUFFERS; ++index)
        queue_async_clear(&backend, index);
    assert(minigl_rix_backend_drain(&backend));
    assert(model.packet_count == MINIGL_RIX_COMMAND_BUFFERS);
    for (index = 0U; index < MINIGL_RIX_COMMAND_BUFFERS; ++index)
        assert(backend.ring_state[index] == MINIGL_RIX_RING_FREE);
}

static void test_async_readpixels_drain_waits_for_delayed_completion(void)
{
    static uint32_t target[512] __attribute__((aligned(MINIGL_RIX_TEXTURE_PAGE_BYTES)));
    MiniGLRixBackend backend;
    struct model model;

    init_async8(&backend, &model, 0);
    model.yield_backend = &backend;
    backend.platform.yield_wait = yield_delayed_completion;
    model.csr[RIX_DRV_CSR_STATUS / 4U] = RIX_DRV_STATUS_BUSY;
    model.fence_after_yields = 1U;
    model.idle_after_yields = 2U;
    assert(minigl_rix_backend_prepare_target(&backend, target, 4U));
    queue_async_clear(&backend, 0U);
    assert(minigl_rix_backend_make_cpu_visible(&backend, target, 4U));
    assert(model.yield_calls >= 2U);
    assert(backend.ring_state[0] == MINIGL_RIX_RING_FREE);
}

static void test_async_wait_watchdog_disables_backend(void)
{
    MiniGLRixBackend backend;
    struct model model;

    init_async8(&backend, &model, 0);
    backend.command_buffer_count = 2U;
    backend.platform.yield_wait = yield_watchdog;
    g_now_us = 0U;
    g_watchdog_logs = 0U;
    g_rix_test_log = count_log;
    g_disabled_logs = 0U;
    queue_async_clear(&backend, 0U);
    queue_async_clear(&backend, 1U);
    assert(minigl_rix_backend_clear(&backend, 64U, 64U, 0x03000000U,
                                    0x03100000U, GL_COLOR_BUFFER_BIT, 2U, 0U));
    assert(!minigl_rix_backend_submit(&backend));
    assert(g_now_us >= 3000000U);
    assert(g_watchdog_logs == 4U);
    assert(g_disabled_logs == 1U && backend.error);
    g_rix_test_log = NULL;
}

static void test_async_wait_completion_at_deadline_succeeds(void)
{
    MiniGLRixBackend backend;
    struct model model;

    init_async8(&backend, &model, 0);
    model.yield_backend = &backend;
    backend.platform.yield_wait = yield_deadline_completion;
    model.csr[RIX_DRV_CSR_STATUS / 4U] = RIX_DRV_STATUS_BUSY;
    g_now_us = 0U;
    queue_async_clear(&backend, 0U);
    assert(minigl_rix_backend_drain(&backend));
    assert(!backend.error && g_now_us == 3000000U);
}

static void test_async_error_does_not_block_retirement(void)
{
    MiniGLRixBackend backend;
    struct model model;

    init_async8(&backend, &model, 0);
    queue_async_clear(&backend, 0U);
    assert(minigl_rix_backend_try_feed(&backend, RIX_DRV_FEED_SOURCE_SVC) ==
           RIX_DRV_FEED_DONE);
    *(uint16_t *)(void *)(model.command[0] + COMMAND_BYTES -
                          MINIGL_RIX_TEXTURE_PAGE_BYTES) =
        (uint16_t)backend.pending_fence[0];
    backend.error = 1U;
    assert(minigl_rix_backend_try_feed(&backend, RIX_DRV_FEED_SOURCE_PARKED) ==
           RIX_DRV_FEED_ERROR);
    assert(backend.ring_state[0] == MINIGL_RIX_RING_FREE);
}

static void test_async_sequence_mismatch_disables_backend(void)
{
    MiniGLRixBackend backend;
    struct model model;

    init_async8(&backend, &model, 0);
    queue_async_clear(&backend, 0U);
    ++backend.submission_sequence[0];
    assert(minigl_rix_backend_try_feed(&backend, RIX_DRV_FEED_SOURCE_SVC) ==
           RIX_DRV_FEED_ERROR);
    assert(backend.error);
}

/* A feed error in the non-parking drain must not look like completion:
 * texture fence bookkeeping stays, and the caller must not reuse storage. */
static void test_bounded_drain_feed_error_is_not_success(void)
{
    MiniGLRixBackend backend;
    struct model model;

    init_async8(&backend, &model, 1);
    backend.platform.can_park = test_cannot_park;
    model.dma_pending_grants = 1U;
    model.dma_launch_state = RIX_DRV_DMA_ERROR;
    queue_async_clear(&backend, 1U);
    backend.textures[0].last_used_fence = 7U;
    assert(!minigl_rix_backend_drain(&backend));
    assert(backend.error);
    assert(backend.textures[0].last_used_fence == 7U);
}

static void test_async_poll_feed_error_is_not_success(void)
{
    MiniGLRixBackend backend;
    struct model model;

    init_async8(&backend, &model, 1);
    model.dma_launch_state = RIX_DRV_DMA_ERROR;
    queue_async_clear(&backend, 1U);
    backend.textures[0].last_used_fence = 9U;
    assert(!minigl_rix_backend_poll(&backend));
    assert(backend.error);
    assert(backend.textures[0].last_used_fence == 9U);
}

static void test_pinned_reupload_keeps_storage_when_drain_fails(void)
{
    static uint32_t source[16U * 16U];
    MiniGLRixBackend backend;
    struct model model;
    uint16_t page;
    uint16_t old;

    init_async8(&backend, &model, 1);
    backend.platform.can_park = test_cannot_park;
    model.texture_bytes = MINIGL_RIX_TEXTURE_PAGE_BYTES;
    backend.platform.texture_bytes = model.texture_bytes;
    memset(source, 0xff, sizeof(source));
    assert(minigl_rix_backend_upload_texture(&backend, 4U, 0U, source, 16U, 16U,
                                              ZZ9K_MGL_TEX_INTERNAL_RGB));
    minigl_rix_backend_tex_params(&backend, 4U, GL_NEAREST, GL_NEAREST,
                                  GL_REPEAT, GL_REPEAT);
    assert(submit_texture(&backend, 4U));
    assert(minigl_rix_backend_submit(&backend));
    assert(backend.textures[0].pin_count != 0U);
    page = backend.textures[0].first_page;
    old = stored_texel(&backend, &backend.textures[0], 0U);
    model.dma_pending_grants = 1U;
    model.dma_launch_state = RIX_DRV_DMA_ERROR;
    source[0] = 0x00ff00ffU;
    assert(!minigl_rix_backend_upload_texture(&backend, 4U, 0U, source, 16U, 16U,
                                               ZZ9K_MGL_TEX_INTERNAL_RGB));
    assert(backend.textures[0].valid);
    assert(backend.textures[0].first_page == page);
    assert(stored_texel(&backend, &backend.textures[0], 0U) == old);
}

/* ---- Eager feed, in-order retirement, per-target readiness ---- */

#define TARGET_A 0x03000000U
#define TARGET_B 0x03200000U
#define TARGET_C 0x03400000U
#define TARGET_D 0x03600000U
#define TARGET_UNUSED 0x03800000U
#define EAGER_DEPTH 0x03100000U

/* Eight-buffer asynchronous DDR-list backend.  After init no fence lands on
 * its own and the engine reports busy: the test decides when each fence
 * arrives and when the engine goes idle. */
static void init_eager(MiniGLRixBackend *backend, struct model *model)
{
    MiniGLRixPlatform io;
    ZZ9KMiniGLPacketSetState state = state16();

    memset(model, 0, sizeof(*model));
    model->command_count = MINIGL_RIX_COMMAND_BUFFERS;
    model->texture_bytes = sizeof(model->textures);
    model->fifo_vacancy = FIFO_CAPACITY;
    model->complete_packets = 1U;
    model->csr[RIX_DRV_CSR_IDENTITY / 4U] = RIX_DRV_IDENTITY_VALUE;
    model->csr[RIX_DRV_CSR_VERSION / 4U] = RIX_DRV_VERSION_VALUE;
    model->csr[RIX_DRV_CSR_STATUS / 4U] = RIX_DRV_STATUS_IDLE;
    io = platform(model);
    io.async_feed = 1U;
    io.command_buffer_count = MINIGL_RIX_COMMAND_BUFFERS;
    io.submit_mode = RIX_DRV_SUBMIT_MEMFETCH;
    minigl_rix_backend_init(backend, &io);
    assert(minigl_rix_backend_available(backend));
    model->complete_packets = 0U;
    model->csr[RIX_DRV_CSR_STATUS / 4U] = RIX_DRV_STATUS_BUSY;
    minigl_rix_backend_set_state(backend, &state);
}

static void land_fence(struct model *model, const MiniGLRixBackend *backend,
                       unsigned index)
{
    *(uint16_t *)(void *)(model->command[index] + COMMAND_BYTES -
                          MINIGL_RIX_TEXTURE_PAGE_BYTES) =
        (uint16_t)backend->pending_fence[index];
}

static void set_engine_idle(struct model *model, int idle)
{
    model->csr[RIX_DRV_CSR_STATUS / 4U] = idle ? RIX_DRV_STATUS_IDLE :
                                                 RIX_DRV_STATUS_BUSY;
}

/* Clears `color` and submits it as its own ring entry; returns the entry. */
static unsigned submit_clear_to(MiniGLRixBackend *backend, uint32_t color)
{
    assert(minigl_rix_backend_clear(backend, 64U, 64U, color, EAGER_DEPTH,
                                    GL_COLOR_BUFFER_BIT, 0U, 0U));
    assert(minigl_rix_backend_submit(backend));
    return backend->current_buffer;
}

/* Records one triangle into `color` without submitting. */
static void record_draw_to(MiniGLRixBackend *backend, uint32_t color)
{
    MiniGLRixVertex a = vertex(10.0f, 10.0f, 0xff0000ffU);
    MiniGLRixVertex b = vertex(60.0f, 10.0f, 0x00ff00ffU);
    MiniGLRixVertex c = vertex(10.0f, 60.0f, 0x0000ffffU);

    assert(minigl_rix_backend_begin_draw(backend, 64U, 64U, color, EAGER_DEPTH));
    assert(minigl_rix_backend_add_triangle(backend, &a, &b, &c));
    assert(minigl_rix_backend_end_draw(backend, color, EAGER_DEPTH));
}

static unsigned ring_busy_count(const MiniGLRixBackend *backend)
{
    unsigned index, count = 0U;

    for (index = 0U; index < backend->command_buffer_count; ++index)
        if (backend->ring_state[index] != MINIGL_RIX_RING_FREE &&
            backend->ring_state[index] != MINIGL_RIX_RING_BUILDING)
            ++count;
    return count;
}

/* Lands, at every yield, the fences of the ring entries selected by
 * land_mask, and reports idle once idle_after_yields yields have happened. */
static void yield_land_masked(void *context)
{
    struct model *model = context;
    MiniGLRixBackend *backend = model->yield_backend;
    unsigned index;

    assert(backend != NULL);
    ++model->yield_calls;
    for (index = 0U; index < backend->command_buffer_count; ++index)
        if (((model->land_mask >> index) & 1U) != 0U &&
            backend->ring_state[index] == MINIGL_RIX_RING_RENDERING)
            land_fence(model, backend, index);
    if (model->idle_after_yields != 0U &&
        model->yield_calls >= model->idle_after_yields)
        set_engine_idle(model, 1);
}

/* A DDR list is handed to RasterIX by submit itself; a stalled FIFO keeps
 * later lists queued behind it and the feed order is the submission order. */
static void test_submit_feeds_ddr_lists_eagerly_in_order(void)
{
    static struct model model;
    MiniGLRixBackend backend;
    unsigned first, second, third;
    unsigned packets;

    init_eager(&backend, &model);
    packets = model.packet_count;
    first = submit_clear_to(&backend, TARGET_A);
    assert(backend.ring_state[first] == MINIGL_RIX_RING_RENDERING);
    assert(model.packet_count == packets + 1U);
    second = submit_clear_to(&backend, TARGET_B);
    assert(backend.ring_state[second] == MINIGL_RIX_RING_RENDERING);
    assert(model.packet_count == packets + 2U);
    assert(minigl_rix_backend_work_outstanding(&backend));
    assert(!minigl_rix_backend_feed_pending(&backend));

    /* No vacancy: the list is accepted into the ring and waits for the FIFO,
     * and the list behind it waits for that one. */
    model.fifo_vacancy = 0U;
    backend.driver.fifo_vacancy_estimate = 0U;
    third = submit_clear_to(&backend, TARGET_C);
    assert(backend.ring_state[third] == MINIGL_RIX_RING_FEEDING);
    assert(model.packet_count == packets + 2U);
    assert(minigl_rix_backend_feed_pending(&backend));
    model.fifo_vacancy = FIFO_CAPACITY;
    assert(minigl_rix_backend_try_feed(&backend, RIX_DRV_FEED_SOURCE_SVC) ==
           RIX_DRV_FEED_DONE);
    assert(backend.ring_state[third] == MINIGL_RIX_RING_RENDERING);
    assert(model.packet_count == packets + 3U);
    assert(!minigl_rix_backend_feed_pending(&backend));
}

/* Entries retire oldest first.  The older entry needs the next entry's fence
 * (or an idle engine); the newest one needs an idle engine. */
static void test_retirement_is_in_order_with_one_entry_lag(void)
{
    static struct model model;
    MiniGLRixBackend backend;
    unsigned older, newer;

    /* The older fence alone proves nothing while the engine is busy. */
    init_eager(&backend, &model);
    older = submit_clear_to(&backend, TARGET_A);
    newer = submit_clear_to(&backend, TARGET_B);
    assert(older != newer);
    assert(backend.ring_state[older] == MINIGL_RIX_RING_RENDERING &&
           backend.ring_state[newer] == MINIGL_RIX_RING_RENDERING);
    land_fence(&model, &backend, older);
    assert(!minigl_rix_backend_poll(&backend));
    assert(backend.ring_state[older] == MINIGL_RIX_RING_RENDERING &&
           backend.ring_state[newer] == MINIGL_RIX_RING_RENDERING);
    /* The newer fence lands: the older entry retires, the newer one stays. */
    land_fence(&model, &backend, newer);
    assert(!minigl_rix_backend_poll(&backend));
    assert(backend.ring_state[older] == MINIGL_RIX_RING_FREE);
    assert(!backend.pending[older] && backend.pending_fence[older] == 0U);
    assert(backend.ring_state[newer] == MINIGL_RIX_RING_RENDERING);
    assert(minigl_rix_backend_work_outstanding(&backend));
    /* The engine going idle retires the newest. */
    set_engine_idle(&model, 1);
    assert(minigl_rix_backend_poll(&backend));
    assert(backend.ring_state[newer] == MINIGL_RIX_RING_FREE);
    assert(!minigl_rix_backend_work_outstanding(&backend));

    /* A newer fence landing ahead of an older one retires nothing, idle or
     * not: the older entry has not been proven finished. */
    init_eager(&backend, &model);
    older = submit_clear_to(&backend, TARGET_A);
    newer = submit_clear_to(&backend, TARGET_B);
    land_fence(&model, &backend, newer);
    assert(!minigl_rix_backend_poll(&backend));
    set_engine_idle(&model, 1);
    assert(!minigl_rix_backend_poll(&backend));
    assert(backend.ring_state[older] == MINIGL_RIX_RING_RENDERING &&
           backend.ring_state[newer] == MINIGL_RIX_RING_RENDERING);
    land_fence(&model, &backend, older);
    assert(minigl_rix_backend_poll(&backend));
    assert(!minigl_rix_backend_work_outstanding(&backend));

    /* An idle engine retires the older entry whose fence landed even though
     * the newer fence has not. */
    init_eager(&backend, &model);
    older = submit_clear_to(&backend, TARGET_A);
    newer = submit_clear_to(&backend, TARGET_B);
    land_fence(&model, &backend, older);
    set_engine_idle(&model, 1);
    assert(!minigl_rix_backend_poll(&backend));
    assert(backend.ring_state[older] == MINIGL_RIX_RING_FREE);
    assert(backend.ring_state[newer] == MINIGL_RIX_RING_RENDERING);
}

/* Retiring an entry releases that entry's texture pins and nothing else's. */
static void test_retirement_releases_only_the_retired_entry_pins(void)
{
    static struct model model;
    static uint32_t image[16U * 16U];
    MiniGLRixBackend backend;
    const MiniGLRixTexture *first, *second;
    size_t first_slot, second_slot;
    unsigned older, newer;

    init_eager(&backend, &model);
    assert(minigl_rix_backend_upload_texture(&backend, 1U, 0U, image, 16U, 16U,
                                              ZZ9K_MGL_TEX_INTERNAL_RGB));
    assert(minigl_rix_backend_upload_texture(&backend, 2U, 0U, image, 16U, 16U,
                                              ZZ9K_MGL_TEX_INTERNAL_RGB));
    minigl_rix_backend_tex_params(&backend, 1U, GL_NEAREST, GL_NEAREST,
                                  GL_REPEAT, GL_REPEAT);
    minigl_rix_backend_tex_params(&backend, 2U, GL_NEAREST, GL_NEAREST,
                                  GL_REPEAT, GL_REPEAT);
    first = find_texture(&backend, 1U);
    second = find_texture(&backend, 2U);
    assert(first != NULL && second != NULL && first != second);
    first_slot = (size_t)(first - backend.textures);
    second_slot = (size_t)(second - backend.textures);

    assert(submit_texture(&backend, 1U));
    assert(minigl_rix_backend_submit(&backend));
    older = backend.current_buffer;
    assert(submit_texture(&backend, 2U));
    assert(minigl_rix_backend_submit(&backend));
    newer = backend.current_buffer;
    assert(older != newer);
    assert(backend.ring_state[older] == MINIGL_RIX_RING_RENDERING &&
           backend.ring_state[newer] == MINIGL_RIX_RING_RENDERING);
    assert(backend.pending_pins[older][first_slot] != 0U &&
           backend.pending_pins[older][second_slot] == 0U);
    assert(backend.pending_pins[newer][second_slot] != 0U &&
           backend.pending_pins[newer][first_slot] == 0U);
    assert(backend.textures[first_slot].pin_count == 1U);
    assert(backend.textures[second_slot].pin_count == 1U);
    /* A deleted texture is freed by the retirement of the last entry using
     * it, not before. */
    minigl_rix_backend_delete_texture(&backend, 1U);
    assert(backend.textures[first_slot].valid &&
           backend.textures[first_slot].deleted);

    land_fence(&model, &backend, older);
    assert(!minigl_rix_backend_poll(&backend));
    assert(backend.textures[first_slot].pin_count == 1U &&
           backend.textures[second_slot].pin_count == 1U);

    land_fence(&model, &backend, newer);
    assert(!minigl_rix_backend_poll(&backend));
    assert(backend.ring_state[older] == MINIGL_RIX_RING_FREE);
    assert(backend.textures[first_slot].pin_count == 0U);
    assert(!backend.textures[first_slot].valid);
    assert(backend.pending_pins[older][first_slot] == 0U);
    assert(backend.ring_state[newer] == MINIGL_RIX_RING_RENDERING);
    assert(backend.textures[second_slot].valid &&
           backend.textures[second_slot].pin_count == 1U);
    assert(backend.pending_pins[newer][second_slot] != 0U);

    set_engine_idle(&model, 1);
    assert(minigl_rix_backend_poll(&backend));
    assert(backend.textures[second_slot].pin_count == 0U);
    assert(backend.pending_pins[newer][second_slot] == 0U);
}

/* target_ready is per colour address: it follows only the entries (and the
 * recorded work) that draw into that address. */
static void test_target_ready_follows_its_own_entries(void)
{
    static struct model model;
    MiniGLRixBackend backend;
    unsigned e0, e1, e2, e3;

    init_eager(&backend, &model);
    e0 = submit_clear_to(&backend, TARGET_A);
    e1 = submit_clear_to(&backend, TARGET_B);
    e2 = submit_clear_to(&backend, TARGET_C);
    assert(!minigl_rix_backend_target_ready(&backend, TARGET_A));
    assert(!minigl_rix_backend_target_ready(&backend, TARGET_B));
    assert(!minigl_rix_backend_target_ready(&backend, TARGET_C));
    assert(minigl_rix_backend_target_ready(&backend, TARGET_UNUSED));

    /* The first two fences landed: the first entry retires behind the
     * second's fence, the second waits for the third. */
    land_fence(&model, &backend, e0);
    land_fence(&model, &backend, e1);
    assert(minigl_rix_backend_target_ready(&backend, TARGET_A));
    assert(backend.ring_state[e0] == MINIGL_RIX_RING_FREE);
    assert(!minigl_rix_backend_target_ready(&backend, TARGET_B));
    assert(!minigl_rix_backend_target_ready(&backend, TARGET_C));
    assert(backend.ring_state[e1] == MINIGL_RIX_RING_RENDERING &&
           backend.ring_state[e2] == MINIGL_RIX_RING_RENDERING);

    /* Work recorded for a target but not yet submitted keeps it unready,
     * and does not affect the others. */
    record_draw_to(&backend, TARGET_D);
    assert(backend.op_count != 0U && ring_busy_count(&backend) == 2U);
    assert(!minigl_rix_backend_target_ready(&backend, TARGET_D));
    assert(minigl_rix_backend_target_ready(&backend, TARGET_A));
    assert(minigl_rix_backend_target_ready(&backend, TARGET_UNUSED));
    assert(!minigl_rix_backend_target_ready(&backend, TARGET_B));

    land_fence(&model, &backend, e2);
    assert(minigl_rix_backend_target_ready(&backend, TARGET_B));
    assert(backend.ring_state[e1] == MINIGL_RIX_RING_FREE);
    assert(!minigl_rix_backend_target_ready(&backend, TARGET_C));
    assert(!minigl_rix_backend_target_ready(&backend, TARGET_D));

    set_engine_idle(&model, 1);
    assert(minigl_rix_backend_target_ready(&backend, TARGET_C));
    assert(backend.ring_state[e2] == MINIGL_RIX_RING_FREE);
    /* The recorded draw is still not handed over by a readiness query. */
    assert(!minigl_rix_backend_target_ready(&backend, TARGET_D));
    assert(backend.op_count != 0U);

    /* Once submitted it is an entry like any other. */
    set_engine_idle(&model, 0);
    assert(minigl_rix_backend_submit(&backend));
    e3 = backend.current_buffer;
    assert(backend.ring_state[e3] == MINIGL_RIX_RING_RENDERING);
    assert(!minigl_rix_backend_target_ready(&backend, TARGET_D));
    land_fence(&model, &backend, e3);
    assert(!minigl_rix_backend_target_ready(&backend, TARGET_D));
    set_engine_idle(&model, 1);
    assert(minigl_rix_backend_target_ready(&backend, TARGET_D));
    assert(!minigl_rix_backend_work_outstanding(&backend));
}

/* wait_target returns when its own target's entries retire, while a later
 * entry is still rendering; drain still waits for everything. */
static void test_wait_target_does_not_wait_for_later_targets(void)
{
    static struct model model;
    static uint32_t target[512] __attribute__((aligned(MINIGL_RIX_TEXTURE_PAGE_BYTES)));
    MiniGLRixBackend backend;
    unsigned e0, e1;
    unsigned yields;

    /* wait_target(A): both fences land at the first yield, the engine never
     * goes idle within the test's yields. */
    init_eager(&backend, &model);
    model.yield_backend = &backend;
    backend.platform.yield_wait = yield_land_masked;
    e0 = submit_clear_to(&backend, TARGET_A);
    e1 = submit_clear_to(&backend, TARGET_B);
    model.land_mask = (1U << e0) | (1U << e1);
    model.idle_after_yields = 6U;
    assert(minigl_rix_backend_wait_target(&backend, TARGET_A));
    assert(model.yield_calls != 0U && model.yield_calls < 6U);
    yields = model.yield_calls;
    assert(backend.ring_state[e0] == MINIGL_RIX_RING_FREE);
    assert(backend.ring_state[e1] == MINIGL_RIX_RING_RENDERING);
    assert(minigl_rix_backend_work_outstanding(&backend));
    assert(!minigl_rix_backend_target_ready(&backend, TARGET_B));
    /* A target with no work is ready without waiting. */
    assert(minigl_rix_backend_wait_target(&backend, TARGET_UNUSED));
    assert(model.yield_calls == yields);
    /* The later target waits for the idle engine. */
    assert(minigl_rix_backend_wait_target(&backend, TARGET_B));
    assert(model.yield_calls >= 6U);
    assert(backend.ring_state[e1] == MINIGL_RIX_RING_FREE);
    assert(!minigl_rix_backend_work_outstanding(&backend));

    /* drain waits for the later entry too. */
    init_eager(&backend, &model);
    model.yield_backend = &backend;
    backend.platform.yield_wait = yield_land_masked;
    e0 = submit_clear_to(&backend, TARGET_A);
    e1 = submit_clear_to(&backend, TARGET_B);
    model.land_mask = (1U << e0) | (1U << e1);
    model.idle_after_yields = 6U;
    assert(minigl_rix_backend_drain(&backend));
    assert(model.yield_calls >= 6U);
    assert(backend.ring_state[e0] == MINIGL_RIX_RING_FREE &&
           backend.ring_state[e1] == MINIGL_RIX_RING_FREE);

    /* Recorded, unsubmitted work for the awaited target is submitted first. */
    init_eager(&backend, &model);
    model.yield_backend = &backend;
    backend.platform.yield_wait = yield_land_masked;
    e0 = submit_clear_to(&backend, TARGET_A);
    record_draw_to(&backend, TARGET_B);
    assert(backend.op_count != 0U && ring_busy_count(&backend) == 1U);
    model.land_mask = 0xffU;
    model.idle_after_yields = 6U;
    assert(minigl_rix_backend_wait_target(&backend, TARGET_B));
    assert(backend.op_count == 0U);
    assert(ring_busy_count(&backend) <= 1U);
    assert(!minigl_rix_backend_work_outstanding(&backend) ||
           model.yield_calls >= 6U);

    /* prepare_target for a reused target waits for that target only. */
    init_eager(&backend, &model);
    model.yield_backend = &backend;
    backend.platform.yield_wait = yield_land_masked;
    e0 = submit_clear_to(&backend, (uint32_t)(uintptr_t)target);
    e1 = submit_clear_to(&backend, TARGET_B);
    model.land_mask = (1U << e0) | (1U << e1);
    model.idle_after_yields = 6U;
    assert(minigl_rix_backend_prepare_target(&backend, target, 4U));
    assert(model.yield_calls != 0U && model.yield_calls < 6U);
    assert(backend.ring_state[e0] == MINIGL_RIX_RING_FREE);
    assert(backend.ring_state[e1] == MINIGL_RIX_RING_RENDERING);
}

/* end_draw hands the recorded ops to RasterIX at once when the ring is
 * empty, and keeps recording when work is outstanding. */
static void test_end_draw_idle_kick(void)
{
    static struct model model;
    MiniGLRixBackend backend;
    unsigned packets;

    /* Empty ring: the first draw becomes an entry. */
    init_eager(&backend, &model);
    packets = model.packet_count;
    assert(ring_busy_count(&backend) == 0U);
    record_draw_to(&backend, TARGET_A);
    assert(backend.op_count == 0U);
    assert(ring_busy_count(&backend) == 1U);
    assert(backend.ring_state[backend.current_buffer] ==
           MINIGL_RIX_RING_RENDERING);
    assert(model.packet_count == packets + 1U);
    assert(backend.frame_active);

    /* Work outstanding: the next draw stays recorded. */
    record_draw_to(&backend, TARGET_A);
    assert(backend.op_count == 1U);
    assert(ring_busy_count(&backend) == 1U);
    assert(model.packet_count == packets + 1U);
    record_draw_to(&backend, TARGET_A);
    assert(backend.op_count != 0U && ring_busy_count(&backend) == 1U);
    assert(model.packet_count == packets + 1U);

    /* The outstanding entry finished (fence landed, engine idle): end_draw
     * observes that, retires it and hands over what was recorded. */
    land_fence(&model, &backend, backend.current_buffer);
    set_engine_idle(&model, 1);
    record_draw_to(&backend, TARGET_A);
    assert(backend.op_count == 0U);
    assert(ring_busy_count(&backend) == 1U);
    assert(model.packet_count == packets + 2U);

    /* Inline packets are queued by the kick, not fed. */
    init_async8(&backend, &model, 0);
    assert(ring_busy_count(&backend) == 0U);
    record_draw_to(&backend, TARGET_A);
    assert(backend.op_count == 0U);
    assert(ring_busy_count(&backend) == 1U);
    assert(backend.ring_state[backend.current_buffer] == MINIGL_RIX_RING_QUEUED);
    record_draw_to(&backend, TARGET_A);
    assert(backend.op_count == 1U && ring_busy_count(&backend) == 1U);

    /* A synchronous backend keeps recording until submit or drain. */
    init_backend(&backend, &model, TEXTURE_SLOTS);
    {
        ZZ9KMiniGLPacketSetState state = state16();

        minigl_rix_backend_set_state(&backend, &state);
    }
    packets = model.packet_count;
    record_draw_to(&backend, TARGET_A);
    assert(backend.op_count == 1U);
    assert(model.packet_count == packets);
    assert(minigl_rix_backend_drain(&backend));
    assert(model.packet_count > packets);
}

/* The idle kick submits what was recorded but leaves the frame open.  A draw
 * or clear for another colour target arriving next must start a new frame
 * on that target, not be recorded against the previous one. */
static void test_target_change_after_idle_kick_starts_a_new_frame(void)
{
    static struct model model;
    MiniGLRixBackend backend;
    unsigned kicked, next;

    init_eager(&backend, &model);
    record_draw_to(&backend, TARGET_A);
    assert(backend.op_count == 0U && ring_busy_count(&backend) == 1U);
    kicked = backend.current_buffer;
    assert(backend.pending_color_address[kicked] == TARGET_A);

    /* begin_draw for the other target must open a frame on it. */
    assert(minigl_rix_backend_begin_draw(&backend, 64U, 64U, TARGET_B,
                                         EAGER_DEPTH));
    assert(backend.color_address == TARGET_B);
    minigl_rix_backend_abort_draw(&backend);
    record_draw_to(&backend, TARGET_B);
    assert(backend.color_address == TARGET_B);
    assert(backend.op_count == 1U);
    assert(minigl_rix_backend_submit(&backend));
    next = backend.current_buffer;
    assert(next != kicked);
    assert(backend.pending_color_address[next] == TARGET_B);
    assert(backend.pending_color_address[kicked] == TARGET_A);
    assert(!minigl_rix_backend_target_ready(&backend, TARGET_B));

    /* The same through clear. */
    init_eager(&backend, &model);
    record_draw_to(&backend, TARGET_A);
    assert(backend.op_count == 0U && ring_busy_count(&backend) == 1U);
    assert(minigl_rix_backend_clear(&backend, 64U, 64U, TARGET_B, EAGER_DEPTH,
                                    GL_COLOR_BUFFER_BIT, 0U, 0U));
    assert(backend.color_address == TARGET_B);
    assert(minigl_rix_backend_submit(&backend));
    assert(backend.pending_color_address[backend.current_buffer] == TARGET_B);
}

/* The 32-bit submission and feed sequences wrap (skipping zero) while
 * entries are outstanding: retirement keeps the submission order. */
static void test_retirement_order_survives_sequence_wrap(void)
{
    static struct model model;
    MiniGLRixBackend backend;
    unsigned entry[4];
    unsigned index;

    init_eager(&backend, &model);
    assert(ring_busy_count(&backend) == 0U);
    backend.next_submission_sequence = UINT32_MAX - 2U;
    backend.next_feed_sequence = UINT32_MAX - 1U;
    entry[0] = submit_clear_to(&backend, TARGET_A);
    entry[1] = submit_clear_to(&backend, TARGET_B);
    entry[2] = submit_clear_to(&backend, TARGET_C);
    entry[3] = submit_clear_to(&backend, TARGET_D);
    assert(backend.submission_sequence[entry[0]] == UINT32_MAX - 1U);
    assert(backend.submission_sequence[entry[1]] == UINT32_MAX);
    assert(backend.submission_sequence[entry[2]] == 1U);
    assert(backend.submission_sequence[entry[3]] == 2U);
    assert(backend.next_feed_sequence == 3U);
    for (index = 0U; index < 4U; ++index)
        assert(backend.ring_state[entry[index]] == MINIGL_RIX_RING_RENDERING);

    /* Landing the oldest alone retires nothing; every further landing
     * retires the entry before it, in submission order, across the wrap. */
    land_fence(&model, &backend, entry[0]);
    assert(!minigl_rix_backend_poll(&backend));
    assert(ring_busy_count(&backend) == 4U);
    land_fence(&model, &backend, entry[1]);
    assert(!minigl_rix_backend_poll(&backend));
    assert(backend.ring_state[entry[0]] == MINIGL_RIX_RING_FREE);
    assert(backend.ring_state[entry[1]] == MINIGL_RIX_RING_RENDERING);
    land_fence(&model, &backend, entry[2]);
    assert(!minigl_rix_backend_poll(&backend));
    assert(backend.ring_state[entry[1]] == MINIGL_RIX_RING_FREE);
    assert(backend.ring_state[entry[2]] == MINIGL_RIX_RING_RENDERING);
    land_fence(&model, &backend, entry[3]);
    assert(!minigl_rix_backend_poll(&backend));
    assert(backend.ring_state[entry[2]] == MINIGL_RIX_RING_FREE);
    assert(backend.ring_state[entry[3]] == MINIGL_RIX_RING_RENDERING);
    set_engine_idle(&model, 1);
    assert(minigl_rix_backend_poll(&backend));
    assert(ring_busy_count(&backend) == 0U);

    /* The ring keeps working after the wrap, reusing the freed entries. */
    entry[0] = submit_clear_to(&backend, TARGET_A);
    assert(backend.submission_sequence[entry[0]] == 3U);
    assert(backend.ring_state[entry[0]] == MINIGL_RIX_RING_RENDERING);
}

static void test_stencil_attachment_stream_and_fences(void)
{
    static struct model model;
    static MiniGLRixBackend backend;
    MiniGLRixPlatform io;
    ZZ9KMiniGLPacketSetState state = state16();
    MiniGLRixVertex a = vertex(1.0f, 1.0f, 0xff0000ffU);
    MiniGLRixVertex b = vertex(60.0f, 1.0f, 0x00ff00ffU);
    MiniGLRixVertex c = vertex(1.0f, 60.0f, 0x0000ffffU);
    uint32_t legacy[128];
    const uint32_t *words;
    uint32_t written, index, word;
    unsigned passes = 0U;

    init_backend(&backend, &model, MINIGL_RIX_TEXTURE_PAGES);
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_clear(&backend, 64U, 64U, TARGET_A, EAGER_DEPTH,
                                   GL_COLOR_BUFFER_BIT, 0U, 0U));
    assert(minigl_rix_backend_submit(&backend));
    written = backend.submitted_command_words[0];
    assert(written != 0U && written <= sizeof(legacy) / sizeof(legacy[0]));
    memcpy(legacy, model.command[0], written * sizeof(legacy[0]));
    assert(minigl_rix_backend_drain(&backend));
    backend.stencil_target_address = TEST_STENCIL_ADDRESS;
    assert(!minigl_rix_backend_begin_draw(&backend, 64U, 64U, TARGET_A, EAGER_DEPTH));
    assert(!minigl_rix_backend_clear(&backend, 64U, 64U, TARGET_A, EAGER_DEPTH,
                                    GL_STENCIL_BUFFER_BIT, 0U, 0U));

    model.csr[RIX_DRV_CSR_STENCIL_CAP / 4U] = RIX_DRV_STENCIL_CAP_VALUE;
    io = platform(&model);
    minigl_rix_backend_init(&backend, &io);
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_clear(&backend, 64U, 64U, TARGET_A, EAGER_DEPTH,
                                   GL_COLOR_BUFFER_BIT, 0U, 0U));
    assert(minigl_rix_backend_submit(&backend));
    assert(backend.submitted_command_words[0] == written);
    assert(memcmp(legacy, model.command[0], written * sizeof(legacy[0])) == 0);
    assert(minigl_rix_backend_drain(&backend));

    io.async_feed = 1U;
    io.submit_mode = RIX_DRV_SUBMIT_MEMFETCH;
    minigl_rix_backend_init(&backend, &io);
    model.complete_packets = 0U;
    set_engine_idle(&model, 0);
    state.enabled_flags = ZZ9K_MGL_STATE_STENCIL_TEST | ZZ9K_MGL_STATE_SCISSOR_TEST;
    state.scissor_x = 2;
    state.scissor_y = 3;
    state.scissor_w = 9U;
    state.scissor_h = 11U;
    state.stencil = (ZZ9KMiniGLStencilState){
        .func = RIX_FUNC_LESS, .fail = RIX_STENCIL_REPLACE,
        .zfail = RIX_STENCIL_DECR, .zpass = RIX_STENCIL_INVERT,
        .read_mask = 5U, .ref = 9U, .clear = 6U, .write_mask = 10U
    };
    state.color_mask = 1U;
    minigl_rix_backend_set_state(&backend, &state);
    assert(!minigl_rix_backend_begin_draw(&backend, 64U, 64U, TARGET_A, EAGER_DEPTH));
    backend.stencil_target_address = TEST_STENCIL_ADDRESS + 256U;
    assert(!minigl_rix_backend_clear(&backend, 64U, 64U, TARGET_A, EAGER_DEPTH,
                                    GL_STENCIL_BUFFER_BIT, 0U, 0U));
    backend.stencil_target_address = 0xfffff800U;
    assert(!minigl_rix_backend_clear(&backend, 64U, 64U, TARGET_A, EAGER_DEPTH,
                                    GL_STENCIL_BUFFER_BIT, 0U, 0U));
    backend.stencil_target_address = TEST_STENCIL_ADDRESS;
    assert(!minigl_rix_backend_clear(&backend, 2047U, 2047U, TARGET_A, EAGER_DEPTH,
                                    GL_STENCIL_BUFFER_BIT, 0U, 0U));
    assert(!minigl_rix_backend_clear(&backend, 64U, 64U, TARGET_A, EAGER_DEPTH,
                                    GL_STENCIL_BUFFER_BIT | GL_COLOR_BUFFER_BIT, 0U, 0U));
    assert(backend.op_count == 0U);
    assert(minigl_rix_backend_clear(&backend, 64U, 64U, TARGET_A, EAGER_DEPTH,
                                   GL_STENCIL_BUFFER_BIT, 0U, 0U));
    state.color_mask = 0xfU;
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_begin_draw(&backend, 64U, 64U, TARGET_A, EAGER_DEPTH));
    assert(minigl_rix_backend_add_triangle(&backend, &a, &b, &c));
    assert(minigl_rix_backend_end_draw(&backend, TARGET_A, EAGER_DEPTH));
    assert(minigl_rix_backend_submit(&backend));
    index = backend.current_buffer;
    words = (const uint32_t *)(const void *)model.command[index];
    assert(words[6] == (RIX_OP_RENDER_CONFIG | RIX_REG_STENCIL_BUFFER_ADDR));
    assert(words[7] == TEST_STENCIL_ADDRESS);
    assert(words[8] == (RIX_OP_RENDER_CONFIG | RIX_REG_FEATURE_ENABLE));
    assert(words[9] == RIX_FEATURE_SCISSOR);
    assert(words[10] == (RIX_OP_RENDER_CONFIG | RIX_REG_SCISSOR_START));
    assert(words[11] == (3U << 16 | 2U));
    assert(words[12] == (RIX_OP_RENDER_CONFIG | RIX_REG_SCISSOR_END));
    assert(words[13] == (14U << 16 | 11U));
    assert(words[14] == (RIX_OP_RENDER_CONFIG | RIX_REG_STENCIL));
    assert(words[15] == 0x0a657caaU);
    assert(words[16] == (RIX_OP_FRAMEBUFFER | RIX_FRAMEBUFFER_MEMSET |
                         RIX_FRAMEBUFFER_STENCIL | (64U * 64U << 8U)));
    assert(words[17] == (RIX_OP_RENDER_CONFIG | RIX_REG_FEATURE_ENABLE));
    assert(words[18] == (RIX_FEATURE_TMU0 | RIX_FEATURE_STENCIL));
    assert(words[21] == (RIX_OP_RENDER_CONFIG | RIX_REG_STENCIL));
    assert(words[22] == 0x0a657caaU);
    for (word = 23U; word < backend.submitted_command_words[index]; ++word)
        if ((words[word] & 0xf0000000U) == RIX_OP_TRIANGLE_STREAM &&
            (words[word] & 0x3ffU) == RIX_TRIANGLE_WORDS * sizeof(uint32_t)) {
            ++passes;
            word += RIX_TRIANGLE_WORDS;
        }
    assert(passes == 1U);

    assert(!minigl_rix_backend_target_ready(&backend, TEST_STENCIL_ADDRESS));
    minigl_rix_backend_quarantine_outstanding(&backend);
    assert(model.quarantined_mask == 0xfU);
    model.quarantined_mask = 0U;
    land_fence(&model, &backend, index);
    set_engine_idle(&model, 1);
    assert(minigl_rix_backend_wait_target(&backend, TEST_STENCIL_ADDRESS));
    minigl_rix_backend_quarantine_outstanding(&backend);
    assert(model.quarantined_mask == 0U);
}

/* Mirrored repeat and clamp to border need the TEXTURE capability (CSR 0x58
 * WRAP).  Without it the backend refuses them whatever the texture is;
 * with it the texture register carries the mirror and border bits, and a
 * border draw is accepted only where the border tap (raw texel 0: opaque
 * black from RGB565, transparent black from RGBA4444) gives the colour the
 * CPU renderer gives. */
#define WRAP_MIRRORED 0x8370U
#define WRAP_BORDER 0x812dU
#define WRAP_CLAMP 0x2900U
#define WRAP_EDGE 0x812fU
#define WRAP_CLAMP_S (1U << 8)
#define WRAP_CLAMP_T (1U << 9)
#define WRAP_MIRROR_S (1U << 16)
#define WRAP_MIRROR_T (1U << 17)
#define WRAP_BORDER_S (1U << 18)
#define WRAP_BORDER_T (1U << 19)
#define WRAP_FORMAT_565 ((uint32_t)RIX_TEXTURE_RGB565 << 12)

static unsigned texture_register_words(const struct model *model, uint32_t *words,
                                       unsigned limit)
{
    unsigned buffer, count = 0U;
    size_t word;

    for (buffer = 0U; buffer < MINIGL_RIX_COMMAND_BUFFERS; ++buffer) {
        const uint32_t *command = (const uint32_t *)model->command[buffer];

        for (word = 0U; word + 1U < COMMAND_WORDS; ++word)
            if (command[word] == (RIX_OP_RENDER_CONFIG | RIX_REG_TMU0_TEXTURE) && count < limit)
                words[count++] = command[word + 1U];
    }
    return count;
}

struct wrap_backend_case {
    const char *name;
    uint32_t cap;
    uint16_t format;      /* upload format word: INTERNAL_RGB and class */
    uint32_t texel;
    uint16_t width, height;
    uint16_t wrap_s, wrap_t;
    uint16_t env;
    uint32_t flags;       /* enabled flags beside TEXTURE_2D_0 */
    int sampler13;        /* the rasterizer flagged an LOD or cube sampler */
    int accepted;
    uint32_t word;        /* texture register word when accepted */
};

static void run_wrap_backend_case(const struct wrap_backend_case *test)
{
    static struct model model;
    MiniGLRixBackend backend;
    MiniGLRixPlatform io;
    ZZ9KMiniGLPacketSetState state = state16();
    MiniGLRixVertex a = vertex(10.0f, 10.0f, 0xffffffffU);
    MiniGLRixVertex b = vertex(60.0f, 10.0f, 0xffffffffU);
    MiniGLRixVertex c = vertex(10.0f, 60.0f, 0xffffffffU);
    static uint32_t texels[16U * 16U];
    uint32_t words[4];
    unsigned count, i;
    int drawn;

    init_backend(&backend, &model, TEXTURE_SLOTS);
    model.csr[RIX_DRV_CSR_TEXTURE_CAP / 4U] = test->cap;
    io = platform(&model);
    minigl_rix_backend_init(&backend, &io);
    assert(minigl_rix_backend_available(&backend));
    assert(minigl_rix_backend_wrap_capable(&backend) == ((test->cap & 1U) != 0U));
    for (i = 0U; i < (unsigned)test->width * test->height; ++i)
        texels[i] = test->texel;
    assert(minigl_rix_backend_upload_texture(&backend, 3U, 0U, texels, test->width,
                                              test->height, test->format));
    minigl_rix_backend_tex_params(&backend, 3U, GL_NEAREST, GL_NEAREST,
                                  test->wrap_s, test->wrap_t);
    if (test->sampler13)
        minigl_rix_backend_tex_gl13(&backend, 3U, 1,
                                    (uint8_t)((test->format >> MINIGL_RIX_TEXTURE_CLASS_SHIFT) & 7U));
    minigl_rix_backend_bind_texture(&backend, 0U, 3U);
    state.enabled_flags = ZZ9K_MGL_STATE_TEXTURE_2D_0 | test->flags;
    state.tex_env_mode[0] = test->env;
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_eval_fallback(&backend) ==
           (test->accepted ? ZZ9K_MGL_FALLBACK_NONE : ZZ9K_MGL_FALLBACK_GL13_TEXTURE));
    drawn = minigl_rix_backend_begin_draw(&backend, 64U, 64U, 0x03000000U, 0x03100000U) &&
            minigl_rix_backend_add_triangle(&backend, &a, &b, &c) &&
            minigl_rix_backend_end_draw(&backend, 0x03000000U, 0x03100000U);
    if (!drawn) {
        minigl_rix_backend_abort_draw(&backend);
        assert(!test->accepted);
        assert(minigl_rix_backend_drain(&backend));
        assert(texture_register_words(&model, words, 4U) == 0U);
        return;
    }
    assert(test->accepted);
    assert(minigl_rix_backend_drain(&backend));
    count = texture_register_words(&model, words, 4U);
    assert(count == 1U);
    if (words[0] != test->word)
        fprintf(stderr, "%s: texture word %08x, expected %08x\n", test->name,
                (unsigned)words[0], (unsigned)test->word);
    assert(words[0] == test->word);
}

static void test_texture_wrap_capability_and_border_exactness(void)
{
    const uint32_t wrap = RIX_DRV_TEXTURE_CAP_WRAP;
    const uint16_t rgb = ZZ9K_MGL_TEX_INTERNAL_RGB |
                         (uint16_t)(ZZ9K_MGL_TEXCLASS_RGB << MINIGL_RIX_TEXTURE_CLASS_SHIFT);
    const uint16_t luminance = (uint16_t)(ZZ9K_MGL_TEXCLASS_LUMINANCE << MINIGL_RIX_TEXTURE_CLASS_SHIFT);
    const uint16_t alpha = (uint16_t)(ZZ9K_MGL_TEXCLASS_ALPHA << MINIGL_RIX_TEXTURE_CLASS_SHIFT);
    const uint32_t translucent = 0x336699aaU;
    const uint32_t opaque = 0x336699ffU;
    const uint32_t blend = ZZ9K_MGL_STATE_BLEND;
    const uint32_t clamp_both = WRAP_CLAMP_S | WRAP_CLAMP_T;
    const uint32_t size = 2U | (2U << 4);
    const struct wrap_backend_case cases[] = {
        /* Without the capability every extended wrap stays on the CPU. */
        { "mirror without capability", 0U, 0, translucent, 4, 4, WRAP_MIRRORED, GL_REPEAT,
          GL_REPLACE, 0U, 0, 0, 0U },
        { "border without capability", 0U, 0, translucent, 4, 4, WRAP_BORDER, WRAP_BORDER,
          GL_REPLACE, 0U, 0, 0, 0U },
        { "mixed without capability", 0U, 0, translucent, 4, 4, WRAP_MIRRORED, WRAP_BORDER,
          GL_REPLACE, 0U, 0, 0, 0U },
        /* Legacy wraps are unchanged either way, and set no new bits. */
        { "repeat", 0U, 0, translucent, 4, 4, GL_REPEAT, GL_REPEAT, GL_REPLACE, 0U, 0, 1, size },
        { "clamp", wrap, 0, translucent, 4, 4, WRAP_CLAMP, WRAP_EDGE, GL_REPLACE, 0U, 0, 1,
          size | clamp_both },
        /* With it: the contract's bits, exactly. */
        { "mirror S", wrap, 0, translucent, 4, 4, WRAP_MIRRORED, GL_REPEAT, GL_REPLACE, 0U, 0, 1,
          size | WRAP_MIRROR_S },
        { "mirror T", wrap, 0, translucent, 4, 4, GL_REPEAT, WRAP_MIRRORED, GL_REPLACE, 0U, 0, 1,
          size | WRAP_MIRROR_T },
        { "mirror both", wrap, 0, translucent, 4, 4, WRAP_MIRRORED, WRAP_MIRRORED, GL_REPLACE, 0U,
          0, 1, size | WRAP_MIRROR_S | WRAP_MIRROR_T },
        { "border S", wrap, 0, translucent, 4, 4, WRAP_BORDER, GL_REPEAT, GL_REPLACE, 0U, 0, 1,
          size | WRAP_CLAMP_S | WRAP_BORDER_S },
        { "border both", wrap, 0, translucent, 4, 4, WRAP_BORDER, WRAP_BORDER, GL_REPLACE, 0U,
          0, 1, size | clamp_both | WRAP_BORDER_S | WRAP_BORDER_T },
        { "mirror S border T", wrap, 0, translucent, 4, 4, WRAP_MIRRORED, WRAP_BORDER,
          GL_REPLACE, 0U, 0, 1, size | WRAP_MIRROR_S | WRAP_CLAMP_T | WRAP_BORDER_T },
        { "border S mirror T", wrap, 0, translucent, 4, 4, WRAP_BORDER, WRAP_MIRRORED,
          GL_REPLACE, 0U, 0, 1, size | WRAP_CLAMP_S | WRAP_BORDER_S | WRAP_MIRROR_T },
        { "border with clamp T", wrap, 0, translucent, 4, 4, WRAP_BORDER, WRAP_CLAMP,
          GL_REPLACE, 0U, 0, 1, size | clamp_both | WRAP_BORDER_S },
        /* RGBA4444 storage: border (0,0,0,0) is the CPU's sample in every
         * classic environment, with or without blending. */
        { "4444 modulate blend", wrap, 0, translucent, 4, 4, WRAP_BORDER, WRAP_BORDER,
          GL_MODULATE, blend, 0, 1, size | clamp_both | WRAP_BORDER_S | WRAP_BORDER_T },
        { "4444 decal", wrap, 0, translucent, 4, 4, WRAP_BORDER, WRAP_BORDER, GL_DECAL, 0U, 0, 1,
          size | clamp_both | WRAP_BORDER_S | WRAP_BORDER_T },
        { "alpha class 4444 modulate blend", wrap, alpha, translucent, 4, 4, WRAP_BORDER,
          WRAP_BORDER, GL_MODULATE, blend, 0, 1,
          size | clamp_both | WRAP_BORDER_S | WRAP_BORDER_T },
        /* RGB565 storage reads (0,0,0,1): fine until alpha is observed.
         * GL_REPLACE of an RGB or LUMINANCE texture is the exception: the CPU
         * keeps the fragment alpha and the environment takes it from the
         * primary colour, so the border texel's alpha shows nowhere. */
        { "rgb replace blend", wrap, rgb, opaque, 4, 4, WRAP_BORDER, WRAP_BORDER, GL_REPLACE,
          blend, 0, 1, size | clamp_both | WRAP_BORDER_S | WRAP_BORDER_T | WRAP_FORMAT_565 },
        { "rgb replace alpha test", wrap, rgb, opaque, 4, 4, WRAP_BORDER, WRAP_BORDER,
          GL_REPLACE, ZZ9K_MGL_STATE_ALPHA_TEST, 0, 1,
          size | clamp_both | WRAP_BORDER_S | WRAP_BORDER_T | WRAP_FORMAT_565 },
        { "rgb replace", wrap, rgb, opaque, 4, 4, WRAP_BORDER, WRAP_BORDER, GL_REPLACE, 0U, 0, 1,
          size | clamp_both | WRAP_BORDER_S | WRAP_BORDER_T | WRAP_FORMAT_565 },
        { "rgb modulate", wrap, rgb, opaque, 4, 4, WRAP_BORDER, WRAP_BORDER, GL_MODULATE, 0U, 0,
          1, size | clamp_both | WRAP_BORDER_S | WRAP_BORDER_T | WRAP_FORMAT_565 },
        { "rgb modulate blend", wrap, rgb, opaque, 4, 4, WRAP_BORDER, WRAP_BORDER, GL_MODULATE,
          blend, 0, 0, 0U },
        { "rgb modulate alpha test", wrap, rgb, opaque, 4, 4, WRAP_BORDER, WRAP_BORDER,
          GL_MODULATE, ZZ9K_MGL_STATE_ALPHA_TEST, 0, 0, 0U },
        { "rgb decal", wrap, rgb, opaque, 4, 4, WRAP_BORDER, WRAP_BORDER, GL_DECAL, 0U, 0, 0, 0U },
        { "luminance replace blend", wrap, luminance, opaque, 4, 4, WRAP_BORDER, WRAP_BORDER,
          GL_REPLACE, blend, 0, 1,
          size | clamp_both | WRAP_BORDER_S | WRAP_BORDER_T | WRAP_FORMAT_565 },
        { "luminance modulate", wrap, luminance, opaque, 4, 4, WRAP_BORDER, WRAP_BORDER,
          GL_MODULATE, 0U, 0, 1,
          size | clamp_both | WRAP_BORDER_S | WRAP_BORDER_T | WRAP_FORMAT_565 },
        { "opaque rgba modulate blend", wrap, 0, opaque, 4, 4, WRAP_BORDER, WRAP_BORDER,
          GL_MODULATE, blend, 0, 0, 0U },
        { "opaque alpha class replace blend", wrap, alpha, opaque, 4, 4, WRAP_BORDER,
          WRAP_BORDER, GL_REPLACE, blend, 0, 0, 0U },
        /* Mirror reads no border: opaque storage is no obstacle. */
        { "rgb mirror modulate blend", wrap, rgb, opaque, 4, 4, WRAP_MIRRORED, WRAP_MIRRORED,
          GL_MODULATE, blend, 0, 1,
          size | WRAP_MIRROR_S | WRAP_MIRROR_T | WRAP_FORMAT_565 },
        /* A resampled base image and an LOD or cube sampler stay on the CPU. */
        { "resampled mirror", wrap, 0, translucent, 3, 5, WRAP_MIRRORED, GL_REPEAT, GL_REPLACE,
          0U, 0, 0, 0U },
        { "resampled border", wrap, 0, translucent, 3, 5, GL_REPEAT, WRAP_BORDER, GL_REPLACE,
          0U, 0, 0, 0U },
        { "resampled repeat", wrap, 0, translucent, 3, 5, GL_REPEAT, GL_REPEAT, GL_REPLACE,
          0U, 0, 1, 2U | (3U << 4) },
        { "lod sampler with mirror", wrap, 0, translucent, 4, 4, WRAP_MIRRORED, GL_REPEAT,
          GL_REPLACE, 0U, 1, 0, 0U },
        { "lod sampler with repeat", wrap, 0, translucent, 4, 4, GL_REPEAT, GL_REPEAT,
          GL_REPLACE, 0U, 1, 0, 0U },
    };
    size_t index;

    for (index = 0U; index < sizeof(cases) / sizeof(cases[0]); ++index) {
        run_wrap_backend_case(&cases[index]);
    }
}

/* ---- TMU0 LOD register: render-config register 19, CSR TEXTURE bit 1 ----
 *
 * With the capability every TMU0 texture state is followed by register 19:
 * enable clear for a default sampler, otherwise absolute levels and the bias.
 * Without it register 19 is never written and a texture with LOD controls
 * stays on the CPU.  The rasterizer states what the CPU renderer would sample
 * (MiniGLRixTextureLod); the backend turns it into the register. */
struct lod_stream {
    unsigned texture_states;
    unsigned lod_writes;
    unsigned lod_follows_texture;
    uint32_t lod_word[8];
};

/* Steps the command buffers by operation, as the hardware parser does, so
 * descriptor data is never read as a command.  Every word that is not part
 * of a register 19 write is handed to `keep` when it is not NULL, without
 * the zero words after a buffer's last command. */
static void scan_lod_stream(const struct model *model, struct lod_stream *scan,
                            uint32_t *keep, size_t *kept)
{
    unsigned buffer;
    size_t word, count = 0U, buffer_start;

    memset(scan, 0, sizeof(*scan));
    for (buffer = 0U; buffer < MINIGL_RIX_COMMAND_BUFFERS; ++buffer) {
        const uint32_t *command = (const uint32_t *)model->command[buffer];

        buffer_start = count;
        for (word = 0U; word < COMMAND_WORDS;) {
            uint32_t op = command[word] & 0xf0000000U;
            size_t step = op == RIX_OP_RENDER_CONFIG ? 2U :
                          op == RIX_OP_TRIANGLE_STREAM ? 1U + (command[word] & 0x3ffU) / 4U :
                          op == RIX_OP_FOG_LUT_STREAM ? 65U :
                          op == RIX_OP_TEXTURE_STREAM ? 1U + (command[word] & 0x7ffffU) : 1U;

            if (command[word] == (RIX_OP_RENDER_CONFIG | RIX_REG_TMU0_TEXTURE)) {
                ++scan->texture_states;
                if (word + 2U < COMMAND_WORDS &&
                    command[word + 2U] == (RIX_OP_RENDER_CONFIG | RIX_REG_TMU0_TEXTURE_LOD))
                    ++scan->lod_follows_texture;
            }
            if (command[word] == (RIX_OP_RENDER_CONFIG | RIX_REG_TMU0_TEXTURE_LOD)) {
                if (scan->lod_writes < sizeof(scan->lod_word) / sizeof(scan->lod_word[0]))
                    scan->lod_word[scan->lod_writes] = command[word + 1U];
                ++scan->lod_writes;
            } else if (keep != NULL) {
                size_t i;

                for (i = 0U; i < step && word + i < COMMAND_WORDS; ++i)
                    keep[count++] = command[word + i];
            }
            word += step;
        }
        while (keep != NULL && count > buffer_start && keep[count - 1U] == 0U)
            --count;
    }
    if (kept != NULL)
        *kept = count;
}

#define LOD_CAP RIX_DRV_TEXTURE_CAP_LOD
#define TRI_CAP (RIX_DRV_TEXTURE_CAP_LOD | RIX_DRV_TEXTURE_CAP_TRILINEAR)
#define LOD_FLAT GL_NEAREST, GL_NEAREST
#define LOD_MIP GL_NEAREST_MIPMAP_NEAREST, GL_NEAREST
#define LOD_TRI_LINEAR GL_LINEAR_MIPMAP_LINEAR, GL_LINEAR
#define LOD_TRI_NEAREST GL_NEAREST_MIPMAP_LINEAR, GL_NEAREST
#define LOD_ALL_LEVELS 0x7eU
/* min LOD, max LOD, base level, last level, complete, controlled */
#define LOD_DEFAULT { -1000.0f, 1000.0f, 0U, 6U, 1U, 0U, 1U }

struct lod_backend_case {
    const char *name;
    uint32_t cap;
    uint16_t min_filter, mag_filter;
    unsigned levels;          /* levels above 0 that are uploaded, one bit each */
    MiniGLRixTextureLod lod;
    float bias;
    uint32_t gl13_flags;
    int sampler13;            /* anisotropy or cube map */
    int odd_level;            /* level defined at a size that is stored resampled */
    int opaque_base;          /* level 0 opaque, the others translucent */
    uint32_t reason;          /* minigl_rix_backend_eval_fallback */
    uint32_t word;            /* register 19 of an accepted draw */
};

static void lod_upload_chain(MiniGLRixBackend *backend, uint32_t id, unsigned levels,
                             int odd_level, int opaque_base)
{
    static uint32_t texels[64U * 64U];
    unsigned level, index;

    for (level = 0U; level < 7U; ++level) {
        unsigned size = 64U >> level;
        uint32_t texel = (level == 0U && opaque_base) ? 0x204060ffU : 0x204060aaU;

        if (level != 0U && (levels & (1U << level)) == 0U)
            continue;
        if ((int)level == odd_level)
            size -= 1U;
        for (index = 0U; index < size * size; ++index)
            texels[index] = texel + (level << 8);
        assert(minigl_rix_backend_upload_texture(backend, id, (uint16_t)level, texels,
                                                  (uint16_t)size, (uint16_t)size, 0U));
    }
}

static void run_lod_backend_case(const struct lod_backend_case *test)
{
    static struct model model;
    MiniGLRixBackend backend;
    MiniGLRixPlatform io;
    ZZ9KMiniGLPacketSetState state = state16();
    MiniGLRixVertex a = vertex(10.0f, 10.0f, 0xffffffffU);
    MiniGLRixVertex b = vertex(60.0f, 10.0f, 0xffffffffU);
    MiniGLRixVertex c = vertex(10.0f, 60.0f, 0xffffffffU);
    struct lod_stream scan;
    uint32_t reason;
    int drawn;

    init_backend(&backend, &model, 64U);
    model.csr[RIX_DRV_CSR_TEXTURE_CAP / 4U] = test->cap;
    io = platform(&model);
    minigl_rix_backend_init(&backend, &io);
    assert(minigl_rix_backend_available(&backend));
    assert(minigl_rix_backend_lod_capable(&backend) == ((test->cap & LOD_CAP) != 0U));
    lod_upload_chain(&backend, 3U, test->levels, test->odd_level, test->opaque_base);
    minigl_rix_backend_tex_params(&backend, 3U, test->min_filter, test->mag_filter,
                                  GL_REPEAT, GL_REPEAT);
    minigl_rix_backend_tex_gl13(&backend, 3U, test->sampler13, 0U);
    minigl_rix_backend_tex_lod(&backend, 3U, &test->lod);
    minigl_rix_backend_bind_texture(&backend, 0U, 3U);
    state.enabled_flags = ZZ9K_MGL_STATE_TEXTURE_2D_0;
    state.tex_env_mode[0] = GL_REPLACE;
    state.lod_bias[0] = test->bias;
    state.gl13_flags = test->gl13_flags;
    minigl_rix_backend_set_state(&backend, &state);
    reason = minigl_rix_backend_eval_fallback(&backend);
    if (reason != test->reason)
        fprintf(stderr, "%s: fallback %u, expected %u\n", test->name, (unsigned)reason,
                (unsigned)test->reason);
    assert(reason == test->reason);
    drawn = minigl_rix_backend_begin_draw(&backend, 64U, 64U, 0x03000000U, 0x03100000U) &&
            minigl_rix_backend_add_triangle(&backend, &a, &b, &c) &&
            minigl_rix_backend_end_draw(&backend, 0x03000000U, 0x03100000U);
    if (!drawn)
        minigl_rix_backend_abort_draw(&backend);
    assert(drawn == (test->reason == ZZ9K_MGL_FALLBACK_NONE));
    assert(minigl_rix_backend_drain(&backend));
    scan_lod_stream(&model, &scan, NULL, NULL);
    if (!drawn) {
        assert(scan.lod_writes == 0U);
        return;
    }
    assert(scan.texture_states == 1U);
    if ((test->cap & LOD_CAP) == 0U) {
        assert(scan.lod_writes == 0U);
        return;
    }
    assert(scan.lod_writes == 1U && scan.lod_follows_texture == 1U);
    if (scan.lod_word[0] != test->word)
        fprintf(stderr, "%s: register 19 %08x, expected %08x\n", test->name,
                (unsigned)scan.lod_word[0], (unsigned)test->word);
    assert(scan.lod_word[0] == test->word);
}

static void test_lod_register_words(void)
{
    const uint32_t both = LOD_CAP | RIX_DRV_TEXTURE_CAP_WRAP;
    const uint32_t none = ZZ9K_MGL_FALLBACK_NONE;
    const uint32_t filter = ZZ9K_MGL_FALLBACK_TEXTURE_FILTER;
    const uint32_t gl13 = ZZ9K_MGL_FALLBACK_GL13_TEXTURE;
    const struct lod_backend_case cases[] = {
        /* Default sampler state: the register is written with enable clear. */
        { .name = "default flat", .cap = LOD_CAP, LOD_FLAT, .levels = LOD_ALL_LEVELS,
          .lod = LOD_DEFAULT, .reason = none, .word = 0x00000000U },
        { .name = "default mip", .cap = LOD_CAP, LOD_MIP, .levels = LOD_ALL_LEVELS,
          .lod = LOD_DEFAULT, .reason = none, .word = 0x00000000U },
        { .name = "default mip with both capabilities", .cap = both, LOD_MIP,
          .levels = LOD_ALL_LEVELS, .lod = LOD_DEFAULT, .reason = none, .word = 0x00000000U },
        { .name = "default mip missing level", .cap = LOD_CAP, LOD_MIP, .levels = 0x3eU,
          .lod = LOD_DEFAULT, .reason = filter },
        /* The base level of a non-mipmapped texture is the minimum level and
         * the maximum level. */
        { .name = "base 2 flat", .cap = LOD_CAP, LOD_FLAT, .levels = LOD_ALL_LEVELS,
          .lod = { -1000.0f, 1000.0f, 2U, 2U, 1U, 1U }, .reason = none, .word = 0x80008022U },
        { .name = "base 2 flat, only that level", .cap = LOD_CAP, LOD_FLAT, .levels = 0x04U,
          .lod = { -1000.0f, 1000.0f, 2U, 2U, 1U, 1U }, .reason = none, .word = 0x80008022U },
        { .name = "base 6 flat", .cap = LOD_CAP, LOD_FLAT, .levels = 0x40U,
          .lod = { -1000.0f, 1000.0f, 6U, 6U, 1U, 1U }, .reason = none, .word = 0x80008066U },
        { .name = "base 2 flat, level missing", .cap = LOD_CAP, LOD_FLAT, .levels = 0x02U,
          .lod = { -1000.0f, 1000.0f, 2U, 2U, 1U, 1U }, .reason = filter },
        { .name = "base 7 flat, no such level", .cap = LOD_CAP, LOD_FLAT, .levels = LOD_ALL_LEVELS,
          .lod = { -1000.0f, 1000.0f, 7U, 7U, 1U, 1U }, .reason = filter },
        { .name = "flat ignores bias", .cap = LOD_CAP, LOD_FLAT, .levels = LOD_ALL_LEVELS,
          .lod = LOD_DEFAULT, .bias = 2.0f, .reason = none, .word = 0x00000000U },
        { .name = "flat ignores LOD range", .cap = LOD_CAP, LOD_FLAT, .levels = LOD_ALL_LEVELS,
          .lod = { 2.0f, 3.0f, 0U, 6U, 1U, 1U }, .reason = none, .word = 0x00000000U },
        { .name = "base 2 flat keeps unit bias out of the word", .cap = LOD_CAP, LOD_FLAT,
          .levels = LOD_ALL_LEVELS, .lod = { -1000.0f, 1000.0f, 2U, 2U, 1U, 1U }, .bias = -3.0f,
          .reason = none, .word = 0x80008022U },
        /* Mipmapped: the chain from the base level to the last level, and
         * only those levels have to be resident besides level 0. */
        { .name = "base 1 last 5", .cap = LOD_CAP, LOD_MIP, .levels = LOD_ALL_LEVELS,
          .lod = { -1000.0f, 1000.0f, 1U, 5U, 1U, 1U }, .reason = none, .word = 0x80008051U },
        { .name = "max level 3", .cap = LOD_CAP, LOD_MIP, .levels = 0x0eU,
          .lod = { -1000.0f, 1000.0f, 0U, 3U, 1U, 1U }, .reason = none, .word = 0x80008030U },
        { .name = "max level 3, level 3 missing", .cap = LOD_CAP, LOD_MIP, .levels = 0x06U,
          .lod = { -1000.0f, 1000.0f, 0U, 3U, 1U, 1U }, .reason = filter },
        { .name = "base 2 without level 1", .cap = LOD_CAP, LOD_MIP, .levels = 0x7cU,
          .lod = { -1000.0f, 1000.0f, 2U, 6U, 1U, 1U }, .reason = none, .word = 0x80008062U },
        { .name = "base 2 without level 4", .cap = LOD_CAP, LOD_MIP, .levels = 0x6cU,
          .lod = { -1000.0f, 1000.0f, 2U, 6U, 1U, 1U }, .reason = filter },
        { .name = "chain incomplete for the CPU", .cap = LOD_CAP, LOD_MIP,
          .levels = LOD_ALL_LEVELS, .lod = { -1000.0f, 1000.0f, 0U, 0U, 0U, 1U },
          .reason = filter },
        { .name = "default chain incomplete for the CPU with bias", .cap = LOD_CAP, LOD_MIP,
          .levels = LOD_ALL_LEVELS, .lod = { -1000.0f, 1000.0f, 0U, 0U, 0U, 0U }, .bias = 1.0f,
          .reason = filter },
        /* Min and max LOD round half up and clamp to the chain. */
        { .name = "lod 1.4 .. 3.6", .cap = LOD_CAP, LOD_MIP, .levels = LOD_ALL_LEVELS,
          .lod = { 1.4f, 3.6f, 0U, 6U, 1U, 1U }, .reason = none, .word = 0x80008041U },
        { .name = "lod 1.49 .. 2.49", .cap = LOD_CAP, LOD_MIP, .levels = LOD_ALL_LEVELS,
          .lod = { 1.49f, 2.49f, 0U, 6U, 1U, 1U }, .reason = none, .word = 0x80008021U },
        { .name = "min lod 1.5", .cap = LOD_CAP, LOD_MIP, .levels = LOD_ALL_LEVELS,
          .lod = { 1.5f, 1000.0f, 0U, 6U, 1U, 1U }, .reason = none, .word = 0x80008062U },
        { .name = "max lod 2.5", .cap = LOD_CAP, LOD_MIP, .levels = LOD_ALL_LEVELS,
          .lod = { -1000.0f, 2.5f, 0U, 6U, 1U, 1U }, .reason = none, .word = 0x80008030U },
        { .name = "negative lods", .cap = LOD_CAP, LOD_MIP, .levels = LOD_ALL_LEVELS,
          .lod = { -3.0f, -1.0f, 0U, 6U, 1U, 1U }, .reason = none, .word = 0x80008000U },
        { .name = "lods around zero", .cap = LOD_CAP, LOD_MIP, .levels = LOD_ALL_LEVELS,
          .lod = { -0.5f, 0.49f, 0U, 6U, 1U, 1U }, .reason = none, .word = 0x80008000U },
        { .name = "min lod above max lod", .cap = LOD_CAP, LOD_MIP, .levels = LOD_ALL_LEVELS,
          .lod = { 5.0f, 2.0f, 0U, 6U, 1U, 1U }, .reason = none, .word = 0x80008060U },
        { .name = "min lod above max lod with base 1", .cap = LOD_CAP, LOD_MIP,
          .levels = LOD_ALL_LEVELS, .lod = { 5.0f, 2.0f, 1U, 5U, 1U, 1U }, .reason = none,
          .word = 0x80008051U },
        { .name = "lod range from base 2", .cap = LOD_CAP, LOD_MIP, .levels = LOD_ALL_LEVELS,
          .lod = { 1.0f, 2.0f, 2U, 6U, 1U, 1U }, .reason = none, .word = 0x80008043U },
        { .name = "lod range past the chain end", .cap = LOD_CAP, LOD_MIP,
          .levels = LOD_ALL_LEVELS, .lod = { 0.0f, 100.0f, 5U, 6U, 1U, 1U }, .reason = none,
          .word = 0x80008065U },
        /* Bias: 2^b = 2^e * m / 128 with m in 128..255. */
        { .name = "bias +1", .cap = LOD_CAP, LOD_MIP, .levels = LOD_ALL_LEVELS,
          .lod = LOD_DEFAULT, .bias = 1.0f, .reason = none, .word = 0x80018060U },
        { .name = "bias -1", .cap = LOD_CAP, LOD_MIP, .levels = LOD_ALL_LEVELS,
          .lod = LOD_DEFAULT, .bias = -1.0f, .reason = none, .word = 0x803f8060U },
        { .name = "bias +0.5", .cap = LOD_CAP, LOD_MIP, .levels = LOD_ALL_LEVELS,
          .lod = LOD_DEFAULT, .bias = 0.5f, .reason = none, .word = 0x8000b560U },
        { .name = "bias +0.25", .cap = LOD_CAP, LOD_MIP, .levels = LOD_ALL_LEVELS,
          .lod = LOD_DEFAULT, .bias = 0.25f, .reason = none, .word = 0x80009860U },
        { .name = "bias +0.75", .cap = LOD_CAP, LOD_MIP, .levels = LOD_ALL_LEVELS,
          .lod = LOD_DEFAULT, .bias = 0.75f, .reason = none, .word = 0x8000d760U },
        { .name = "bias -0.25", .cap = LOD_CAP, LOD_MIP, .levels = LOD_ALL_LEVELS,
          .lod = LOD_DEFAULT, .bias = -0.25f, .reason = none, .word = 0x803fd760U },
        { .name = "bias -0.5", .cap = LOD_CAP, LOD_MIP, .levels = LOD_ALL_LEVELS,
          .lod = LOD_DEFAULT, .bias = -0.5f, .reason = none, .word = 0x803fb560U },
        { .name = "bias +2.75", .cap = LOD_CAP, LOD_MIP, .levels = LOD_ALL_LEVELS,
          .lod = LOD_DEFAULT, .bias = 2.75f, .reason = none, .word = 0x8002d760U },
        { .name = "bias -2.5", .cap = LOD_CAP, LOD_MIP, .levels = LOD_ALL_LEVELS,
          .lod = LOD_DEFAULT, .bias = -2.5f, .reason = none, .word = 0x803db560U },
        /* 2^0.999 * 128 rounds to 256: the mantissa carries into the exponent. */
        { .name = "bias +0.999 carries", .cap = LOD_CAP, LOD_MIP, .levels = LOD_ALL_LEVELS,
          .lod = LOD_DEFAULT, .bias = 0.999f, .reason = none, .word = 0x80018060U },
        { .name = "bias -0.001 carries to zero", .cap = LOD_CAP, LOD_MIP,
          .levels = LOD_ALL_LEVELS, .lod = LOD_DEFAULT, .bias = -0.001f, .reason = none,
          .word = 0x80008060U },
        { .name = "bias +8", .cap = LOD_CAP, LOD_MIP, .levels = LOD_ALL_LEVELS,
          .lod = LOD_DEFAULT, .bias = 8.0f, .reason = none, .word = 0x80088060U },
        { .name = "bias -8", .cap = LOD_CAP, LOD_MIP, .levels = LOD_ALL_LEVELS,
          .lod = LOD_DEFAULT, .bias = -8.0f, .reason = none, .word = 0x80388060U },
        { .name = "bias with base and range", .cap = LOD_CAP, LOD_MIP,
          .levels = LOD_ALL_LEVELS, .lod = { 0.0f, 3.0f, 1U, 5U, 1U, 1U }, .bias = 1.0f,
          .reason = none, .word = 0x80018041U },
        /* The flag that kept a bias on the CPU is the card's business now. */
        { .name = "bias flag with capability", .cap = LOD_CAP, LOD_MIP,
          .levels = LOD_ALL_LEVELS, .lod = LOD_DEFAULT, .bias = 1.0f,
          .gl13_flags = ZZ9K_MGL_GL13_LOD_BIAS, .reason = none, .word = 0x80018060U },
        { .name = "bias flag without capability", .cap = 0U, LOD_MIP, .levels = LOD_ALL_LEVELS,
          .lod = LOD_DEFAULT, .bias = 1.0f, .gl13_flags = ZZ9K_MGL_GL13_LOD_BIAS,
          .reason = gl13 },
        { .name = "bias flag with the wrap capability only", .cap = RIX_DRV_TEXTURE_CAP_WRAP,
          LOD_MIP, .levels = LOD_ALL_LEVELS, .lod = LOD_DEFAULT, .bias = 1.0f,
          .gl13_flags = ZZ9K_MGL_GL13_LOD_BIAS, .reason = gl13 },
        /* Without the capability: the same CPU routing and reasons as ever,
         * and no register 19. */
        { .name = "no capability default mip", .cap = 0U, LOD_MIP, .levels = LOD_ALL_LEVELS,
          .lod = LOD_DEFAULT, .reason = none },
        { .name = "no capability base 2", .cap = 0U, LOD_FLAT, .levels = LOD_ALL_LEVELS,
          .lod = { -1000.0f, 1000.0f, 2U, 2U, 1U, 1U }, .reason = gl13 },
        { .name = "no capability max level", .cap = 0U, LOD_MIP, .levels = LOD_ALL_LEVELS,
          .lod = { -1000.0f, 1000.0f, 0U, 3U, 1U, 1U }, .reason = gl13 },
        { .name = "no capability min lod", .cap = 0U, LOD_MIP, .levels = LOD_ALL_LEVELS,
          .lod = { 1.0f, 1000.0f, 0U, 6U, 1U, 1U }, .reason = gl13 },
        { .name = "wrap capability only keeps lod on the CPU", .cap = RIX_DRV_TEXTURE_CAP_WRAP,
          LOD_MIP, .levels = LOD_ALL_LEVELS, .lod = { -1000.0f, 3.0f, 0U, 6U, 1U, 1U },
          .reason = gl13 },
        /* Trilinear filters: with the capability register 19 is enabled with the
         * trilinear bit for the chain from the base to the last level; without
         * it the filters stay on the CPU as before. */
        { .name = "trilinear linear", .cap = TRI_CAP, LOD_TRI_LINEAR, .levels = LOD_ALL_LEVELS,
          .lod = LOD_DEFAULT, .reason = none, .word = 0xc0008060U },
        { .name = "trilinear nearest", .cap = TRI_CAP, LOD_TRI_NEAREST, .levels = LOD_ALL_LEVELS,
          .lod = LOD_DEFAULT, .reason = none, .word = 0xc0008060U },
        { .name = "trilinear with the wrap capability", .cap = TRI_CAP | RIX_DRV_TEXTURE_CAP_WRAP,
          LOD_TRI_LINEAR, .levels = LOD_ALL_LEVELS, .lod = LOD_DEFAULT, .reason = none,
          .word = 0xc0008060U },
        { .name = "trilinear base 1 last 5", .cap = TRI_CAP, LOD_TRI_LINEAR,
          .levels = LOD_ALL_LEVELS, .lod = { -1000.0f, 1000.0f, 1U, 5U, 1U, 1U },
          .reason = none, .word = 0xc0008051U },
        { .name = "trilinear whole lods", .cap = TRI_CAP, LOD_TRI_LINEAR,
          .levels = LOD_ALL_LEVELS, .lod = { 1.0f, 3.0f, 0U, 6U, 1U, 1U }, .reason = none,
          .word = 0xc0008031U },
        { .name = "trilinear lods past the chain", .cap = TRI_CAP, LOD_TRI_NEAREST,
          .levels = LOD_ALL_LEVELS, .lod = { -2.0f, 100.0f, 0U, 6U, 1U, 1U }, .reason = none,
          .word = 0xc0008060U },
        { .name = "trilinear bias +1", .cap = TRI_CAP, LOD_TRI_LINEAR, .levels = LOD_ALL_LEVELS,
          .lod = LOD_DEFAULT, .bias = 1.0f, .reason = none, .word = 0xc0018060U },
        { .name = "trilinear min lod 1.5", .cap = TRI_CAP, LOD_TRI_LINEAR,
          .levels = LOD_ALL_LEVELS, .lod = { 1.5f, 1000.0f, 0U, 6U, 1U, 1U }, .reason = filter },
        { .name = "trilinear max lod 2.5", .cap = TRI_CAP, LOD_TRI_NEAREST,
          .levels = LOD_ALL_LEVELS, .lod = { -1000.0f, 2.5f, 0U, 6U, 1U, 1U }, .reason = filter },
        { .name = "trilinear min lod above max lod, fractional", .cap = TRI_CAP, LOD_TRI_LINEAR,
          .levels = LOD_ALL_LEVELS, .lod = { 3.5f, 1.5f, 0U, 6U, 1U, 1U }, .reason = none,
          .word = 0xc0008060U },
        { .name = "trilinear level missing", .cap = TRI_CAP, LOD_TRI_LINEAR, .levels = 0x3eU,
          .lod = LOD_DEFAULT, .reason = filter },
        { .name = "trilinear chain incomplete for the CPU", .cap = TRI_CAP, LOD_TRI_LINEAR,
          .levels = LOD_ALL_LEVELS, .lod = { -1000.0f, 1000.0f, 0U, 0U, 0U, 0U },
          .reason = filter },
        { .name = "trilinear opaque 565 image, translucent levels", .cap = TRI_CAP,
          LOD_TRI_LINEAR, .levels = LOD_ALL_LEVELS, .opaque_base = 1, .lod = LOD_DEFAULT,
          .reason = filter },
        { .name = "trilinear linear with nearest magnification", .cap = TRI_CAP,
          GL_LINEAR_MIPMAP_LINEAR, GL_NEAREST, .levels = LOD_ALL_LEVELS, .lod = LOD_DEFAULT,
          .reason = filter },
        { .name = "trilinear nearest with linear magnification", .cap = TRI_CAP,
          GL_NEAREST_MIPMAP_LINEAR, GL_LINEAR, .levels = LOD_ALL_LEVELS, .lod = LOD_DEFAULT,
          .reason = filter },
        { .name = "trilinear without capability", .cap = LOD_CAP, LOD_TRI_LINEAR,
          .levels = LOD_ALL_LEVELS, .lod = LOD_DEFAULT, .reason = filter },
        { .name = "trilinear nearest without capability", .cap = LOD_CAP, LOD_TRI_NEAREST,
          .levels = LOD_ALL_LEVELS, .lod = LOD_DEFAULT, .reason = filter },
        { .name = "trilinear with no capability at all", .cap = 0U, LOD_TRI_LINEAR,
          .levels = LOD_ALL_LEVELS, .lod = LOD_DEFAULT, .reason = filter },
        { .name = "trilinear bit without the LOD bit", .cap = RIX_DRV_TEXTURE_CAP_TRILINEAR,
          LOD_TRI_LINEAR, .levels = LOD_ALL_LEVELS, .lod = LOD_DEFAULT, .reason = filter },
        /* Anisotropy and cube maps never reach the register. */
        { .name = "anisotropy or cube", .cap = LOD_CAP, LOD_MIP, .levels = LOD_ALL_LEVELS,
          .lod = LOD_DEFAULT, .sampler13 = 1, .reason = gl13 },
        { .name = "anisotropy with base 2", .cap = LOD_CAP, LOD_FLAT, .levels = LOD_ALL_LEVELS,
          .lod = { -1000.0f, 1000.0f, 2U, 2U, 1U, 1U }, .sampler13 = 1, .reason = gl13 },
        /* A base level needs its stored image to be the one the application
         * defined, and an RGB565 image must not have dropped its alpha. */
        { .name = "base 2 resampled", .cap = LOD_CAP, LOD_FLAT, .levels = LOD_ALL_LEVELS,
          .odd_level = 2, .lod = { -1000.0f, 1000.0f, 2U, 2U, 1U, 1U }, .reason = filter },
        { .name = "base 3 beside a resampled level 2", .cap = LOD_CAP, LOD_FLAT,
          .levels = LOD_ALL_LEVELS, .odd_level = 2,
          .lod = { -1000.0f, 1000.0f, 3U, 3U, 1U, 1U }, .reason = none, .word = 0x80008033U },
        { .name = "resampled level 2 inside a default chain", .cap = LOD_CAP, LOD_MIP,
          .levels = LOD_ALL_LEVELS, .odd_level = 2, .lod = LOD_DEFAULT, .reason = none,
          .word = 0x00000000U },
        { .name = "base 2 of an opaque 565 image with translucent levels", .cap = LOD_CAP,
          LOD_FLAT, .levels = LOD_ALL_LEVELS, .opaque_base = 1,
          .lod = { -1000.0f, 1000.0f, 2U, 2U, 1U, 1U }, .reason = filter },
        /* The clamps can select a translucent level of an opaque 565 image:
         * every level from the lowest to the highest selected is checked. */
        { .name = "opaque 565 image, translucent levels selected", .cap = LOD_CAP, LOD_MIP,
          .levels = LOD_ALL_LEVELS, .opaque_base = 1,
          .lod = { -1000.0f, 3.0f, 0U, 6U, 1U, 1U }, .reason = filter },
        { .name = "opaque 565 image, min LOD 1", .cap = LOD_CAP, LOD_MIP,
          .levels = LOD_ALL_LEVELS, .opaque_base = 1,
          .lod = { 1.0f, 3.0f, 0U, 6U, 1U, 1U }, .reason = filter },
        { .name = "opaque 565 image, level 0 only", .cap = LOD_CAP, LOD_MIP,
          .levels = LOD_ALL_LEVELS, .opaque_base = 1,
          .lod = { -1000.0f, 0.2f, 0U, 6U, 1U, 1U }, .reason = none, .word = 0x80008000U },
    };
    size_t index;

    for (index = 0U; index < sizeof(cases) / sizeof(cases[0]); ++index)
        run_lod_backend_case(&cases[index]);
}

/* With the capability a default sampler writes register 19 with every
 * texture state, clear and untextured states included, and nothing else
 * differs from the stream of an image without the capability. */
static void run_default_stream(uint32_t cap, struct lod_stream *scan, uint32_t *kept_words,
                               size_t *kept)
{
    static struct model model;
    MiniGLRixBackend backend;
    MiniGLRixPlatform io;
    ZZ9KMiniGLPacketSetState state = state16();
    MiniGLRixVertex a = vertex(10.0f, 10.0f, 0xffffffffU);
    MiniGLRixVertex b = vertex(60.0f, 10.0f, 0xffffffffU);
    MiniGLRixVertex c = vertex(10.0f, 60.0f, 0xffffffffU);
    static uint32_t texels[16];
    unsigned i;

    init_backend(&backend, &model, 64U);
    model.csr[RIX_DRV_CSR_TEXTURE_CAP / 4U] = cap;
    io = platform(&model);
    minigl_rix_backend_init(&backend, &io);
    for (i = 0U; i < 16U; ++i)
        texels[i] = 0x204060aaU;
    assert(minigl_rix_backend_upload_texture(&backend, 3U, 0U, texels, 4U, 4U, 0U));
    minigl_rix_backend_tex_params(&backend, 3U, GL_NEAREST, GL_NEAREST, GL_REPEAT, GL_REPEAT);
    minigl_rix_backend_bind_texture(&backend, 0U, 3U);
    /* Untextured, textured, then a clear. */
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_begin_draw(&backend, 64U, 64U, 0x03000000U, 0x03100000U));
    assert(minigl_rix_backend_add_triangle(&backend, &a, &b, &c));
    assert(minigl_rix_backend_end_draw(&backend, 0x03000000U, 0x03100000U));
    state.enabled_flags = ZZ9K_MGL_STATE_TEXTURE_2D_0;
    state.tex_env_mode[0] = GL_REPLACE;
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_begin_draw(&backend, 64U, 64U, 0x03000000U, 0x03100000U));
    assert(minigl_rix_backend_add_triangle(&backend, &a, &b, &c));
    assert(minigl_rix_backend_end_draw(&backend, 0x03000000U, 0x03100000U));
    assert(minigl_rix_backend_clear(&backend, 64U, 64U, 0x03000000U, 0x03100000U,
                                    GL_COLOR_BUFFER_BIT, 0x102030ffU, 0U));
    assert(minigl_rix_backend_drain(&backend));
    scan_lod_stream(&model, scan, kept_words, kept);
}

static void test_lod_default_sampler_stream(void)
{
    static uint32_t with_cap[MINIGL_RIX_COMMAND_BUFFERS * COMMAND_WORDS];
    static uint32_t without_cap[MINIGL_RIX_COMMAND_BUFFERS * COMMAND_WORDS];
    struct lod_stream with_scan, without_scan;
    size_t with_count, without_count, index;

    run_default_stream(LOD_CAP, &with_scan, with_cap, &with_count);
    run_default_stream(0U, &without_scan, without_cap, &without_count);
    assert(without_scan.texture_states == 3U && without_scan.lod_writes == 0U);
    assert(with_scan.texture_states == 3U);
    assert(with_scan.lod_writes == 3U && with_scan.lod_follows_texture == 3U);
    for (index = 0U; index < 3U; ++index)
        assert(with_scan.lod_word[index] == 0U);
    /* Dropping the register 19 writes leaves the stream of the older image. */
    assert(with_count == without_count);
    for (index = 0U; index < with_count; ++index)
        assert(with_cap[index] == without_cap[index]);
}

/* The second pass of the lightmap path samples texture 1 with unit 1's bias:
 * each pass gets its own register 19 word. */
static void test_lod_lightmap_passes_use_their_unit(void)
{
    static struct model model;
    MiniGLRixBackend backend;
    MiniGLRixPlatform io;
    ZZ9KMiniGLPacketSetState state = state16();
    MiniGLRixVertex a = vertex(10.0f, 10.0f, 0xffffffffU);
    MiniGLRixVertex b = vertex(60.0f, 10.0f, 0xffffffffU);
    MiniGLRixVertex c = vertex(10.0f, 60.0f, 0xffffffffU);
    const MiniGLRixTextureLod chain = LOD_DEFAULT;
    const MiniGLRixTextureLod unit1_lod = { -1000.0f, 2.0f, 0U, 6U, 1U, 1U, 1U };
    struct lod_stream scan;

    init_backend(&backend, &model, 64U);
    model.csr[RIX_DRV_CSR_TEXTURE_CAP / 4U] = LOD_CAP;
    io = platform(&model);
    minigl_rix_backend_init(&backend, &io);
    lod_upload_chain(&backend, 1U, LOD_ALL_LEVELS, 0, 0);
    lod_upload_chain(&backend, 2U, LOD_ALL_LEVELS, 0, 0);
    minigl_rix_backend_tex_params(&backend, 1U, LOD_MIP, GL_REPEAT, GL_REPEAT);
    minigl_rix_backend_tex_params(&backend, 2U, LOD_MIP, GL_REPEAT, GL_REPEAT);
    minigl_rix_backend_tex_lod(&backend, 1U, &chain);
    minigl_rix_backend_tex_lod(&backend, 2U, &unit1_lod);
    minigl_rix_backend_bind_texture(&backend, 0U, 1U);
    minigl_rix_backend_bind_texture(&backend, 1U, 2U);
    state.enabled_flags = ZZ9K_MGL_STATE_TEXTURE_2D_0 | ZZ9K_MGL_STATE_TEXTURE_2D_1 |
                          ZZ9K_MGL_STATE_DEPTH_TEST | ZZ9K_MGL_STATE_DEPTH_WRITE;
    state.depth_func = ZZ9K_MGL_WIRE_LEQUAL;
    state.tex_env_mode[0] = GL_REPLACE;
    state.tex_env_mode[1] = GL_MODULATE;
    state.lod_bias[0] = -1.0f;
    state.lod_bias[1] = 0.5f;
    state.gl13_flags = ZZ9K_MGL_GL13_LOD_BIAS;
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_NONE);
    a.s1 = 0.0f; a.t1 = 0.0f;
    b.s1 = 1.0f; b.t1 = 0.0f;
    c.s1 = 0.0f; c.t1 = 1.0f;
    assert(minigl_rix_backend_begin_draw(&backend, 64U, 64U, 0x03000000U, 0x03100000U));
    assert(minigl_rix_backend_add_triangle(&backend, &a, &b, &c));
    assert(backend.ops[0].two_pass);
    assert(minigl_rix_backend_end_draw(&backend, 0x03000000U, 0x03100000U));
    assert(minigl_rix_backend_drain(&backend));
    scan_lod_stream(&model, &scan, NULL, NULL);
    assert(scan.texture_states == 2U && scan.lod_writes == 2U &&
           scan.lod_follows_texture == 2U);
    assert(scan.lod_word[0] == 0x803f8060U);   /* texture 0, bias -1 */
    assert(scan.lod_word[1] == 0x8000b520U);   /* texture 1, bias 0.5, max LOD 2 */

    /* A unit-1 chain that is not resident keeps the second pass on the CPU. */
    minigl_rix_backend_delete_texture(&backend, 2U);
    lod_upload_chain(&backend, 2U, 0x1eU, 0, 0);
    minigl_rix_backend_tex_params(&backend, 2U, LOD_MIP, GL_REPEAT, GL_REPEAT);
    minigl_rix_backend_tex_lod(&backend, 2U, &unit1_lod);
    minigl_rix_backend_bind_texture(&backend, 1U, 2U);
    assert(minigl_rix_backend_eval_fallback(&backend) == ZZ9K_MGL_FALLBACK_MULTITEXTURE);
}

/* A recorded draw keeps the sampler state it was judged by: a later change
 * of the texture's parameters, LOD controls or the unit bias does not
 * alter the register word its op writes. */
static void test_lod_recorded_op_keeps_its_sampler(void)
{
    static struct model model;
    MiniGLRixBackend backend;
    MiniGLRixPlatform io;
    ZZ9KMiniGLPacketSetState state = state16();
    MiniGLRixVertex a = vertex(10.0f, 10.0f, 0xffffffffU);
    MiniGLRixVertex b = vertex(60.0f, 10.0f, 0xffffffffU);
    MiniGLRixVertex c = vertex(10.0f, 60.0f, 0xffffffffU);
    const MiniGLRixTextureLod base2 = { -1000.0f, 1000.0f, 2U, 2U, 1U, 1U, 1U };
    const MiniGLRixTextureLod fresh = LOD_DEFAULT;
    struct lod_stream scan;

    init_backend(&backend, &model, 64U);
    model.csr[RIX_DRV_CSR_TEXTURE_CAP / 4U] = LOD_CAP;
    io = platform(&model);
    minigl_rix_backend_init(&backend, &io);
    lod_upload_chain(&backend, 3U, LOD_ALL_LEVELS, 0, 0);
    minigl_rix_backend_tex_params(&backend, 3U, LOD_FLAT, GL_REPEAT, GL_REPEAT);
    minigl_rix_backend_tex_lod(&backend, 3U, &base2);
    minigl_rix_backend_bind_texture(&backend, 0U, 3U);
    state.enabled_flags = ZZ9K_MGL_STATE_TEXTURE_2D_0;
    state.tex_env_mode[0] = GL_REPLACE;
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_begin_draw(&backend, 64U, 64U, 0x03000000U, 0x03100000U));
    assert(minigl_rix_backend_add_triangle(&backend, &a, &b, &c));
    assert(minigl_rix_backend_end_draw(&backend, 0x03000000U, 0x03100000U));
    /* Everything the next draw of this texture might change. */
    minigl_rix_backend_tex_params(&backend, 3U, LOD_MIP, GL_REPEAT, GL_REPEAT);
    minigl_rix_backend_tex_lod(&backend, 3U, &fresh);
    state.lod_bias[0] = 4.0f;
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_drain(&backend));
    scan_lod_stream(&model, &scan, NULL, NULL);
    assert(scan.lod_writes == 1U && scan.lod_word[0] == 0x80008022U);
}

/* Two draws with the same packet state and texture but different LOD
 * controls are two register 19 writes: the second op does not inherit the
 * first one's registers. */
static void test_lod_change_between_draws_is_not_inherited(void)
{
    static struct model model;
    MiniGLRixBackend backend;
    MiniGLRixPlatform io;
    ZZ9KMiniGLPacketSetState state = state16();
    MiniGLRixVertex a = vertex(10.0f, 10.0f, 0xffffffffU);
    MiniGLRixVertex b = vertex(60.0f, 10.0f, 0xffffffffU);
    MiniGLRixVertex c = vertex(10.0f, 60.0f, 0xffffffffU);
    const MiniGLRixTextureLod base2 = { -1000.0f, 1000.0f, 2U, 2U, 1U, 1U, 1U };
    const MiniGLRixTextureLod base3 = { -1000.0f, 1000.0f, 3U, 3U, 1U, 1U, 1U };
    struct lod_stream scan;
    unsigned draw;

    init_backend(&backend, &model, 64U);
    model.csr[RIX_DRV_CSR_TEXTURE_CAP / 4U] = LOD_CAP;
    io = platform(&model);
    minigl_rix_backend_init(&backend, &io);
    lod_upload_chain(&backend, 3U, LOD_ALL_LEVELS, 0, 0);
    minigl_rix_backend_tex_params(&backend, 3U, LOD_FLAT, GL_REPEAT, GL_REPEAT);
    minigl_rix_backend_bind_texture(&backend, 0U, 3U);
    state.enabled_flags = ZZ9K_MGL_STATE_TEXTURE_2D_0;
    state.tex_env_mode[0] = GL_REPLACE;
    minigl_rix_backend_set_state(&backend, &state);
    for (draw = 0U; draw < 3U; ++draw) {
        /* Base 2, base 3, base 3 again: the third draw repeats the second's
         * state exactly and inherits it. */
        minigl_rix_backend_tex_lod(&backend, 3U, draw == 0U ? &base2 : &base3);
        assert(minigl_rix_backend_begin_draw(&backend, 64U, 64U, 0x03000000U, 0x03100000U));
        assert(minigl_rix_backend_add_triangle(&backend, &a, &b, &c));
        assert(minigl_rix_backend_end_draw(&backend, 0x03000000U, 0x03100000U));
    }
    assert(backend.ops[1].inherits_state == 0U && backend.ops[2].inherits_state == 1U);
    assert(minigl_rix_backend_drain(&backend));
    scan_lod_stream(&model, &scan, NULL, NULL);
    assert(scan.lod_writes == 2U && scan.lod_word[0] == 0x80008022U &&
           scan.lod_word[1] == 0x80008033U);
}

static void test_texture_lod_encoder(void)
{
    static uint8_t bytes[64];
    RixCmdWriter writer;
    const uint32_t *words = (const uint32_t *)(const void *)bytes;
    RixTextureLodState state = { 0U, 0U, 0U, 0U, 0, 0U };

    rix_cmd_init(&writer, bytes, sizeof(bytes));
    assert(rix_cmd_texture_lod(&writer, 0U, &state));
    state = (RixTextureLodState){ 1U, 2U, 5U, 181U, 0, 0U };
    assert(rix_cmd_texture_lod(&writer, 0U, &state));
    state = (RixTextureLodState){ 1U, 15U, 15U, 255U, -32, 0U };
    assert(rix_cmd_texture_lod(&writer, 0U, &state));
    state = (RixTextureLodState){ 1U, 0U, 0U, 128U, 31, 0U };
    assert(rix_cmd_texture_lod(&writer, 0U, &state));
    state = (RixTextureLodState){ 1U, 0U, 4U, 128U, 0, 1U };
    assert(rix_cmd_texture_lod(&writer, 0U, &state));
    state = (RixTextureLodState){ 1U, 1U, 3U, 181U, -2, 3U };
    assert(rix_cmd_texture_lod(&writer, 0U, &state));
    assert(!rix_cmd_texture_lod(&writer, 1U, &state));
    assert(rix_cmd_words(&writer) == 12U);
    assert(words[0] == (RIX_OP_RENDER_CONFIG | 19U) && words[1] == 0x00000000U);
    assert(words[2] == (RIX_OP_RENDER_CONFIG | 19U) && words[3] == 0x8000b552U);
    assert(words[4] == (RIX_OP_RENDER_CONFIG | 19U) && words[5] == 0x8020ffffU);
    assert(words[6] == (RIX_OP_RENDER_CONFIG | 19U) && words[7] == 0x801f8000U);
    /* Bit 30 is the trilinear bit; a larger value does not reach other bits. */
    assert(words[8] == (RIX_OP_RENDER_CONFIG | 19U) && words[9] == 0xc0008040U);
    assert(words[10] == (RIX_OP_RENDER_CONFIG | 19U) && words[11] == 0xc03eb531U);
    /* Registers 20 and 22 are TMU1's, which no firmware here writes. */
    assert(!rix_cmd_register(&writer, 20U, 0U));
    assert(!rix_cmd_register(&writer, 22U, 0U));
}

static void test_tex_env_ext_word(void)
{
    RixTexEnvState state;
    uint32_t words[4] = { 0 };
    RixCmdWriter writer;

    memset(&state, 0, sizeof(state));
    assert(rix_tex_env_ext_word(&state) == 0U);
    state.combine3_rgb = RIX_TEX3_MODULATE_SUBTRACT;
    state.combine3_alpha = RIX_TEX3_MODULATE_SIGNED_ADD;
    state.zero_rgb[2] = 1U;
    state.zero_alpha[0] = 1U;
    assert(rix_tex_env_ext_word(&state) == 0x0cbU);
    /* The base word does not see the extension fields. */
    assert(rix_tex_env_word(&state) == 0U);
    rix_cmd_init(&writer, words, sizeof(words));
    assert(rix_cmd_tex_env_ext(&writer, 0U, 0x3ffU));
    assert(!rix_cmd_tex_env_ext(&writer, 1U, 0U));
    assert(rix_cmd_words(&writer) == 2U);
    assert(words[0] == (RIX_OP_RENDER_CONFIG | 21U) && words[1] == 0x3ffU);
}

int main(void)
{
    test_lines_cover_line_screen_pixels();
    test_wide_repeat_triangles_split();
    test_wide_repeat_second_pass_split();
    test_scaled_nearest_quad_samples_pixel_centres();
    test_wide_texture_drawn_one_to_one();
    test_wide_texture_wraps();
    test_large_texture_perspective_mipmaps();
    test_tiled_random_triangles();
    test_npot_textures_read_texel_for_texel();
    test_npot_random_triangles();
    test_tiles_take_sub_images();
    test_reduced_images_catch_up();
    test_reduced_image_keeps_queued_draws();
    test_alpha_updates_move_draws();
    test_npot_draws_choose_their_image();
    test_npot_states_without_tiles();
    test_long_texture_work_reports_progress();
    test_npot_parallelograms_take_one_image();
    test_reduced_side_survives_a_flush();
    test_exact_size_level_updates_reach_tiles();
    test_npot_combine_judges_the_real_level();
    test_tiles_keep_their_reduced_parent();
    test_cube_faces_survive_a_face_copy();
    test_tiles_follow_texture_changes();
    test_tiled_draw_waits_for_a_full_pool();
    test_tiled_base_level_and_thin_texture();
    test_split_filters_follow_the_cpu();
    test_split_filters_edge_footprints();
    test_split_filters_refused();
    test_banded_target_replays_each_band();
    test_banded_target_splits_buffers_within_budget();
    test_probe_version_compatibility();
    test_stencil_attachment_stream_and_fences();
    test_async_submit_queues_before_feed();
    test_async_memfetch_error_publishes_accepted_envelope();
    test_async_memfetch_abort_publishes_accepted_envelope();
    test_queued_work_does_not_keep_a_retired_fence_published();
    test_async_full_ring_parks();
    test_async_texture_reuse_parks();
    test_async_target_reuse_parks();
    test_async_feeds_submission_order_after_slot_reuse();
    test_async_stale_generation_is_not_fed();
    test_async_memfetch_keeps_ring_and_fence_lifecycle();
    test_idle_feed_steps_touch_no_hardware();
    test_memfetch_triangle_batch_spans_envelopes();
    test_failed_sync_memfetch_submit_retains_list();
    test_memfetch_abort_waits_for_list_fence();
    test_async_abort_preserves_staged_and_rendering_buffers();
    test_async_abort_waits_for_every_inflight_stage();
    test_async_unbind_drain_renders_all_queued_work();
    test_async_drain_waits_for_fence_and_idle();
    test_async_readpixels_drain_waits_for_delayed_completion();
    test_async_feed_error_wakes_parked_waiters();
    test_async_wait_watchdog_disables_backend();
    test_async_wait_completion_at_deadline_succeeds();
    test_async_error_does_not_block_retirement();
    test_async_sequence_mismatch_disables_backend();
    test_bounded_drain_feed_error_is_not_success();
    test_async_poll_feed_error_is_not_success();
    test_pinned_reupload_keeps_storage_when_drain_fails();
    test_submit_feeds_ddr_lists_eagerly_in_order();
    test_retirement_is_in_order_with_one_entry_lag();
    test_retirement_releases_only_the_retired_entry_pins();
    test_target_ready_follows_its_own_entries();
    test_wait_target_does_not_wait_for_later_targets();
    test_end_draw_idle_kick();
    test_target_change_after_idle_kick_starts_a_new_frame();
    test_retirement_order_survives_sequence_wrap();
    MiniGLRixBackend backend;
    static struct model model;
    MiniGLRixPlatform io;
    ZZ9KMiniGLPacketSetState state;
    MiniGLRixVertex a = vertex(10.0f, 10.0f, 0xff0000ffU);
    MiniGLRixVertex b = vertex(60.0f, 10.0f, 0x00ff00ffU);
    MiniGLRixVertex c = vertex(10.0f, 60.0f, 0x0000ffffU);

    memset(&model, 0, sizeof(model));
    model.texture_bytes = sizeof(model.textures);
    io = platform(&model);
    minigl_rix_backend_init(&backend, &io);
    assert(!minigl_rix_backend_available(&backend));
    assert(model.csr_reads == 1U);

    test_async_feed_error_terminates_waits();
    model.csr[RIX_DRV_CSR_IDENTITY / 4U] = RIX_DRV_IDENTITY_VALUE;
    model.csr[RIX_DRV_CSR_VERSION / 4U] = RIX_DRV_VERSION_VALUE;
    model.csr[RIX_DRV_CSR_STATUS / 4U] = RIX_DRV_STATUS_IDLE;
    model.fifo_vacancy = FIFO_CAPACITY;
    model.complete_packets = 1U;
    minigl_rix_backend_init(&backend, &io);
    assert(minigl_rix_backend_available(&backend));
    assert(model.white[0] == 0xffU && model.white[1] == 0xffU);

    state = state16();
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_begin_draw(&backend, 64U, 64U, 0x03000000U, 0x03100000U));
    assert(minigl_rix_backend_add_triangle(&backend, &a, &b, &c));
    assert(minigl_rix_backend_end_draw(&backend, 0x03000000U, 0x03100000U));
    assert(minigl_rix_backend_drain(&backend));
    assert((((uint32_t *)model.command[0])[0] & 0xf0000000U) ==
           RIX_OP_RENDER_CONFIG);
    assert(model.packet_count >= 1U);
    assert(*(uint16_t *)(void *)(model.command[0] + COMMAND_BYTES -
                                 MINIGL_RIX_TEXTURE_PAGE_BYTES) == 1U);
    /* A scissor box larger than the target is clipped, as GL does, not a
     * reason to send the draw to the CPU rasterizer. */
    state = state16();
    state.enabled_flags |= ZZ9K_MGL_STATE_SCISSOR_TEST;
    state.scissor_x = 0;
    state.scissor_y = 0;
    state.scissor_w = 640U;
    state.scissor_h = 480U;
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_begin_draw(&backend, 64U, 64U, 0x03000000U, 0x03100000U));
    assert(backend.ops[0].scissor.start_x == 0U);
    assert(backend.ops[0].scissor.start_y == 0U);
    assert(backend.ops[0].scissor.end_x == 64U);
    assert(backend.ops[0].scissor.end_y == 64U);
    assert(!backend.ops[0].scissor_empty);
    assert(minigl_rix_backend_add_triangle(&backend, &a, &b, &c));
    assert(minigl_rix_backend_end_draw(&backend, 0x03000000U, 0x03100000U));
    assert(minigl_rix_backend_drain(&backend));
    /* GL's scissor box is bottom-up, as the triangle descriptors are: a box
     * at the bottom of the target must stay at the bottom, or a draw inside
     * it is clipped away. A scissored clear stays on RasterIX and scans only
     * the box. */
    state = state16();
    state.enabled_flags |= ZZ9K_MGL_STATE_SCISSOR_TEST;
    state.scissor_x = 2;
    state.scissor_y = 3;
    state.scissor_w = 9U;
    state.scissor_h = 11U;
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_begin_draw(&backend, 64U, 64U, 0x03000000U, 0x03100000U));
    assert(backend.ops[0].scissor.start_x == 2U);
    assert(backend.ops[0].scissor.start_y == 3U);
    assert(backend.ops[0].scissor.end_x == 11U);
    assert(backend.ops[0].scissor.end_y == 14U);
    assert(minigl_rix_backend_end_draw(&backend, 0x03000000U, 0x03100000U));
    assert(minigl_rix_backend_drain(&backend));
    assert(minigl_rix_backend_clear(&backend, 64U, 64U, 0x03000000U, 0x03100000U,
                                   GL_COLOR_BUFFER_BIT, 0U, 0U));
    assert(backend.ops[backend.op_count - 1U].type == MINIGL_RIX_OP_CLEAR);
    assert(minigl_rix_backend_submit(&backend));
    {
        const uint32_t *stream =
            (const uint32_t *)(const void *)model.command[backend.current_buffer];
        size_t at, count = backend.submitted_command_words[backend.current_buffer];
        int scissor_seen = 0, memset_seen = 0;

        for (at = 0U; at + 5U < count; ++at) {
            if (stream[at] == (RIX_OP_RENDER_CONFIG | RIX_REG_FEATURE_ENABLE) &&
                stream[at + 1U] == RIX_FEATURE_SCISSOR) {
                assert(stream[at + 2U] == (RIX_OP_RENDER_CONFIG | RIX_REG_SCISSOR_START));
                assert(stream[at + 3U] == (3U << 16 | 2U));
                assert(stream[at + 4U] == (RIX_OP_RENDER_CONFIG | RIX_REG_SCISSOR_END));
                assert(stream[at + 5U] == (14U << 16 | 11U));
                scissor_seen = 1;
            }
            if ((stream[at] & 0xf0000000U) == RIX_OP_FRAMEBUFFER &&
                (stream[at] & RIX_FRAMEBUFFER_MEMSET) != 0U)
                memset_seen = scissor_seen;
        }
        assert(memset_seen);
    }
    assert(minigl_rix_backend_drain(&backend));
    state = state16();
    minigl_rix_backend_set_state(&backend, &state);
    {
        uint32_t surface[64U * 64U];
        unsigned int invalidates = model.invalidates;

        memset(surface, 0, sizeof(surface));
        assert(minigl_rix_backend_make_cpu_visible(&backend, surface,
                                                    64U * 64U));
        assert(model.invalidates == invalidates + 1U);
        assert(model.invalidated_address == (uintptr_t)surface);
        assert(model.invalidated_bytes == 64U * 64U * 2U);
    }

    state.reserved = ZZ9K_MGL_STATE_FLAG_FORCE_CPU;
    minigl_rix_backend_set_state(&backend, &state);
    assert(!minigl_rix_backend_begin_draw(&backend, 64U, 64U, 0x03000000U, 0x03100000U));
    state.reserved = 0U;
    state.depth_bits = 24U;
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_begin_draw(&backend, 64U, 64U, 0x03000000U, 0x03100000U));
    /* MiniGL's default 32-bit request runs on RasterIX's documented Z16
     * surface instead of forcing the whole context back to CPU. */
    state.depth_bits = 32U;
    minigl_rix_backend_set_state(&backend, &state);
    assert(minigl_rix_backend_begin_draw(&backend, 64U, 64U, 0x03000000U, 0x03100000U));

    test_mip_layout_and_filtering();
    test_downscale_and_residency_lifetime();
    test_texture_resampling_keeps_detail();
    test_rounded_up_mip_chain_completes();
    test_rgba5551_copy_on_pinned_update();
    test_lru_eviction_and_subimage_reupload();
    test_subimage_writes_only_rectangle_and_copy_on_writes();
    test_reupload_copy_on_writes();
    test_texture_lookup_hints_stay_exact();
    test_abandon_retires_copy_only_after_engine_stop();
    test_texture_pool_growth();
    test_recorded_frame_replay();
    test_clear_preserves_depth_feature();
    test_overflow_splits_with_reload();
    test_many_small_textured_draws_flush_instead_of_refusing();
    test_wide_repeat_after_partial_submission();
    test_repeated_state_is_emitted_once();
    test_depth_mapping_and_ordering();
    test_polygon_offset_biases_fill_depth();
    test_fog_draws_on_rasterix();
    test_fog_plane_is_scaled_reciprocal_w();
    test_fogged_lightmap_adds_the_fog_last();
    test_fog_unit_reads_the_plane_the_backend_writes();
    test_fog_linear_base();
    test_fog_off_draws_unchanged();
    test_fog_cpu_cases();
    test_fog_orthographic_distances();
    test_fog_orthographic_continues();
    test_fog_does_not_hold_back_clears();
    test_fog_registers_follow_changes();
    test_partial_rgb_mask_stays_on_cpu();
    test_fallback_reasons_and_logging();
    test_timeout_diagnostics();
    test_abort_draw_rolls_back_recording();
    test_zero_fence_remains_pending();
    test_surface_handoff_and_recorded_texture_state();
    test_disabled_backend_is_one_shot();
    test_two_texture_multipass_recording();
    test_unit1_alone_draws_as_unit0();
    test_texture_wrap_capability_and_border_exactness();
    test_lod_register_words();
    test_lod_default_sampler_stream();
    test_lod_lightmap_passes_use_their_unit();
    test_lod_recorded_op_keeps_its_sampler();
    test_lod_change_between_draws_is_not_inherited();
    test_texture_lod_encoder();
    test_tex_env_ext_word();
    test_dma_self_test_gates_transport();
    test_failed_memfetch_self_test_retains_list();
    test_self_test_retirement_clears_published_fence();
    test_empty_triangle_stays_on_rasterix();
    test_async_drain_cannot_park_does_bounded_feed_and_returns_incomplete();
    test_async_feed_mmio_when_dma_start_nonblocking_null();
    puts("RasterIX EF backend: frame recording, FIFO replay and texture residency passed");
    return 0;
}
