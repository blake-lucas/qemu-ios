/* The GL thread's vCPU-side mirror follows queued glBindVertexArrayOES: a VAO's arrays and element buffer come back
 * when it is bound again, and a VAO the mirror has no copy of leaves the arrays unknown (draws then wait for the
 * bridge).
 *
 * Bounce the Bunny (Unity 3.3, GitHub issue 66) keeps each mesh's index buffer in its VAO. The bind was queued but
 * not mirrored, so after binding a mesh VAO the mirror still said "no element buffer", read the draw's index offset
 * (0xfee) as a guest pointer, and the fault killed the game at its title screen.
 *
 * SLICE hw/arm/gles-host-queue.c.inc range /* A VAO's share | static struct {
 * SLICE hw/arm/gles-host-queue.c.inc fn glq_vao_save glq_mirror_vao glq_mirror_note
 * PKG glib-2.0
 */
#include <assert.h>
#include <glib.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#define GLES_MAX_TEXUNITS 8u
#define GLES_MAX_ATTRIBS 16u
#define GL_VERTEX_ARRAY 0x8074
#define GL_NORMAL_ARRAY 0x8075
#define GL_COLOR_ARRAY 0x8076
#define GL_TEXTURE_COORD_ARRAY 0x8078
#define GL_POINT_SIZE_ARRAY_OES 0x8B9C
#define GL_TEXTURE0 0x84C0
#define GLES_ELEMENT_ARRAY_BUFFER 0x8893
#define GLES_ARRAY_BUFFER 0x8892
enum {
    GLES_SLOT_ENABLE_CLIENT_STATE = 1, GLES_SLOT_DISABLE_CLIENT_STATE, GLES_SLOT_VERTEX_POINTER,
    GLES_SLOT_COLOR_POINTER, GLES_SLOT_TEXCOORD_POINTER, GLES_SLOT_NORMAL_POINTER, GLES_SLOT_POINT_SIZE_POINTER_OES,
    GLES_SLOT_CLIENT_ACTIVE_TEXTURE, GLES_ID_glBindBuffer, GLES_ID_glUseProgram, GLES_ID_glVertexAttribPointer,
    GLES_ID_glEnableVertexAttribArray, GLES_ID_glDisableVertexAttribArray, GLES_ID_glBindVertexArrayOES,
};
typedef struct {        /* gles-host-queue.c.inc's GlqArray (the run.sh range can't start at an anonymous struct) */
    bool enabled, vbo;
    uint32_t size, type, stride, ptr;
} GlqArray;
#include "slice.h"

static GlqMirror m;

static void note(uint32_t slot, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3, uint32_t a4, uint32_t a5)
{
    const uint32_t a[] = { a0, a1, a2, a3, a4, a5 };

    glq_mirror_note(&m, slot, a);
}

/* Mesh VAO `name`, freshly bound: element buffer and attribute 0 in buffers, as Unity sets them up. */
static void set_up_mesh(void)
{
    note(GLES_ID_glBindBuffer, GLES_ARRAY_BUFFER, 3, 0, 0, 0, 0);
    note(GLES_ID_glVertexAttribPointer, 0, 3, 0x1406, 0, 32, 0);
    note(GLES_ID_glEnableVertexAttribArray, 0, 0, 0, 0, 0, 0);
    note(GLES_ID_glBindBuffer, GLES_ELEMENT_ARRAY_BUFFER, 34, 0, 0, 0, 0);
    note(GLES_ID_glBindBuffer, GLES_ARRAY_BUFFER, 0, 0, 0, 0, 0);   /* not VAO state */
}

int main(void)
{
    /* The default VAO: a client-memory attribute and no element buffer (the UI pass). */
    note(GLES_ID_glUseProgram, 10, 0, 0, 0, 0, 0);
    note(GLES_ID_glVertexAttribPointer, 0, 2, 0x1406, 0, 16, 0x2000);
    note(GLES_ID_glEnableVertexAttribArray, 0, 0, 0, 0, 0, 0);
    assert(m.vao == 0 && !m.vao_unknown && !m.element_bound && m.attr[0].ptr == 0x2000 && !m.attr[0].vbo);

    /* A VAO the mirror never saw: unknown until a sync call refreshes. Its setup is noted all the same. */
    note(GLES_ID_glBindVertexArrayOES, 5, 0, 0, 0, 0, 0);
    assert(m.vao == 5 && m.vao_unknown);
    /* What glq_mirror_refresh does after the sync draw: the bridge's arrays (mesh VAO 5's) are the truth. */
    m.vao_unknown = false;
    set_up_mesh();
    assert(m.element_bound && m.attr[0].vbo && m.attr[0].enabled);

    /* Back to the default VAO: its client attribute and no element buffer. */
    note(GLES_ID_glBindVertexArrayOES, 0, 0, 0, 0, 0, 0);
    assert(m.vao == 0 && !m.vao_unknown && !m.element_bound && !m.attr[0].vbo && m.attr[0].ptr == 0x2000);

    /* The mesh again: the bug's case. The element buffer is bound and attribute 0 is in a buffer, so the draw's
     * index offset is never read as a guest pointer. */
    note(GLES_ID_glBindVertexArrayOES, 5, 0, 0, 0, 0, 0);
    assert(m.vao == 5 && !m.vao_unknown && m.element_bound && m.attr[0].vbo && m.attr[0].ptr == 0);
    assert(!m.array_bound);     /* GL_ARRAY_BUFFER is context state: what the last bind left */

    /* A change made while bound stays with that VAO. */
    note(GLES_ID_glBindBuffer, GLES_ELEMENT_ARRAY_BUFFER, 0, 0, 0, 0, 0);
    note(GLES_ID_glBindVertexArrayOES, 0, 0, 0, 0, 0, 0);
    note(GLES_ID_glBindVertexArrayOES, 5, 0, 0, 0, 0, 0);
    assert(!m.element_bound && m.attr[0].vbo);

    /* Binding the bound VAO changes nothing. */
    note(GLES_ID_glBindVertexArrayOES, 5, 0, 0, 0, 0, 0);
    assert(m.vao == 5 && !m.vao_unknown && !m.element_bound);

    /* Leaving an unknown VAO keeps no copy of it: the arrays the mirror had then were guesses. */
    note(GLES_ID_glBindVertexArrayOES, 9, 0, 0, 0, 0, 0);
    assert(m.vao_unknown);
    note(GLES_ID_glBindVertexArrayOES, 5, 0, 0, 0, 0, 0);
    assert(!m.vao_unknown && m.attr[0].vbo);
    note(GLES_ID_glBindVertexArrayOES, 9, 0, 0, 0, 0, 0);
    assert(m.vao_unknown);

    /* ES 1.1 client arrays are VAO state too. */
    m.vao_unknown = false;     /* refreshed: VAO 9 is empty */
    memset(&m.vertex, 0, sizeof(m.vertex));
    note(GLES_SLOT_VERTEX_POINTER, 2, 0x1406, 8, 0x4000, 0, 0);
    note(GLES_SLOT_ENABLE_CLIENT_STATE, GL_VERTEX_ARRAY, 0, 0, 0, 0, 0);
    note(GLES_ID_glBindVertexArrayOES, 0, 0, 0, 0, 0, 0);
    assert(!m.vertex.enabled);
    note(GLES_ID_glBindVertexArrayOES, 9, 0, 0, 0, 0, 0);
    assert(m.vertex.enabled && m.vertex.ptr == 0x4000);

    g_hash_table_destroy(m.vaos);
    return 0;
}
