/* Host-executable fixed-function MiniGL vertex-lighting tests. */
#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "../../ZZ9000_proto.sdk/ZZ9000OS/src/minigl_lighting.h"
#include "../../ZZ9000_proto.sdk/ZZ9000OS/src/mw_state.h"

#define GL_FRONT 0x0404U
#define GL_AMBIENT_AND_DIFFUSE 0x1602U

static const float identity[16] = {
    1.0f, 0.0f, 0.0f, 0.0f,
    0.0f, 1.0f, 0.0f, 0.0f,
    0.0f, 0.0f, 1.0f, 0.0f,
    0.0f, 0.0f, 0.0f, 1.0f
};
static const float origin[4] = { 0.0f, 0.0f, 0.0f, 1.0f };

static uint8_t red(uint32_t color)
{
    return (uint8_t)(color >> 24);
}

static void packet_defaults(ZZ9KMiniGLPacketLighting *packet)
{
    unsigned index;

    memset(packet, 0, sizeof(*packet));
    packet->flags = ZZ9K_MGL_LIGHTING_ENABLED | ZZ9K_MGL_LIGHTING_NORMALIZE;
    packet->material[0].diffuse[3] = 1.0f;
    packet->material[1].diffuse[3] = 1.0f;
    for (index = 0; index < 8U; ++index)
        packet->light[index].attenuation[0] = 1.0f;
}

static void diffuse_light(ZZ9KMiniGLPacketLighting *packet, unsigned index,
                          float x, float y, float z, float intensity)
{
    packet->light[index].enabled = 1U;
    packet->light[index].position[0] = x;
    packet->light[index].position[1] = y;
    packet->light[index].position[2] = z;
    packet->light[index].diffuse[0] = intensity;
    packet->light[index].diffuse[1] = intensity;
    packet->light[index].diffuse[2] = intensity;
}

static void test_disabled_preserves_raster_color(void)
{
    uint32_t front = 0U, back = 0U;

    minigl_lighting_reset();
    minigl_lighting_shade(origin, (const float[]){ 0.0f, 0.0f, 1.0f },
                          0x12345678U, &front, &back);
    assert(front == 0x12345678U);
    assert(back == 0x12345678U);
}

static void test_directional_facing_and_away(void)
{
    ZZ9KMiniGLPacketLighting packet;
    uint32_t front;

    packet_defaults(&packet);
    packet.material[0].diffuse[0] = 1.0f;
    packet.material[0].diffuse[1] = 1.0f;
    packet.material[0].diffuse[2] = 1.0f;
    diffuse_light(&packet, 0U, 0.0f, 0.0f, 1.0f, 1.0f);
    minigl_lighting_reset();
    assert(minigl_lighting_configure(&packet));
    minigl_lighting_modelview(identity);
    minigl_lighting_shade(origin, (const float[]){ 0.0f, 0.0f, 1.0f },
                          0U, &front, NULL);
    assert(front == 0xffffffffU);
    minigl_lighting_shade(origin, (const float[]){ 0.0f, 0.0f, -1.0f },
                          0U, &front, NULL);
    assert(front == 0x000000ffU);
}

