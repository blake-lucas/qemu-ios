/* PVRTC immutable storage uses decoded host images and retains the guest format
 * and dimensions needed by glCompressedTexSubImage2D replacements.
 *
 * SLICE:types hw/arm/gles-host.c range } GLESSurface; | typedef struct {\n#if
 * SLICE hw/arm/gles-host.c define (PVRTC_.*|GLES_MAX_TEX_BYTES)
 * SLICE hw/arm/gles-host.c fn gles_pvrtc_named_texture gles_pvrtc_texture gles_immutable_texture gles_texture_begin gles_texture_end gles_tex_storage_2d
 * PKG glib-2.0
 */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <glib.h>

typedef uint32_t GLenum;
typedef int GLint;
typedef int GLsizei;
typedef uint8_t GLboolean;

#define GL_NO_ERROR 0
#define GL_INVALID_ENUM 0x0500
#define GL_INVALID_VALUE 0x0501
#define GL_INVALID_OPERATION 0x0502
#define GL_OUT_OF_MEMORY 0x0505
#define GL_TEXTURE_2D 0x0DE1
#define GL_TEXTURE_CUBE_MAP 0x8513
#define GL_TEXTURE_CUBE_MAP_POSITIVE_X 0x8515
#define GL_TEXTURE_CUBE_MAP_NEGATIVE_Z 0x851A
#define GL_TEXTURE_BINDING_2D 0x8069
#define GL_TEXTURE_BINDING_CUBE_MAP 0x8514
#define GL_TEXTURE_MAX_LEVEL 0x813D
#define GL_UNSIGNED_BYTE 0x1401
#define GL_UNSIGNED_SHORT_4_4_4_4 0x8033
#define GL_UNSIGNED_SHORT_5_5_5_1 0x8034
#define GL_UNSIGNED_SHORT_5_6_5 0x8363
#define GL_UNSIGNED_INT_24_8 0x84FA
#define GL_DEPTH_STENCIL 0x84F9
#define GL_FLOAT 0x1406
#define GL_ALPHA 0x1906
#define GL_RGB 0x1907
#define GL_RGBA 0x1908
#define GL_LUMINANCE 0x1909
#define GL_LUMINANCE_ALPHA 0x190A
#define GL_RED 0x1903
#define GL_RG 0x8227
#define GL_BGRA 0x80E1
#define GL_RGB8 0x8051
#define GL_RGBA8 0x8058

