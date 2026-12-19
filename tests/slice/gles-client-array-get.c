/* glGet on an ES 1.1 client array's size, type and stride, and on the client-active unit, answers the guest's own
 * state, not the host's, which with the array cache holds the last draw's copy (often a widened float one).
 *
 * Irrlicht's forceCommitToVRAM (Fishing Kings, GitHub issue 35) saves the vertex and texture-coordinate pointers
 * with glGetPointerv and their layouts with glGet, draws one point, and restores them; a host answer would restore
 * the guest's pointer under another layout. An array never pointed reads GL's initial 4 / GL_FLOAT / 0.
 *
 * SLICE hw/arm/gles-host.c fn gles_client_array_get
 */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
typedef int GLint;
#define GL_FLOAT 0x1406
#define GL_FIXED 0x140C
#define GL_SHORT 0x1402
#define GL_UNSIGNED_BYTE 0x1401
#define GL_TEXTURE0 0x84C0
#define GL_CLIENT_ACTIVE_TEXTURE 0x84E1
#define GL_VERTEX_ARRAY_SIZE 0x807A
#define GL_VERTEX_ARRAY_TYPE 0x807B
#define GL_VERTEX_ARRAY_STRIDE 0x807C
#define GL_NORMAL_ARRAY_TYPE 0x807E
#define GL_NORMAL_ARRAY_STRIDE 0x807F
#define GL_COLOR_ARRAY_SIZE 0x8081
#define GL_COLOR_ARRAY_TYPE 0x8082
#define GL_COLOR_ARRAY_STRIDE 0x8083
#define GL_TEXTURE_COORD_ARRAY_SIZE 0x8088
#define GL_TEXTURE_COORD_ARRAY_TYPE 0x8089
#define GL_TEXTURE_COORD_ARRAY_STRIDE 0x808A
#define GL_BLEND_SRC 0x0BE1
typedef struct {
    uint32_t size, type, stride;
} GLESArray;
static struct {
    GLESArray vertex, color, normal, texcoord[4];
    unsigned client_active_unit;
} gh;
#include "slice.h"

static GLint get(uint32_t pname) {
    GLint v = -1;

    assert(gles_client_array_get(pname, &v));
    return v;
}

int main(void) {
    GLint v = 7;

    /* A new context: GL's initial layouts (the normal array's size is preset to 3, as gles-host.c does). */
    gh.normal.size = 3;
    assert(get(GL_VERTEX_ARRAY_SIZE) == 4 && get(GL_VERTEX_ARRAY_TYPE) == GL_FLOAT && get(GL_VERTEX_ARRAY_STRIDE) == 0);
    assert(get(GL_COLOR_ARRAY_SIZE) == 4 && get(GL_COLOR_ARRAY_TYPE) == GL_FLOAT);
    assert(get(GL_NORMAL_ARRAY_TYPE) == GL_FLOAT && get(GL_NORMAL_ARRAY_STRIDE) == 0);
    assert(get(GL_TEXTURE_COORD_ARRAY_SIZE) == 4 && get(GL_TEXTURE_COORD_ARRAY_TYPE) == GL_FLOAT);
    assert(get(GL_CLIENT_ACTIVE_TEXTURE) == GL_TEXTURE0);

    /* What the guest set, GL_FIXED included (the host would say GL_FLOAT, stride 0, for its widened copy). */
    gh.vertex = (GLESArray){3, GL_FIXED, 24};
    gh.color = (GLESArray){4, GL_UNSIGNED_BYTE, 24};
    gh.normal.type = GL_SHORT;
    gh.normal.stride = 8;
    assert(get(GL_VERTEX_ARRAY_SIZE) == 3 && get(GL_VERTEX_ARRAY_TYPE) == GL_FIXED &&
           get(GL_VERTEX_ARRAY_STRIDE) == 24);
    assert(get(GL_COLOR_ARRAY_SIZE) == 4 && get(GL_COLOR_ARRAY_TYPE) == GL_UNSIGNED_BYTE &&
           get(GL_COLOR_ARRAY_STRIDE) == 24);
    assert(get(GL_NORMAL_ARRAY_TYPE) == GL_SHORT && get(GL_NORMAL_ARRAY_STRIDE) == 8);

    /* Texture coordinates answer for the client-active unit alone. */
    gh.texcoord[1] = (GLESArray){2, GL_SHORT, 4};
    assert(get(GL_TEXTURE_COORD_ARRAY_SIZE) == 4);
    gh.client_active_unit = 1;
    assert(get(GL_TEXTURE_COORD_ARRAY_SIZE) == 2 && get(GL_TEXTURE_COORD_ARRAY_TYPE) == GL_SHORT &&
           get(GL_TEXTURE_COORD_ARRAY_STRIDE) == 4);
    assert(get(GL_CLIENT_ACTIVE_TEXTURE) == GL_TEXTURE0 + 1);

    /* Anything else is the host's to answer, and the answer is left alone. */
    assert(!gles_client_array_get(GL_BLEND_SRC, &v) && v == 7);

    puts("PASS: glGet on a client array's layout reads the guest's state");
    return 0;
}