static void test_inverse_transpose_and_rescale(void)
{
    ZZ9KMiniGLPacketLighting packet;
    const float nonuniform[16] = {
        2.0f, 0.0f, 0.0f, 0.0f,
        0.0f, 1.0f, 0.0f, 0.0f,
        0.0f, 0.0f, 1.0f, 0.0f,
        0.0f, 0.0f, 0.0f, 1.0f
    };
    const float uniform[16] = {
        2.0f, 0.0f, 0.0f, 0.0f,
        0.0f, 2.0f, 0.0f, 0.0f,
        0.0f, 0.0f, 2.0f, 0.0f,
        0.0f, 0.0f, 0.0f, 1.0f
    };
    uint32_t front;

    packet_defaults(&packet);
    packet.material[0].diffuse[0] = 1.0f;
    diffuse_light(&packet, 0U, 1.0f, 0.0f, 0.0f, 1.0f);
    minigl_lighting_reset();
    assert(minigl_lighting_configure(&packet));
    minigl_lighting_modelview(nonuniform);
    minigl_lighting_shade(origin, (const float[]){ 1.0f, 1.0f, 0.0f },
                          0U, &front, NULL);
    assert(red(front) >= 113U && red(front) <= 115U);

    packet.flags = ZZ9K_MGL_LIGHTING_ENABLED | ZZ9K_MGL_LIGHTING_RESCALE_NORMAL;
    diffuse_light(&packet, 0U, 0.0f, 0.0f, 1.0f, 1.0f);
    packet.material[0].diffuse[1] = 1.0f;
    packet.material[0].diffuse[2] = 1.0f;
    assert(minigl_lighting_configure(&packet));
    minigl_lighting_modelview(uniform);
    minigl_lighting_shade(origin, (const float[]){ 0.0f, 0.0f, 1.0f },
                          0U, &front, NULL);
    assert(front == 0xffffffffU);
}

static void test_all_eight_lights_accumulate(void)
{
    ZZ9KMiniGLPacketLighting packet;
    uint32_t front;
    unsigned index;

    packet_defaults(&packet);
    packet.material[0].diffuse[0] = 1.0f;
    packet.material[0].diffuse[1] = 1.0f;
    packet.material[0].diffuse[2] = 1.0f;
    for (index = 0; index < 8U; ++index)
        diffuse_light(&packet, index, 0.0f, 0.0f, 1.0f, 0.125f);
    minigl_lighting_reset();
    assert(minigl_lighting_configure(&packet));
    minigl_lighting_shade(origin, (const float[]){ 0.0f, 0.0f, 1.0f },
                          0U, &front, NULL);
    assert(front == 0xffffffffU);
}

static void test_spotlight_attenuation_and_shininess(void)
{
    ZZ9KMiniGLPacketLighting packet;
    uint32_t front;

    packet_defaults(&packet);
    packet.material[0].diffuse[0] = 1.0f;
    packet.material[0].diffuse[1] = 1.0f;
    packet.material[0].diffuse[2] = 1.0f;
    diffuse_light(&packet, 0U, 0.0f, 0.0f, 4.0f, 1.0f);
    packet.light[0].position[3] = 1.0f;
    packet.light[0].attenuation[0] = 2.0f;
    packet.light[0].spot_direction[2] = -1.0f;
    packet.light[0].spot_cutoff = 30.0f;
    minigl_lighting_reset();
    assert(minigl_lighting_configure(&packet));
    minigl_lighting_shade(origin, (const float[]){ 0.0f, 0.0f, 1.0f },
                          0U, &front, NULL);
    assert(red(front) >= 127U && red(front) <= 128U);

    packet.light[0].spot_direction[2] = 1.0f;
    assert(minigl_lighting_configure(&packet));
    minigl_lighting_shade(origin, (const float[]){ 0.0f, 0.0f, 1.0f },
                          0U, &front, NULL);
    assert(front == 0x000000ffU);

    packet_defaults(&packet);
    packet.material[0].specular[0] = 1.0f;
    packet.material[0].shininess = 4.0f;
    diffuse_light(&packet, 0U, 0.0f, 0.6f, 0.8f, 0.0f);
    packet.light[0].specular[0] = 1.0f;
    minigl_lighting_reset();
    assert(minigl_lighting_configure(&packet));
    minigl_lighting_shade(origin, (const float[]){ 0.0f, 0.0f, 1.0f },
                          0U, &front, NULL);
    assert(red(front) >= 207U && red(front) <= 209U);
}