#define QEMU_BUILD_BUG_ON(x)
typedef struct { int unused;
#include "types.h"

static struct {
    GHashTable *pvrtc;
    GLESPVRTC default_pvrtc;
    GLenum error;
} gh;
static struct {
    GHashTable *table;
    gpointer key;
    uint64_t old;
} gles_tex_charge;
static GLint bound = 1;
static GLenum host_error;
static unsigned allocations;
static GLenum host_internal[13], host_format[13], host_type[13];
static GLsizei host_width[13], host_height[13];
static uint64_t charged[13];
static int64_t charge_budget = -1;
static GLint max_level = -1;

static GLenum glGetError(void)
{
    GLenum error = host_error;
    host_error = GL_NO_ERROR;
    return error;
}
static void glGetIntegerv(GLenum pname, GLint *value)
{
    assert(pname == GL_TEXTURE_BINDING_2D || pname == GL_TEXTURE_BINDING_CUBE_MAP);
    *value = bound;
}
static void glTexImage2D(GLenum target, GLint level, GLint internal, GLsizei width,
                         GLsizei height, GLint border, GLenum format, GLenum type,
                         const void *pixels)
{
    assert((target == GL_TEXTURE_2D || (target >= GL_TEXTURE_CUBE_MAP_POSITIVE_X &&
            target <= GL_TEXTURE_CUBE_MAP_NEGATIVE_Z)) && level >= 0 && level < 13 && !border && !pixels);
    allocations++;
    host_internal[level] = internal;
    host_format[level] = format;
    host_type[level] = type;
    host_width[level] = width;
    host_height[level] = height;
}
static void glTexParameteri(GLenum target, GLenum pname, GLint value)
{
    assert((target == GL_TEXTURE_2D || target == GL_TEXTURE_CUBE_MAP) && pname == GL_TEXTURE_MAX_LEVEL);
    max_level = value;
}
static int64_t gles_reject(GLenum error)
{
    if (!gh.error) gh.error = error;
    return -1;
}
static bool gles_refuse(const char *format, ...)
{
    return true;
}
static bool gles_charge(GHashTable *table, gpointer key, uint64_t bytes, uint64_t *old)
{
    return true;
}
static bool gles_charge_texture(uint32_t target, uint32_t level, uint64_t bytes)
{
    charged[level] = bytes;
    gles_tex_charge.table = NULL;
    return charge_budget < 0 || bytes <= (uint64_t)charge_budget;
}
static void gles_surface_forget(GLenum target)
{
}
static GLenum gles_host_type(GLenum type)
{
    return type;
}

#include "slice.h"

int main(void)
{
    static const GLenum formats[] = {
        PVRTC_RGB_4BPP, PVRTC_RGB_2BPP, PVRTC_RGBA_4BPP, PVRTC_RGBA_2BPP,
    };
    for (unsigned i = 0; i < G_N_ELEMENTS(formats); i++) {
        bound = i + 1;
        allocations = 0;
        max_level = -1;
        memset(host_width, 0, sizeof(host_width));
        uint32_t args[] = { GL_TEXTURE_2D, 4, formats[i], 8, 8 };
        assert(gles_tex_storage_2d(args) == 0 && gh.error == GL_NO_ERROR);
        assert(allocations == 4 && max_level == 3);
        GLESPVRTC *texture = gles_pvrtc_texture(false);
        assert(texture && texture->immutable_levels == 4);
        for (unsigned level = 0; level < 4; level++) {
            unsigned width = 8 >> level;
            assert(host_width[level] == (GLsizei)width && host_height[level] == (GLsizei)width);
            assert(host_format[level] == GL_RGBA);
            assert(host_internal[level] == (GLint)((formats[i] == PVRTC_RGB_4BPP || formats[i] == PVRTC_RGB_2BPP) ?
                                                    GL_RGB : GL_RGBA));
            assert(host_type[level] == GL_UNSIGNED_BYTE);
            assert(charged[level] == (uint64_t)width * width * 4);
            assert(texture->levels[level].width == width);
            assert(texture->levels[level].height == width);
            assert(texture->levels[level].format == formats[i]);
        }
    }
    static const GLenum monochrome[][2] = {
        { 0x803c, GL_ALPHA }, { 0x8040, GL_LUMINANCE }, { 0x8045, GL_LUMINANCE_ALPHA },
    };
    for (unsigned i = 0; i < G_N_ELEMENTS(monochrome); i++) {
        bound = 10 + i;
        uint32_t args[] = { GL_TEXTURE_2D, 1, monochrome[i][0], 64, 64 };
        assert(gles_tex_storage_2d(args) == 0 && gh.error == GL_NO_ERROR);
        assert(host_internal[0] == GL_RGBA && host_format[0] == monochrome[i][1]);
        assert(charged[0] == 64 * 64 * 4);
    }
    bound = 14;
    unsigned before_cube = allocations;
    uint32_t cube[] = { GL_TEXTURE_CUBE_MAP, 2, GL_RGBA8, 4, 4 };
    assert(gles_tex_storage_2d(cube) == 0 && gh.error == GL_NO_ERROR);
    assert(allocations == before_cube + 12 && max_level == 1);
    assert(gles_immutable_texture(GL_TEXTURE_CUBE_MAP, false)->immutable_levels == 2);
    assert(gles_tex_storage_2d(cube) == -1 && gh.error == GL_INVALID_OPERATION && allocations == before_cube + 12);
    gh.error = GL_NO_ERROR;
    bound = 16;
    uint32_t pvrtc_cube[] = { GL_TEXTURE_CUBE_MAP, 1, PVRTC_RGB_4BPP, 8, 8 };
    assert(gles_tex_storage_2d(pvrtc_cube) == -1 && gh.error == GL_INVALID_ENUM &&
           allocations == before_cube + 12);
    gh.error = GL_NO_ERROR;
    bound = 15;
    uint32_t depth[] = { GL_TEXTURE_2D, 1, 0x88f0, 64, 64 };
    assert(gles_tex_storage_2d(depth) == 0 && gh.error == GL_NO_ERROR);
    assert(host_internal[0] == 0x88f0 && host_format[0] == GL_DEPTH_STENCIL &&
           host_type[0] == GL_UNSIGNED_INT_24_8 && charged[0] == 64 * 64 * 4);
    charge_budget = 0;
    bound = 20;
    unsigned before = allocations;
    uint32_t refused[] = { GL_TEXTURE_2D, 1, 0x803c, 64, 64 };
    assert(gles_tex_storage_2d(refused) == -1 && gh.error == GL_OUT_OF_MEMORY);
    assert(allocations == before);
    puts("PASS: immutable PVRTC storage allocates decoded levels and retains replacement metadata");
    return 0;
}
