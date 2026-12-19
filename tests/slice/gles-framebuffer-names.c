/* A new framebuffer gets the lowest name free in its context, as on the device, not the driver's number.
 *
 * Fishing Kings (GitHub issue 35, iPhone 4) deletes its screen framebuffer 1 and generates the new one when its view
 * is laid out again, and its fisher-pick screen binds the 1 it read at launch. Mesa numbered the new one 3, so that
 * screen bound a deleted name, an empty framebuffer, and drew flat teal. Names the driver holds, names standing for
 * the drawable and names with recorded attachments are in use; each name handed out is bound once (which creates it)
 * and the previous binding is restored.
 *
 * SLICE hw/arm/gles-host.c define GLES_PRIVATE_NAME
 * SLICE hw/arm/gles-host.c fn gles_guest_gen_framebuffers
 * PKG glib-2.0
 */
#include <assert.h>
#include <glib.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

typedef unsigned int GLuint;
typedef int GLint;
typedef int GLsizei;
typedef unsigned int GLenum;
typedef unsigned char GLboolean;
#define GL_FRAMEBUFFER_EXT 0x8D40
#define GL_FRAMEBUFFER_BINDING_EXT 0x8CA6

static struct {
    GHashTable *fbo_drawable, *fb_attach;
} gh;

/* The driver's framebuffer namespace: which names exist, and what is bound. */
static bool exists[64];
static GLuint host_bound;
static unsigned refusals;

static void glGetIntegerv(GLenum pname, GLint *v) {
    assert(pname == GL_FRAMEBUFFER_BINDING_EXT);
    *v = (GLint)host_bound;
}
static void glDeleteFramebuffersEXT(GLsizei n, const GLuint *ids) {
    for (GLsizei i = 0; i < n; i++) {
        if (ids[i] < 64)
            exists[ids[i]] = false;
    }
}
static GLboolean glIsFramebufferEXT(GLuint name) { return name < 64 && exists[name]; }
static void glBindFramebufferEXT(GLenum target, GLuint name) {
    assert(target == GL_FRAMEBUFFER_EXT);
    if (name && name < 64)
        exists[name] = true; /* binding a name creates it */
    host_bound = name;
}
static bool gles_refuse(const char *what) {
    (void)what;
    refusals++;
    return true;
}

#include "slice.h"

/* What a driver like Mesa does: the next name past the highest one in use. */
static void driver_gen(GLuint *ids, unsigned n) {
    GLuint high = 0;

    for (GLuint i = 1; i < 64; i++) {
        if (exists[i])
            high = i;
    }
    for (unsigned i = 0; i < n; i++) {
        ids[i] = ++high;
        exists[high] = true; /* the driver reserves its names */
    }
}

int main(void) {
    GLuint ids[2];

    gh.fbo_drawable = g_hash_table_new(g_direct_hash, g_direct_equal);
    gh.fb_attach = g_hash_table_new(g_direct_hash, g_direct_equal);

    /* Launch: the screen framebuffer 1, then an offscreen 2. */
    driver_gen(ids, 1);
    gles_guest_gen_framebuffers(ids, 1);
    assert(ids[0] == 1 && exists[1] && host_bound == 0);
    driver_gen(ids, 1);
    gles_guest_gen_framebuffers(ids, 1);
    assert(ids[0] == 2);

    /* The view laid out again: 1 deleted, the next one is 1 again, not the driver's 3. */
    host_bound = 2;
    exists[1] = false;
    driver_gen(ids, 1);
    assert(ids[0] == 3);
    gles_guest_gen_framebuffers(ids, 1);
    assert(ids[0] == 1 && !exists[3] && host_bound == 2);

    /* Two at once skip names in use: one standing for the drawable (4, never bound on the host), one with recorded
     * attachments (5); each is created, so a later generate skips it before the guest binds it. */
    g_hash_table_add(gh.fbo_drawable, GUINT_TO_POINTER(4));
    g_hash_table_add(gh.fb_attach, GUINT_TO_POINTER(5));
    exists[3] = false;
    driver_gen(ids, 2);
    gles_guest_gen_framebuffers(ids, 2);
    assert(ids[0] == 3 && ids[1] == 6 && exists[3] && exists[6] && host_bound == 2);
    driver_gen(ids, 1);
    gles_guest_gen_framebuffers(ids, 1);
    assert(ids[0] == 7 && refusals == 0);

    puts("PASS: a new framebuffer gets the lowest free name, as on the device");
    return 0;
}