static void test_two_sided_and_color_material(void)
{
    ZZ9KMiniGLPacketLighting packet;
    uint32_t front, back;

    packet_defaults(&packet);
    packet.flags |= ZZ9K_MGL_LIGHTING_TWO_SIDE;
    packet.material[0].diffuse[0] = 1.0f;
    packet.material[1].diffuse[1] = 1.0f;
    diffuse_light(&packet, 0U, 0.0f, 0.0f, -1.0f, 1.0f);
    minigl_lighting_reset();
    assert(minigl_lighting_configure(&packet));
    minigl_lighting_shade(origin, (const float[]){ 0.0f, 0.0f, 1.0f },
                          0U, &front, &back);
    assert(front == 0x000000ffU);
    assert(back == 0x00ff00ffU);

    packet_defaults(&packet);
    packet.flags |= ZZ9K_MGL_LIGHTING_COLOR_MATERIAL;
    packet.color_material_face = GL_FRONT;
    packet.color_material_mode = GL_AMBIENT_AND_DIFFUSE;
    diffuse_light(&packet, 0U, 0.0f, 0.0f, 1.0f, 1.0f);
    minigl_lighting_reset();
    assert(minigl_lighting_configure(&packet));
    minigl_lighting_shade(origin, (const float[]){ 0.0f, 0.0f, 1.0f },
                          0x2040607fU, &front, NULL);
    assert(front == 0x2040607fU);
}

static void test_global_ambient_emission_and_alpha(void)
{
    ZZ9KMiniGLPacketLighting packet;
    uint32_t front;

    packet_defaults(&packet);
    packet.global_ambient[0] = 0.5f;
    packet.material[0].ambient[0] = 0.5f;
    packet.material[0].emission[1] = 0.25f;
    packet.material[0].diffuse[3] = 0.25f;
    minigl_lighting_reset();
    assert(minigl_lighting_configure(&packet));
    minigl_lighting_shade(origin, (const float[]){ 0.0f, 0.0f, 1.0f },
                          0U, &front, NULL);
    assert(front == 0x40400040U);
}

static void test_local_viewer_specular(void)
{
    ZZ9KMiniGLPacketLighting packet;
    uint32_t front;

    packet_defaults(&packet);
    packet.flags |= ZZ9K_MGL_LIGHTING_LOCAL_VIEWER;
    packet.material[0].specular[0] = 1.0f;
    packet.material[0].shininess = 16.0f;
    packet.light[0].enabled = 1U;
    packet.light[0].position[2] = 1.0f;
    packet.light[0].specular[0] = 1.0f;
    minigl_lighting_reset();
    assert(minigl_lighting_configure(&packet));
    minigl_lighting_shade((const float[]){ 1.0f, 0.0f, -1.0f, 1.0f },
                          (const float[]){ 0.0f, 0.0f, 1.0f }, 0U, &front, NULL);
    assert(red(front) >= 71U && red(front) <= 73U);
}
static void test_homogeneous_point_positions(void)
{
    ZZ9KMiniGLPacketLighting packet;
    uint32_t front;

    packet_defaults(&packet);
    packet.material[0].diffuse[0] = 1.0f;
    diffuse_light(&packet, 0U, 0.0f, 0.0f, 2.0f, 1.0f);
    packet.light[0].position[3] = 2.0f;
    packet.light[0].spot_cutoff = 180.0f;
    packet.light[0].attenuation[1] = 1.0f;
    minigl_lighting_reset();
    assert(minigl_lighting_configure(&packet));
    minigl_lighting_shade(origin, (const float[]){ 0.0f, 0.0f, 1.0f },
                          0U, &front, NULL);
    assert(front == 0x800000ffU); /* Cartesian light z=1; attenuation=1/2. */

    packet.light[0].position[2] = 1.0f;
    packet.light[0].position[3] = 1.0f;
    assert(minigl_lighting_configure(&packet));
    minigl_lighting_shade((const float[]){ 0.0f, 0.0f, 0.5f, 2.0f },
                          (const float[]){ 0.0f, 0.0f, 1.0f }, 0U, &front, NULL);
    assert(front == 0x920000ffU); /* Cartesian vertex z=1/4; attenuation=4/7. */
}

