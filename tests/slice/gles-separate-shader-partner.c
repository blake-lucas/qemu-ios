/* The partner shaders of gles-separate-shaders.h: a separable program with one stage (F1 Race Stars builds every
 * shader so, issue 46) links on the host with a partner for the other stage, as ES hosts link no lone stage. Each
 * partner declares its stage's varyings, with the preprocessor lines and precision statements they may need and no
 * #extension; a vertex stage's partner also reads every one, so the linker keeps the attributes behind them. Where an
 * EGL display gives an ES 2 context (Mesa's surfaceless one on Linux, whose ES compiler is as strict as the phones'),
 * each partner is also compiled and linked with its stage (F1's vertex program keeping a_texCoord0), the two stages
 * are linked together, and every shader in the folder SSO_PARTNER_DIR names (the guest's texts, one per file) is
 * linked with its partner. Shader texts go through what the bridge's ES path does to
 * them first: late #extension lines hoisted (F1's come after `precision`), the separate-shader one blanked.
 *
 * SLICE hw/arm/gles-host.c fn gles_glsl_scan gles_glsl_hoist_extensions gles_glsl_layout_locations
 * SLICE hw/arm/gles-separate-shaders.h range static const char gles_sso_mark | /* A uniform value set
 * SLICE hw/arm/gles-separate-shaders.h fn gles_sso_partner
 * PKG glib-2.0 egl glesv2
 */
#include <assert.h>
#include <glib.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include "slice.h"

/* F1 Race Stars' shaders 243 and 245 (programs 244 and 246), as the guest gave them. */
static const char f1_vertex[] =
    "#extension GL_EXT_separate_shader_objects : enable\n"
    "varying highp vec4 xlv_TEXCOORD0;\n"
    "attribute vec4 a_texCoord0;\n"
    "attribute vec3 a_position;\n"
    "uniform highp mat4 g_instanceModel;\n"
    "uniform highp mat4 g_sceneViewProjection;\n"
    "void main ()\n{\n  highp vec4 tmpvar_1;\n  tmpvar_1.w = 1.0;\n  tmpvar_1.xyz = a_position;\n"
    "  xlv_TEXCOORD0 = a_texCoord0;\n  gl_Position = ((tmpvar_1 * g_instanceModel) * g_sceneViewProjection);\n}\n";
static const char f1_fragment[] =
    "precision highp float;\n"
    "#extension GL_EXT_separate_shader_objects : enable\n"
    "varying highp vec4 xlv_TEXCOORD0;\n"
    "uniform highp vec4 m_diffuseColour;\n"
    "uniform sampler2D s_dynamic_texture_0;\n"
    "void main ()\n{\n  lowp vec4 c = texture2D (s_dynamic_texture_0, xlv_TEXCOORD0.xy) * m_diffuseColour;\n"
    "  gl_FragData[0] = c;\n}\n";
/* Varyings behind the preprocessor, two on a line, an invariant one, and a comment. */
static const char tricky[] =
    "#extension GL_OES_standard_derivatives : enable\n"
    "#ifdef GL_ES\nprecision mediump float;\n#define LP lowp\n#else\n#define LP\n#endif\n"
    "uniform sampler2D t; varying LP vec4 v_color; varying vec2 v_uv;\n"
    "#if 1\n  invariant varying mediump float v_fog;\n#endif\n"
    "// a comment\n"
    "void main() { gl_FragColor = texture2D(t, v_uv) * v_color * v_fog; }\n";

static bool es;

static GLuint compile(GLenum type, const char *guest)
{
    g_autofree char *hoisted = gles_glsl_hoist_extensions(guest);
    GString *es = g_string_new(hoisted ? hoisted : guest);
    gles_glsl_layout_locations(es);
    g_autofree char *text = g_string_free(es, false);
    const char *p = text;
    GLuint s = glCreateShader(type);
    GLint ok = 0;
    glShaderSource(s, 1, &p, NULL);
    glCompileShader(s);
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[2048] = "";
        glGetShaderInfoLog(s, sizeof(log), NULL, log);
        fprintf(stderr, "compile failed: %s\n%s\n", log, text);
        return 0;
    }
    return s;
}

/* Link `vertex` and `fragment`; `attribute`, if given, must be active. */
static bool link_with(const char *vertex, const char *fragment, const char *attribute)
{
    GLuint v = compile(GL_VERTEX_SHADER, vertex), f = compile(GL_FRAGMENT_SHADER, fragment), p;
    GLint ok = 0;
    if (!v || !f) return false;
    p = glCreateProgram();
    glAttachShader(p, v);
    glAttachShader(p, f);
    glLinkProgram(p);
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (ok && attribute && glGetAttribLocation(p, attribute) < 0) {
        fprintf(stderr, "%s is not active\n", attribute);
        ok = 0;
    }
    if (!ok) {
        char log[2048] = "";
        glGetProgramInfoLog(p, sizeof(log), NULL, log);
        fprintf(stderr, "link failed: %s\n", log);
    }
    glDeleteProgram(p);
    glDeleteShader(v);
    glDeleteShader(f);
    return ok;
}

