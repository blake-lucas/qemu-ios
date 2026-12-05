/* gles_glsl_layout_locations and gles_bind_layout_locations, the half of the EXT_separate_shader_objects handling
 * every host runs: iOS 10's GLSL ES 1.00 vertex shaders put layout(location = N) on attributes (the Siri waveform
 * shader), which desktop GLSL 1.20, ANGLE and Mesa's ES compiler refuse ("'layout' : syntax error"; "shader input
 * explicit location requires GLSL ES 3.00"). The text keeps each location in a comment and loses the #extension
 * line, line numbers kept; the bind before the link puts each attribute at its location. ES 3 shaders are left as
 * they are. With a file argument the test prints that file rewritten instead, to feed a real compiler.
 *
 * SLICE hw/arm/gles-host.c fn gles_glsl_layout_locations gles_bind_layout_locations
 * PKG glib-2.0
 */
#include <assert.h>
#include <glib.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
typedef unsigned GLuint, GLenum;
typedef int GLint, GLsizei;
typedef char GLchar;
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define GL_SHADER_TYPE 0x8B4F
#define GL_VERTEX_SHADER 0x8B31
#define GL_FRAGMENT_SHADER 0x8B30
#define GL_SHADER_SOURCE_LENGTH 0x8B88
#define GLES_MAX_ATTRIBS 16u
#define GLES_MAX_STRING (256 * 1024)

/* GL, as far as the bind calls it: shader 1 is the vertex shader, 2 the fragment shader. */
static const char *vertex_text;
static int bound[GLES_MAX_ATTRIBS];
static char bound_name[GLES_MAX_ATTRIBS][32];
static void glGetAttachedShaders(GLuint p, GLsizei max, GLsizei *count, GLuint *sh)
{
    (void)p; assert(max >= 2); sh[0] = 1; sh[1] = 2; *count = 2;
}
static void glGetShaderiv(GLuint sh, GLenum pname, GLint *v)
{
    if (pname == GL_SHADER_TYPE) *v = sh == 1 ? GL_VERTEX_SHADER : GL_FRAGMENT_SHADER;
    else if (pname == GL_SHADER_SOURCE_LENGTH) *v = sh == 1 ? (GLint)strlen(vertex_text) + 1 : 0;
}
static void glGetShaderSource(GLuint sh, GLsizei n, GLsizei *len, GLchar *out)
{
    (void)len; assert(sh == 1); g_strlcpy(out, vertex_text, n);
}
static void glBindAttribLocation(GLuint p, GLuint loc, const GLchar *name)
{
    (void)p; assert(loc < GLES_MAX_ATTRIBS); bound[loc]++; g_strlcpy(bound_name[loc], name, sizeof(bound_name[loc]));
}
#include "slice.h"

static unsigned lines(const char *s)
{
    unsigned n = 0;
    for (; *s; s++) n += *s == '\n';
    return n;
}

static char *rewrite(const char *src)
{
    GString *s = g_string_new(src);
    gles_glsl_layout_locations(s);
    return g_string_free(s, false);
}

int main(int argc, char **argv)
{
    if (argc > 1) {
        g_autofree char *text = NULL;
        assert(g_file_get_contents(argv[1], &text, NULL, NULL));
        g_autofree char *out = rewrite(text);
        fputs(out, stdout);
        return 0;
    }
    static const char siri[] =
        "#extension GL_EXT_separate_shader_objects : enable\n"
        "precision highp float;\n"
        "layout(location = 0) attribute vec4 in_Polar;\n"
        "layout(location=2) attribute highp vec4 in_Color;\n"
        "attribute layout( location = 4 ) mediump vec4 in_Extra;\n"
        "attribute vec4 in_Plain;\n"
        "varying mediump vec4 v_Color;\n"
        "void main(void) { gl_Position = vec4(in_Polar.xy, 0.0, 1.0); v_Color = in_Color + in_Extra + in_Plain; }\n";
    g_autofree char *out = rewrite(siri);
    assert(lines(out) == lines(siri));
    assert(!strstr(out, "layout") && !strstr(out, "separate_shader_objects"));
    assert(strstr(out, "/*qemu_loc=0*/ attribute vec4 in_Polar;"));
    assert(strstr(out, "/*qemu_loc=2*/ attribute highp vec4 in_Color;"));
    assert(strstr(out, "attribute /*qemu_loc=4*/ mediump vec4 in_Extra;"));
    vertex_text = out;
    gles_bind_layout_locations(7);
    assert(bound[0] == 1 && !strcmp(bound_name[0], "in_Polar"));
    assert(bound[2] == 1 && !strcmp(bound_name[2], "in_Color"));
    assert(bound[4] == 1 && !strcmp(bound_name[4], "in_Extra"));
    for (unsigned i = 0; i < GLES_MAX_ATTRIBS; i++) assert(bound[i] == (i == 0 || i == 2 || i == 4));

    /* No layout, or an ES 3 shader: as it was. */
    static const char plain[] = "#extension GL_OES_standard_derivatives : enable\nattribute vec4 p;\n"
                                "void main() { gl_Position = p; }\n";
    static const char es3[] = "#version 300 es\nlayout(location = 1) in vec4 p;\nvoid main() { gl_Position = p; }\n";
    g_autofree char *a = rewrite(plain), *b = rewrite(es3);
    assert(!strcmp(a, plain) && !strcmp(b, es3));
    /* The #extension alone (`: require` fails on Adreno, which doesn't list it): blanked, the rest as it was. */
    static const char req[] = "#extension GL_EXT_separate_shader_objects : require\nattribute vec4 p;\n"
                              "void main() { gl_Position = p; }\n";
    g_autofree char *c = rewrite(req);
    assert(!strcmp(c, req + strlen("#extension GL_EXT_separate_shader_objects : require")));
    puts("PASS: ES 1.00 attribute layout(location) kept as comments, #extension blanked (also alone), locations bound; ES 3 untouched");
    return 0;
}