static void test_specular_channel_support_and_color_material(void)
{
    ZZ9KMiniGLPacketLighting packet;
    uint32_t front;

    packet_defaults(&packet);
    packet.flags |= ZZ9K_MGL_LIGHTING_LOCAL_VIEWER;
    packet.material[0].specular[0] = 1.0f;
    packet.material[0].shininess = 32.0f;
    packet.light[0].enabled = 1U;
    packet.light[0].position[2] = 1.0f;
    packet.light[0].specular[1] = 1.0f;
    minigl_lighting_reset();
    assert(minigl_lighting_configure(&packet));
    minigl_lighting_shade(origin, (const float[]){ 0.0f, 0.0f, 1.0f },
                          0U, &front, NULL);
    assert(front == 0x000000ffU); /* Red material and green light do not overlap. */

    packet.light[0].specular[1] = 0.0f;
    packet.light[0].specular[0] = 1.0f;
    assert(minigl_lighting_configure(&packet));
    minigl_lighting_shade(origin, (const float[]){ 0.0f, 0.0f, 1.0f },
                          0U, &front, NULL);
    assert(front == 0xff0000ffU); /* A light-state change restores red specular. */

    packet.light[0].specular[0] = 0.0f;
    packet.light[0].specular[1] = 1.0f;
    packet.flags |= ZZ9K_MGL_LIGHTING_COLOR_MATERIAL;
    packet.color_material_face = GL_FRONT;
    packet.color_material_mode = 0x1202U; /* GL_SPECULAR */
    assert(minigl_lighting_configure(&packet));
    minigl_lighting_shade(origin, (const float[]){ 0.0f, 0.0f, 1.0f },
                          0x00ff00ffU, &front, NULL);
    assert(front == 0x00ff00ffU); /* Per-vertex color overrides the red material. */
}