static bool link(const char *vertex, const char *fragment)
{
    return link_with(vertex, fragment, NULL);
}

/* An ES 2 context with no surface, or false. */
static bool es_context(void)
{
    PFNEGLGETPLATFORMDISPLAYEXTPROC get =
        (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
    EGLDisplay d = get ? get(0x31DD /* EGL_PLATFORM_SURFACELESS_MESA */, EGL_DEFAULT_DISPLAY, NULL) : EGL_NO_DISPLAY;
    static const EGLint config_attrs[] = { EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT, EGL_NONE };
    static const EGLint context_attrs[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
    EGLConfig config = NULL;        /* none: EGL_KHR_no_config_context, which Mesa's surfaceless display takes */
    EGLint n = 0;
    EGLContext c;

    if (d == EGL_NO_DISPLAY) d = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (d == EGL_NO_DISPLAY || !eglInitialize(d, NULL, NULL) || !eglBindAPI(EGL_OPENGL_ES_API)) return false;
    if (!eglChooseConfig(d, config_attrs, &config, 1, &n) || n < 1) config = NULL;
    c = eglCreateContext(d, config, EGL_NO_CONTEXT, context_attrs);
    return c != EGL_NO_CONTEXT && eglMakeCurrent(d, EGL_NO_SURFACE, EGL_NO_SURFACE, c);
}

int main(void)
{
    g_autofree char *f1 = gles_sso_partner(f1_fragment, false);
    g_autofree char *t = gles_sso_partner(tricky, false);
    g_autofree char *f1v = gles_sso_partner(f1_vertex, true);
    int failed = 0;

    assert(g_str_has_prefix(f1, gles_sso_mark));
    assert(strstr(f1, "precision highp float;\n") && strstr(f1, "varying highp vec4 xlv_TEXCOORD0;\n"));
    assert(!strstr(f1, "#extension") && !strstr(f1, "uniform") && strstr(f1, "gl_Position = vec4(0.0);"));
    assert(strstr(t, "#ifdef GL_ES\nprecision mediump float;\n#define LP lowp\n#else\n#define LP\n#endif\n"));
    assert(strstr(t, "varying LP vec4 v_color;\nvarying vec2 v_uv;\n#if 1\ninvariant varying mediump float v_fog;\n"));
    assert(!strstr(t, "#extension") && !strstr(t, "sampler2D") && !strstr(t, "comment"));
    assert(g_str_has_prefix(f1v, gles_sso_mark) && strstr(f1v, "precision mediump float;\n"));
    assert(strstr(f1v, "varying highp vec4 xlv_TEXCOORD0;\n") && !strstr(f1v, "attribute"));
    assert(strstr(f1v, "qemu_read += dot(xlv_TEXCOORD0, vec4(1.0));\n"));
    /* The reads of a fragment shader's partner keep the vertex stage's #if lines around them. */
    static const char tricky_vertex[] =
        "attribute vec4 p;\n#ifdef FOG\nvarying float v_fog;\n#endif\nvarying mediump vec2 v_uv[2];\n"
        "varying mat2 v_m;\nvoid main() { gl_Position = p; }\n";
    g_autofree char *tv = gles_sso_partner(tricky_vertex, true);
    assert(strstr(tv, "#ifdef FOG\nqemu_read += v_fog;\n#endif\n"));
    assert(strstr(tv, "qemu_read += dot(v_uv[0], vec2(1.0));\n"));
    assert(strstr(tv, "qemu_read += dot(v_m[0], vec2(1.0));\n"));

    es = es_context();
    if (!es) {
        puts("PASS: partner texts (no EGL ES 2 context here: nothing compiled)");
        return 0;
    }
    assert(link_with(f1_vertex, f1v, "a_texCoord0"));       /* the vertex program, alone, keeping its texcoord */
    assert(link(tricky_vertex, tv));
    assert(link(f1, f1_fragment));                           /* the fragment program, alone */
    assert(link(t, tricky));
    assert(link(f1_vertex, f1_fragment));                    /* the pipeline's pair */
    const char *folder = getenv("SSO_PARTNER_DIR"), *name;
    GDir *dir = folder ? g_dir_open(folder, 0, NULL) : NULL;
    unsigned files = 0;
    while (dir && (name = g_dir_read_name(dir))) {
        g_autofree char *path = g_build_filename(folder, name, NULL), *text = NULL;
        assert(g_file_get_contents(path, &text, NULL, NULL));
        bool vertex = strstr(text, "gl_Position") != NULL;
        g_autofree char *partner = gles_sso_partner(text, vertex);
        files++;
        if (!(vertex ? link(text, partner) : link(partner, text))) {
            fprintf(stderr, "^ %s\n", path);
            failed++;
        }
    }
    if (dir) g_dir_close(dir);
    printf("%s: partner texts; compiled and linked in an ES 2 context (%s), and %u shaders with their partners\n",
           failed ? "FAIL" : "PASS", (const char *)glGetString(GL_RENDERER), files);
    return failed != 0;
}