/* The wire v9 lighting equation, one light after another. */
static void reference_lighting(const mw_state *s, const float eye[3], const float normal[3],
                               const float vertex_color[4], int back, float color[4], float shine[3])
{
    const mw_material_param *m = &s->materials[back];
    const int tracked = s->color_material_enabled &&
        (s->color_material_face == 0x0408U || s->color_material_face == (back ? 0x0405U : GL_FRONT));
    const uint32_t mode = tracked ? s->color_material_mode : 0U;
    const float *ambient = mode == 0x1200U || mode == GL_AMBIENT_AND_DIFFUSE ? vertex_color : m->ambient;
    const float *diffuse = mode == 0x1201U || mode == GL_AMBIENT_AND_DIFFUSE ? vertex_color : m->diffuse;
    const float *specular = mode == 0x1202U ? vertex_color : m->specular;
    const float *emission = mode == 0x1600U ? vertex_color : m->emission;
    float viewer[3] = { 0.0f, 0.0f, 1.0f };
    unsigned i, k;

    if (s->light_model_local_viewer) {
        float length = sqrtf(eye[0] * eye[0] + eye[1] * eye[1] + eye[2] * eye[2]);

        for (k = 0U; k < 3U; ++k)
            viewer[k] = -eye[k] / length;
    }
    for (k = 0U; k < 3U; ++k) {
        color[k] = emission[k] + s->light_model_ambient[k] * ambient[k];
        shine[k] = 0.0f;
    }
    color[3] = diffuse[3];
    for (i = 0U; i < 8U; ++i) {
        const mw_light_param *light = &s->lights[i];
        const int positional = light->position[3] != 0.0f;
        float to[3], half[3], distance, scale = 1.0f, facing, highlight = 0.0f;

        if (!light->enabled) continue;
        for (k = 0U; k < 3U; ++k)
            to[k] = light->position[k] - (positional ? eye[k] : 0.0f);
        distance = sqrtf(to[0] * to[0] + to[1] * to[1] + to[2] * to[2]);
        for (k = 0U; k < 3U; ++k)
            to[k] /= distance;
        if (positional) {
            scale = 1.0f / (light->constant + distance * light->linear +
                            distance * distance * light->quadratic);
            if (light->spot_cutoff < 180.0f) {
                const float *d = light->spot_direction;
                float length = sqrtf(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
                float cone = -(to[0] * d[0] + to[1] * d[1] + to[2] * d[2]) / length;

                if (cone < cosf(light->spot_cutoff * 3.14159265358979323846f / 180.0f))
                    continue;
                if (light->spot_exponent > 0.0f)
                    scale *= powf(cone, light->spot_exponent);
            }
        }
        facing = normal[0] * to[0] + normal[1] * to[1] + normal[2] * to[2];
        if (facing > 0.0f) {
            float length;

            for (k = 0U; k < 3U; ++k)
                half[k] = to[k] + viewer[k];
            length = sqrtf(half[0] * half[0] + half[1] * half[1] + half[2] * half[2]);
            highlight = (normal[0] * half[0] + normal[1] * half[1] + normal[2] * half[2]) / length;
            highlight = m->shininess <= 0.0f ? 1.0f :
                        highlight > 0.0f ? fminf(powf(highlight, m->shininess), 1e15f) : 0.0f;
        } else {
            facing = 0.0f;
        }
        for (k = 0U; k < 3U; ++k) {
            color[k] += scale * (light->ambient[k] * ambient[k] + facing * light->diffuse[k] * diffuse[k]);
            shine[k] += scale * highlight * light->specular[k] * specular[k];
        }
    }
}

static uint32_t random_state = 1U;

static float random_float(float low, float high)
{
    random_state = random_state * 1664525U + 1013904223U;
    return low + (high - low) * (float)(random_state >> 8) / 16777216.0f;
}

static int one_in(unsigned n)
{
    return random_float(0.0f, (float)n) < 1.0f;
}

static void random_color(float color[4], float top)
{
    for (unsigned k = 0U; k < 4U; ++k)
        color[k] = one_in(4U) ? 0.0f : random_float(0.0f, top);
}

/* Returns 1 when the colours differ, and refuses more than one step. */
static int near_color(uint32_t actual, const float expected[3])
{
    int differs = 0;

    for (unsigned k = 0U; k < 3U; ++k) {
        float value = expected[k] < 0.0f ? 0.0f : expected[k] > 1.0f ? 1.0f : expected[k];
        int step = (int)((actual >> (24U - 8U * k)) & 255U) - (int)(value * 255.0f + 0.5f);

        assert(step >= -1 && step <= 1);
        differs |= step != 0;
    }
    return differs;
}

/* Random lights in every combination. The lights are evaluated four at a
 * time, so the number of enabled ones and their order matter. */
static void test_wire_lighting_matches_the_equation(void)
{
    static const uint32_t faces[] = { GL_FRONT, 0x0405U, 0x0408U };
    static const uint32_t modes[] = { 0x1200U, 0x1201U, 0x1202U, 0x1600U, GL_AMBIENT_AND_DIFFUSE };
    static mw_state s;
    unsigned draw, i, k, different = 0U;

    for (draw = 0U; draw < 40000U; ++draw) {
        float eye[4], normal[3], vertex_color[4], color[2][4], shine[2][3], length = 0.0f;
        uint32_t actual[2], actual_shine[2];

        memset(&s, 0, sizeof(s));
        s.lighting_enabled = 1U;
        s.normalize_enabled = (uint8_t)one_in(2U);
        s.light_model_local_viewer = (uint8_t)one_in(2U);
        s.light_model_two_side = (uint8_t)one_in(2U);
        s.separate_specular = (uint8_t)one_in(2U);
        s.color_material_enabled = (uint8_t)one_in(2U);
        s.color_material_face = faces[(unsigned)random_float(0.0f, 2.99f)];
        s.color_material_mode = modes[(unsigned)random_float(0.0f, 4.99f)];
        random_color(s.light_model_ambient, 0.3f);
        for (i = 0U; i < 2U; ++i) {
            random_color(s.materials[i].ambient, 1.0f);
            random_color(s.materials[i].diffuse, 1.0f);
            random_color(s.materials[i].specular, 1.0f);
            random_color(s.materials[i].emission, 0.2f);
            s.materials[i].shininess = one_in(5U) ? 0.0f : one_in(2U) ? random_float(0.1f, 128.0f) :
                                       (float)(int)random_float(1.0f, 128.99f);
        }
        for (i = 0U; i < 8U; ++i) {
            mw_light_param *light = &s.lights[i];

            light->enabled = (uint8_t)one_in(2U);
            random_color(light->ambient, 0.2f);
            random_color(light->diffuse, 0.6f);
            random_color(light->specular, 0.8f);
            for (k = 0U; k < 3U; ++k) {
                light->position[k] = random_float(-5.0f, 5.0f);
                light->spot_direction[k] = random_float(-1.0f, 1.0f);
            }
            light->position[3] = one_in(2U) ? 0.0f : 1.0f;
            light->spot_cutoff = one_in(2U) ? 180.0f : random_float(5.0f, 90.0f);
            light->spot_exponent = one_in(2U) ? 0.0f : random_float(0.0f, 20.0f);
            light->constant = random_float(0.3f, 1.5f);
            light->linear = one_in(2U) ? 0.0f : random_float(0.0f, 0.5f);
            light->quadratic = one_in(2U) ? 0.0f : random_float(0.0f, 0.5f);
        }
        for (k = 0U; k < 3U; ++k) {
            eye[k] = random_float(-4.0f, 4.0f);
            normal[k] = random_float(-1.0f, 1.0f);
            length += normal[k] * normal[k];
        }
        eye[3] = 1.0f;
        length = sqrtf(length);
        if (!s.normalize_enabled)
            length /= random_float(0.2f, 2.5f); /* used as it is */
        for (k = 0U; k < 3U; ++k)
            normal[k] /= length;
        random_color(vertex_color, 1.0f);

        minigl_lighting_configure_wire_v9(&s);
        minigl_lighting_shade_wire_v9_separate(eye, normal, vertex_color, &actual[0], &actual[1],
                                               &actual_shine[0], &actual_shine[1]);
        reference_lighting(&s, eye, normal, vertex_color, 0, color[0], shine[0]);
        if (s.light_model_two_side) {
            for (k = 0U; k < 3U; ++k)
                normal[k] = -normal[k];
            reference_lighting(&s, eye, normal, vertex_color, 1, color[1], shine[1]);
        } else {
            memcpy(color[1], color[0], sizeof(color[1]));
            memcpy(shine[1], shine[0], sizeof(shine[1]));
        }
        for (i = 0U; i < 2U; ++i) {
            if (!s.separate_specular)
                for (k = 0U; k < 3U; ++k) {
                    color[i][k] += shine[i][k];
                    shine[i][k] = 0.0f;
                }
            different += (unsigned)near_color(actual[i], color[i]);
            different += (unsigned)near_color(actual_shine[i], shine[i]);
        }
    }
    minigl_lighting_reset();
    printf("wire lighting: %u of %u colours differ by one step\n", different, 4U * draw);
    assert(different < draw / 100U);
}

int main(void)
{
    assert(!minigl_lighting_configure(NULL));
    minigl_lighting_reset();
    assert(!minigl_lighting_enabled());
    test_disabled_preserves_raster_color();
    test_directional_facing_and_away();
    test_inverse_transpose_and_rescale();
    test_all_eight_lights_accumulate();
    test_spotlight_attenuation_and_shininess();
    test_two_sided_and_color_material();
    test_global_ambient_emission_and_alpha();
    test_local_viewer_specular();
    test_homogeneous_point_positions();
    test_specular_channel_support_and_color_material();
    test_wire_lighting_matches_the_equation();
    puts("minigl lighting tests passed");
    return 0;
}
