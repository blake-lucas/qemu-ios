/*
 * EXT_separate_shader_objects' program pipelines, emulated with ordinary linked programs on every host: macOS's
 * legacy GL and desktop compatibility GL have no pipelines, and one path keeps ANGLE and native ES alike. Included by
 * gles-host.c before gles_es2_call.
 *
 * iOS 5 to 7's SGX 535 driver and iOS 10's SGX 543 have the extension. F1 Race Stars (issue 46) builds every shader
 * as a separable program of one stage, puts a vertex and a fragment program in one pipeline per draw with
 * glUseProgramStagesEXT and sets their uniforms with glProgramUniform*EXT, without looking at GL_EXTENSIONS. Refused,
 * its draws had no program and went down the ES 1 path (a black screen), and on Android its lone stages failed to link,
 * so it looked up g_instanceModel in a program with no uniforms and crashed at 0xfffffffe.
 *
 *  - A separable program with one stage links on the host with a partner shader for the other stage (gles_sso_partner:
 *    a fragment shader that reads the vertex shader's varyings, or a vertex shader that declares the fragment
 *    shader's), so it answers the guest's queries (link status, attribute and uniform locations) as on the device,
 *    also on ES hosts, which link no lone stage (Adreno's empty link log in the issue). The partner is the guest's
 *    to neither see nor keep: glGetAttachedShaders leaves it out. A shader the guest detaches after the link stays
 *    attached on the host, out of the guest's sight, as the pairs below and a save need its text (F1 detaches and
 *    deletes every shader right after linking).
 *  - A draw with a pipeline bound and no glUseProgram program draws with a host program linked from the pipeline's
 *    vertex and fragment programs' shaders (one per pair, cached), its attributes bound where the vertex program has
 *    them, so the locations the guest asked the vertex program for hold.
 *  - Uniform values set on a separable program (glProgramUniform*EXT, or glUniform* through glUseProgram or the
 *    pipeline's active program) are kept by location with a serial, and reach a pair's program at its next draw:
 *    only the ones set since that pair last drew. glProgramUniform*EXT on a program that isn't current goes no
 *    further until the program itself is used (glUseProgram, a pair's first link, a save), which takes them first.
 *
 * Shortcuts: a uniform both stages name is one uniform in the pair's program, and the value set last wins (separate
 * on the device; F1's 187 such names are declared alike and set alike); a program deleted while a pipeline holds it is gone at once (the device keeps it until unused);
 * the pipeline's validation is "has a vertex and a fragment program that link together". LT_GLES_SSO=off refuses the
 * pipeline calls as before.
 */

#define GLES_SSO_VERTEX_BIT    0x1u     /* GL_VERTEX_SHADER_BIT_EXT */
#define GLES_SSO_FRAGMENT_BIT  0x2u     /* GL_FRAGMENT_SHADER_BIT_EXT */
#define GLES_SSO_SEPARABLE     0x8258   /* GL_PROGRAM_SEPARABLE_EXT */
#define GLES_SSO_RETRIEVABLE   0x8257   /* GL_PROGRAM_BINARY_RETRIEVABLE_HINT: ES 3's, accepted and ignored */
#define GLES_SSO_ACTIVE        0x8259   /* GL_ACTIVE_PROGRAM_EXT */
#define GLES_SSO_BINDING       0x825A   /* GL_PROGRAM_PIPELINE_BINDING_EXT */

static const char gles_sso_mark[] = "/*qemu_sso_partner*/";

/* A uniform value set on a separable program, as its vector glUniform*v call (610-620). */
typedef struct {
    uint32_t slot, count, transpose;
    uint64_t serial;
    bool host_dirty;            /* not yet given to the program's own host program */
    uint32_t n;
    uint32_t v[];
} GLESSsoValue;

typedef struct GLESSsoProgram {
    bool separable;             /* PROGRAM_SEPARABLE_EXT as the guest set it; it takes effect at the next link */
    bool linked_separable;      /* ... as of the last link */
    uint32_t stages;            /* GLES_SSO_*_BIT the last link had a shader for, the partner aside */
    GLuint partner;             /* the host shader linked in for the missing stage, 0 for none */
    GLuint hidden[2];           /* the linked stages' shaders the guest detached, kept attached (gles_sso_detach) */
    GHashTable *values;         /* host location + 1 -> GLESSsoValue */
    uint64_t serial;            /* the newest value's */
    bool host_dirty;
} GLESSsoProgram;

typedef struct GLESSsoPair {
    uint64_t key;               /* vertex program << 32 | fragment program (guest ids) */
    GLuint host;                /* 0: the pair failed to link */
    GHashTable *loc[2];         /* the vertex and fragment program's host location + 1 -> the pair's + 1 */
    uint64_t synced;            /* serial of the newest value it has */
    GLint fetch_sampler, fetch_size;
} GLESSsoPair;

typedef struct GLESSsoPipeline {
    bool created, validated;
    uint32_t vertex, fragment, active;      /* guest program ids */
} GLESSsoPipeline;

static uint64_t gles_sso_serial;

static bool gles_sso_on(void)
{
    static int on = -1;
    if (on < 0) on = g_strcmp0(getenv("LT_GLES_SSO"), "off") != 0;
    return on;
}

static void gles_sso_program_free(gpointer opaque)
{
    GLESSsoProgram *p = opaque;
    if (p->values) g_hash_table_destroy(p->values);
    g_free(p);
}

/* GL objects are not deleted here: a pair's program goes with its context, or was already gone (a load). */
static void gles_sso_pair_free(gpointer opaque)
{
    GLESSsoPair *pair = opaque;
    for (int s = 0; s < 2; s++) {
        if (pair->loc[s]) g_hash_table_destroy(pair->loc[s]);
    }
    g_free(pair);
}

static GHashTable **gles_sso_table(void)
{
    return gh.group ? &gh.group->sso : &gh.sso;
}

static GHashTable **gles_sso_pair_table(void)
{
    return gh.group ? &gh.group->sso_pairs : &gh.sso_pairs;
}

static GLESSsoProgram *gles_sso_program(uint32_t guest, bool create)
{
    GHashTable **t = gles_sso_table();
    GLESSsoProgram *p = *t && guest ? g_hash_table_lookup(*t, GUINT_TO_POINTER(guest)) : NULL;
    if (!p && create && guest) {
        if (!*t) *t = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, gles_sso_program_free);
        p = g_new0(GLESSsoProgram, 1);
        g_hash_table_insert(*t, GUINT_TO_POINTER(guest), p);
    }
    return p;
}

/* A separable program as of its last link: what a pipeline takes and what keeps its uniform values. */
static GLESSsoProgram *gles_sso_linked(uint32_t guest)
{
    GLESSsoProgram *p = gles_sso_program(guest, false);
    return p && p->linked_separable ? p : NULL;
}

static GLESSsoPipeline *gles_sso_pipeline(uint32_t name)
{
    return gh.pipelines && name ? g_hash_table_lookup(gh.pipelines, GUINT_TO_POINTER(name)) : NULL;
}

/* Forget the pairs one of whose programs is `guest` (relinked or deleted), deleting their host programs. */
static void gles_sso_forget_pairs(uint32_t guest)
{
    GHashTable *t = *gles_sso_pair_table();
    GHashTableIter it;
    gpointer k, v;

    if (!t) return;
    g_hash_table_iter_init(&it, t);
    while (g_hash_table_iter_next(&it, &k, &v)) {
        GLESSsoPair *pair = v;
        if ((uint32_t)(pair->key >> 32) == guest || (uint32_t)pair->key == guest) {
            if (pair->host) glDeleteProgram(pair->host);
            g_hash_table_iter_remove(&it);
        }
    }
}

/* A kept value at `loc` of the current host program. */
static void gles_sso_uniform(GLint loc, const GLESSsoValue *v)
{
    const GLfloat *f = (const GLfloat *)v->v;
    const GLint *i = (const GLint *)v->v;

    switch (v->slot) {
    case 610: glUniform1fv(loc, v->count, f); break;
    case 611: glUniform2fv(loc, v->count, f); break;
    case 612: glUniform3fv(loc, v->count, f); break;
    case 613: glUniform4fv(loc, v->count, f); break;
    case 614: glUniform1iv(loc, v->count, i); break;
    case 615: glUniform2iv(loc, v->count, i); break;
    case 616: glUniform3iv(loc, v->count, i); break;
    case 617: glUniform4iv(loc, v->count, i); break;
    case 618: glUniformMatrix2fv(loc, v->count, v->transpose, f); break;
    case 619: glUniformMatrix3fv(loc, v->count, v->transpose, f); break;
    case 620: glUniformMatrix4fv(loc, v->count, v->transpose, f); break;
    }
}

/*
 * Keep a glUniform* call (`slot` 602-620, `a` its arguments from the location on) for separable program `guest`.
 * `host_dirty`: the program's own host program doesn't have it yet. Scalars are kept as their vector call.
 */
static void gles_sso_note(CPUState *cpu, uint32_t guest, uint32_t slot, const uint32_t *a, bool host_dirty)
{
    GLESSsoProgram *p = gles_sso_linked(guest);
    uint32_t vslot, count = 1, transpose = 0, n;
    g_autofree uint32_t *fetched = NULL;
    const uint32_t *values;
    GLint loc;

    if (!p || slot < 602 || slot > 620 || (GLint)a[0] < 0) {
        return;
    }
    if (slot <= 609) {                          /* glUniform{1,2,3,4}{f,i}: values inline */
        n = slot <= 605 ? slot - 601 : slot - 605;
        vslot = (slot <= 605 ? 610 : 614) + n - 1;
        values = a + 1;
    } else if (slot <= 617) {                   /* location, count, value* */
        vslot = slot;
        count = a[1];
        n = count * ((slot - 610) % 4 + 1);
        values = fetched = gles_es2_fetch(cpu, a[2], n);
    } else {                                    /* location, count, transpose, value* */
        vslot = slot;
        count = a[1];
        transpose = a[2];
        n = count * (slot == 618 ? 4 : slot == 619 ? 9 : 16);
        values = fetched = gles_es2_fetch(cpu, a[3], n);
    }
    if (!values || !n) {
        return;
    }
    loc = gles_uloc_host(guest, (GLint)a[0]);
    GLESSsoValue *v = g_malloc(sizeof(*v) + n * sizeof(uint32_t));
    v->slot = vslot;
    v->count = count;
    v->transpose = transpose;
    v->serial = ++gles_sso_serial;
    v->host_dirty = host_dirty;
    v->n = n;
    memcpy(v->v, values, n * sizeof(uint32_t));
    if (!p->values) p->values = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, g_free);
    g_hash_table_replace(p->values, GINT_TO_POINTER(loc + 1), v);
    p->serial = v->serial;
    p->host_dirty |= host_dirty;
}

/* Give separable program `guest`'s own host program the values it doesn't have yet. */
static void gles_sso_flush(uint32_t guest)
{
    GLESSsoProgram *p = gles_sso_program(guest, false);
    GLuint host = gles_glsl_host(guest);
    GHashTableIter it;
    gpointer k, v;
    GLint previous = 0;

    if (!p || !p->host_dirty || !p->values || !host) {
        return;
    }
    glGetIntegerv(GL_CURRENT_PROGRAM, &previous);
    glUseProgram(host);
    g_hash_table_iter_init(&it, p->values);
    while (g_hash_table_iter_next(&it, &k, &v)) {
        GLESSsoValue *value = v;
        if (value->host_dirty) {
            gles_sso_uniform(GPOINTER_TO_INT(k) - 1, value);
            value->host_dirty = false;
        }
    }
    p->host_dirty = false;
    glUseProgram(previous);
}

static void gles_sso_flush_all(void)
{
    GHashTable *t = *gles_sso_table();
    GHashTableIter it;
    gpointer k, v;

    if (!t) return;
    g_hash_table_iter_init(&it, t);
    while (g_hash_table_iter_next(&it, &k, &v)) {
        gles_sso_flush(GPOINTER_TO_UINT(k));
    }
}

/*
 * The partner shader for a separable program with one stage, from the text of that stage (`other`): the stage's
 * varyings, with the preprocessor lines and precision statements they may lean on (no #extension), and a main().
 *  - `fragment` false: the partner of a fragment stage, a vertex shader that declares its varyings and never writes
 *    them, which GLSL ES 1.00 allows (4.3.5: their values are undefined). It never draws: the pair's program has the
 *    real one.
 *  - `fragment` true: the partner of a vertex stage, a fragment shader that reads every varying, so the host's linker
 *    keeps what feeds them (attributes, uniforms) active, as in a separable program, whose outputs all stay. With a
 *    partner that read none, F1's vertex programs lost a_texCoord0 (location -1), and its textures drew blank.
 * The reads replay the stage's #if lines around them, so a varying behind one is read only where it is declared.
 */
static char *gles_sso_partner(const char *other, bool fragment)
{
    GString *out = g_string_new(NULL), *reads = g_string_new(NULL);
    GRegex *varying = g_regex_new("\\b(?:invariant[ \\t]+)?varying\\b[^;]*;", 0, 0, NULL);
    GRegex *declared = g_regex_new("^(?:invariant\\s+)?varying\\s+(?:\\w+\\s+)?(float|vec[234]|mat[234])\\s+(\\w+)"
                                   "\\s*(\\[[^\\]]*\\])?\\s*;$", 0, 0, NULL);
    g_auto(GStrv) lines = g_strsplit(other, "\n", -1);

    g_string_append_printf(out, "%s\n", gles_sso_mark);
    if (fragment) {
        g_string_append(out, "precision mediump float;\n");    /* a fragment shader has no default */
    }
    for (char **l = lines; *l; l++) {
        const char *t = *l + strspn(*l, " \t");
        GMatchInfo *mi = NULL;

        if (*t == '#') {
            const char *d = t + 1 + strspn(t + 1, " \t");
            if (!g_str_has_prefix(d, "extension") && !g_str_has_prefix(d, "version")) {
                g_string_append_printf(out, "%s\n", *l);
                if (g_str_has_prefix(d, "if") || g_str_has_prefix(d, "el") || g_str_has_prefix(d, "endif")) {
                    g_string_append_printf(reads, "%s\n", *l);
                }
            }
            continue;
        }
        if (g_str_has_prefix(t, "precision") && (t[9] == ' ' || t[9] == '\t')) {
            g_string_append_printf(out, "%s\n", *l);
            continue;
        }
        for (g_regex_match(varying, *l, 0, &mi); g_match_info_matches(mi); g_match_info_next(mi, NULL)) {
            g_autofree char *decl = g_match_info_fetch(mi, 0);
            GMatchInfo *dm = NULL;
            g_string_append_printf(out, "%s\n", decl);
            if (fragment && g_regex_match(declared, decl, 0, &dm)) {
                g_autofree char *type = g_match_info_fetch(dm, 1), *name = g_match_info_fetch(dm, 2);
                g_autofree char *array = g_match_info_fetch(dm, 3);
                bool matrix = type[0] == 'm';
                char n = type[strlen(type) - 1];
                g_autofree char *at = g_strdup_printf("%s%s%s", name, array && *array ? "[0]" : "",
                                                      matrix ? "[0]" : "");
                if (!strcmp(type, "float")) {
                    g_string_append_printf(reads, "qemu_read += %s;\n", at);
                } else {
                    g_string_append_printf(reads, "qemu_read += dot(%s, vec%c(1.0));\n", at, n);
                }
            }
            g_match_info_free(dm);
        }
        g_match_info_free(mi);
    }
    g_regex_unref(varying);
    g_regex_unref(declared);
    if (fragment) {
        g_string_append_printf(out, "void main() {\nfloat qemu_read = 0.0;\n%sgl_FragColor = vec4(qemu_read);\n}\n",
                               reads->str);
    } else {
        g_string_append(out, "void main() { gl_Position = vec4(0.0); }\n");
    }
    g_string_free(reads, true);
    return g_string_free(out, false);
}

static GLuint gles_sso_compile(GLenum type, const char *es)
{
    g_autofree char *glsl = gles_es2_glsl(es);
    const char *p = glsl;
    GLuint shader = glCreateShader(type);
    GLint ok = 0;

    glShaderSource(shader, 1, &p, NULL);
    glCompileShader(shader);
    glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[1024] = "";
        glGetShaderInfoLog(shader, sizeof(log), NULL, log);
        if (gles_refuse("sso:partner-compile")) {
            fprintf(stderr, "[gles] separable program: the %s partner failed to compile: %s\nits source:\n%s\n",
                    type == GL_VERTEX_SHADER ? "vertex" : "fragment", log, glsl);
        }
        glDeleteShader(shader);
        return 0;
    }
    return shader;
}

/* The host text of `shader`, or of the guest's own text when the bridge has it (gles_glsl_source). */
static char *gles_sso_guest_text(GLuint shader)
{
    uint32_t guest = gles_glsl_guest(shader);
    const char *text = guest ? gles_glsl_source(guest) : NULL;
    GLint len = 0;
    char *source;

    if (text) {
        return g_strdup(text);
    }
    glGetShaderiv(shader, GL_SHADER_SOURCE_LENGTH, &len);
    source = g_malloc0(MAX(len, 0) + 1);
    if (len > 0) glGetShaderSource(shader, len + 1, NULL, source);
    return source;
}

/* The first host shader of `type` attached to host program `program`, the partner aside. */
static GLuint gles_sso_stage_shader(GLuint program, GLenum type, GLuint partner)
{
    GLuint shaders[16];
    GLsizei n = 0;

    glGetAttachedShaders(program, ARRAY_SIZE(shaders), &n, shaders);
    for (GLsizei i = 0; i < n; i++) {
        GLint t = 0;
        if (shaders[i] == partner) continue;
        glGetShaderiv(shaders[i], GL_SHADER_TYPE, &t);
        if ((GLenum)t == type) return shaders[i];
    }
    return 0;
}

/*
 * Before guest program `guest` (host `host`) links: its separable state as of this link, with a partner for a lone
 * stage. A relinked program's values and pairs go (a link resets uniforms).
 */
static void gles_sso_prelink(uint32_t guest, GLuint host)
{
    GLESSsoProgram *p = gles_sso_program(guest, false);

    if (!p) {
        return;
    }
    gles_sso_forget_pairs(guest);
    if (p->partner) {
        glDetachShader(host, p->partner);       /* flagged for deletion when it was attached: freed now */
        p->partner = 0;
    }
    for (int i = 0; i < 2; i++) {
        if (p->hidden[i]) glDetachShader(host, p->hidden[i]);
        p->hidden[i] = 0;
    }
    if (p->values) g_hash_table_remove_all(p->values);
    p->host_dirty = false;
    p->linked_separable = p->separable;
    p->stages = (gles_sso_stage_shader(host, GL_VERTEX_SHADER, 0) ? GLES_SSO_VERTEX_BIT : 0) |
                (gles_sso_stage_shader(host, GL_FRAGMENT_SHADER, 0) ? GLES_SSO_FRAGMENT_BIT : 0);
    if (!p->separable || p->stages == (GLES_SSO_VERTEX_BIT | GLES_SSO_FRAGMENT_BIT) || !p->stages) {
        return;
    }
    bool vertex = p->stages == GLES_SSO_VERTEX_BIT;
    g_autofree char *text = gles_sso_guest_text(gles_sso_stage_shader(host, vertex ? GL_VERTEX_SHADER
                                                                                 : GL_FRAGMENT_SHADER, 0));
    g_autofree char *partner = gles_sso_partner(text, vertex);
    p->partner = gles_sso_compile(vertex ? GL_FRAGMENT_SHADER : GL_VERTEX_SHADER, partner);
    if (p->partner) {
        glAttachShader(host, p->partner);
        glDeleteShader(p->partner);             /* freed with the program, or when detached */
    }
}

/* A loaded state's separable program: which attached shader is the partner (marked in its text). */
static void gles_sso_find_partner(GLESSsoProgram *p, GLuint host)
{
    GLuint shaders[16];
    GLsizei n = 0;

    p->partner = p->hidden[0] = p->hidden[1] = 0;
    glGetAttachedShaders(host, ARRAY_SIZE(shaders), &n, shaders);
    for (GLsizei i = 0; i < n; i++) {
        g_autofree char *text = NULL;
        GLint len = 0;
        glGetShaderiv(shaders[i], GL_SHADER_SOURCE_LENGTH, &len);
        text = g_malloc0(MAX(len, 0) + 1);
        if (len > 0) glGetShaderSource(shaders[i], len + 1, NULL, text);
        if (strstr(text, gles_sso_mark)) {
            p->partner = shaders[i];
        } else if (!gles_glsl_guest(shaders[i])) {     /* a load names no shader the guest detached */
            p->hidden[p->hidden[0] ? 1 : 0] = shaders[i];
        }
    }
}

/* Whether host shader `shader` attached to separable program `p` is the bridge's to hide from the guest. */
static bool gles_sso_hides(const GLESSsoProgram *p, GLuint shader)
{
    return p && shader && (shader == p->partner || shader == p->hidden[0] || shader == p->hidden[1]);
}

/* glDetachShader(program, shader) (guest ids; host ids `host` and `shader`): true if the bridge took it, a separable
 * program's linked stage, which stays attached on the host. */
static bool gles_sso_detach(uint32_t guest, GLuint host, GLuint shader)
{
    GLESSsoProgram *p = gles_sso_linked(guest);
    GLint type = 0;

    if (!p || !shader || !host || !glIsShader(shader) || gles_sso_hides(p, shader) ||
        (gles_sso_stage_shader(host, GL_VERTEX_SHADER, p->partner) != shader &&
         gles_sso_stage_shader(host, GL_FRAGMENT_SHADER, p->partner) != shader)) {
        return false;
    }
    glGetShaderiv(shader, GL_SHADER_TYPE, &type);
    p->hidden[type == GL_VERTEX_SHADER ? 0 : 1] = shader;
    return true;
}

/* glAttachShader of a shader the guest detached from a separable program: it is still attached. */
static bool gles_sso_reattach(uint32_t guest, GLuint shader)
{
    GLESSsoProgram *p = gles_sso_program(guest, false);

    for (int i = 0; p && shader && i < 2; i++) {
        if (p->hidden[i] == shader) {
            p->hidden[i] = 0;
            return true;
        }
    }
    return false;
}

static GLuint gles_sso_copy_shader(GLuint from)
{
    GLint type = 0, len = 0;
    GLuint shader;
    g_autofree char *source = NULL;
    const char *p;

    if (!from) return 0;
    glGetShaderiv(from, GL_SHADER_TYPE, &type);
    glGetShaderiv(from, GL_SHADER_SOURCE_LENGTH, &len);
    source = g_malloc0(MAX(len, 0) + 1);
    if (len > 0) glGetShaderSource(from, len + 1, NULL, source);
    p = source;
    shader = glCreateShader(type);
    glShaderSource(shader, 1, &p, NULL);
    glCompileShader(shader);
    gles_note_fetch_shader(shader, source);
    return shader;
}

static bool gles_sso_integer_type(GLenum type)
{
    switch (type) {
    case GL_INT: case GL_INT_VEC2: case GL_INT_VEC3: case GL_INT_VEC4:
    case GL_BOOL: case GL_BOOL_VEC2: case GL_BOOL_VEC3: case GL_BOOL_VEC4:
    case GL_SAMPLER_2D: case GL_SAMPLER_CUBE:
        return true;
    }
    return false;
}

/* One element's value from stage program `from` into the current program (the pair's) at `to`. */
static void gles_sso_copy_value(GLuint from, GLint at, GLint to, GLenum type)
{
    GLfloat f[16] = { 0 };
    GLint *i = (GLint *)f;

    if (gles_sso_integer_type(type)) {
        glGetUniformiv(from, at, i);
    } else {
        glGetUniformfv(from, at, f);
    }
    switch (type) {
    case GL_FLOAT: glUniform1fv(to, 1, f); break;
    case GL_FLOAT_VEC2: glUniform2fv(to, 1, f); break;
    case GL_FLOAT_VEC3: glUniform3fv(to, 1, f); break;
    case GL_FLOAT_VEC4: glUniform4fv(to, 1, f); break;
    case GL_FLOAT_MAT2: glUniformMatrix2fv(to, 1, GL_FALSE, f); break;
    case GL_FLOAT_MAT3: glUniformMatrix3fv(to, 1, GL_FALSE, f); break;
    case GL_FLOAT_MAT4: glUniformMatrix4fv(to, 1, GL_FALSE, f); break;
    case GL_INT: case GL_BOOL: case GL_SAMPLER_2D: case GL_SAMPLER_CUBE: glUniform1iv(to, 1, i); break;
    case GL_INT_VEC2: case GL_BOOL_VEC2: glUniform2iv(to, 1, i); break;
    case GL_INT_VEC3: case GL_BOOL_VEC3: glUniform3iv(to, 1, i); break;
    case GL_INT_VEC4: case GL_BOOL_VEC4: glUniform4iv(to, 1, i); break;
    }
}

/* Map stage program `from`'s uniform locations to the pair's (current) program `to`, and copy their values. */
static GHashTable *gles_sso_map_uniforms(GLuint from, GLuint to)
{
    GHashTable *map = g_hash_table_new(g_direct_hash, g_direct_equal);
    GLint count = 0;

    glGetProgramiv(from, GL_ACTIVE_UNIFORMS, &count);
    for (GLint u = 0; u < count; u++) {
        char name[256], element[272];
        GLint size = 0;
        GLenum type = 0;
        glGetActiveUniform(from, u, sizeof(name), NULL, &size, &type, name);
        char *bracket = strchr(name, '[');
        if (bracket) *bracket = 0;
        if (gles_fetch_private_name(name) || g_str_has_prefix(name, "gl_")) continue;
        for (GLint e = 0; e < size; e++) {
            snprintf(element, sizeof(element), size > 1 ? "%s[%d]" : "%s", name, e);
            GLint at = glGetUniformLocation(from, element), loc = glGetUniformLocation(to, element);
            if (at < 0 || loc < 0) continue;
            g_hash_table_insert(map, GINT_TO_POINTER(at + 1), GINT_TO_POINTER(loc + 1));
            gles_sso_copy_value(from, at, loc, type);
        }
    }
    return map;
}

/* The host program that draws pipeline programs `vertex` and `fragment` (guest ids), linked on first use. */
static GLESSsoPair *gles_sso_pair(uint32_t vertex, uint32_t fragment)
{
    GHashTable **t = gles_sso_pair_table();
    uint64_t key = (uint64_t)vertex << 32 | fragment;
    GLESSsoProgram *pv = gles_sso_linked(vertex), *pf = gles_sso_linked(fragment);
    GLuint hv = gles_glsl_host(vertex), hf = gles_glsl_host(fragment);
    GLESSsoPair *pair = *t ? g_hash_table_lookup(*t, &key) : NULL;
    GLint linked = 0, previous = 0, attributes = 0;

    if (pair || !pv || !pf || !hv || !hf) {
        return pair;
    }
    pair = g_new0(GLESSsoPair, 1);
    pair->key = key;
    pair->fetch_sampler = pair->fetch_size = -1;
    GLuint program = glCreateProgram();
    GLuint vs = gles_sso_copy_shader(gles_sso_stage_shader(hv, GL_VERTEX_SHADER, pv->partner));
    GLuint fs = gles_sso_copy_shader(gles_sso_stage_shader(hf, GL_FRAGMENT_SHADER, pf->partner));
    if (vs) glAttachShader(program, vs);
    if (fs) glAttachShader(program, fs);
    /* The guest asked the vertex program for its attributes' locations. */
    glGetProgramiv(hv, GL_ACTIVE_ATTRIBUTES, &attributes);
    for (GLint i = 0; i < attributes; i++) {
        char name[256];
        GLint size;
        GLenum type;
        glGetActiveAttrib(hv, i, sizeof(name), NULL, &size, &type, name);
        GLint loc = glGetAttribLocation(hv, name);
        if (loc >= 0 && !g_str_has_prefix(name, "gl_")) glBindAttribLocation(program, loc, name);
    }
#if !defined(GLES_HOST_EAGL) && !defined(GLES_HOST_ANGLE)
    gles_link_program(program);
#else
    gles_bind_layout_locations(program);
    glLinkProgram(program);
#endif
    glGetProgramiv(program, GL_LINK_STATUS, &linked);
    if (!linked) {
        char log[1024] = "", vlog[512] = "", flog[512] = "";
        GLint vok = 0, fok = 0;
        glGetProgramInfoLog(program, sizeof(log), NULL, log);
        if (vs) { glGetShaderiv(vs, GL_COMPILE_STATUS, &vok); glGetShaderInfoLog(vs, sizeof(vlog), NULL, vlog); }
        if (fs) { glGetShaderiv(fs, GL_COMPILE_STATUS, &fok); glGetShaderInfoLog(fs, sizeof(flog), NULL, flog); }
        if (gles_refuse("sso:pair-link")) {
            fprintf(stderr, "[gles] pipeline programs %u (vertex) and %u (fragment) failed to link together: %s"
                    " (vertex shader %s%s, fragment shader %s%s)\n", vertex, fragment, log,
                    !vs ? "missing" : vok ? "compiled" : "failed: ", vlog,
                    !fs ? "missing" : fok ? "compiled" : "failed: ", flog);
        }
        glDeleteProgram(program);
    } else {
        pair->host = program;
        gles_fetch_link(program);
        gles_note_fetch_program(program);
        gles_sso_flush(vertex);
        gles_sso_flush(fragment);
        glGetIntegerv(GL_CURRENT_PROGRAM, &previous);
        glUseProgram(program);
        pair->loc[0] = gles_sso_map_uniforms(hv, program);
        pair->loc[1] = gles_sso_map_uniforms(hf, program);
        pair->fetch_sampler = glGetUniformLocation(program, "gles_fetch");
        pair->fetch_size = glGetUniformLocation(program, "gles_fetch_size");
        glUseProgram(previous);
        pair->synced = gles_sso_serial;
    }
    if (vs) glDeleteShader(vs);
    if (fs) glDeleteShader(fs);
    if (!*t) *t = g_hash_table_new_full(g_int64_hash, g_int64_equal, NULL, gles_sso_pair_free);
    g_hash_table_insert(*t, &pair->key, pair);
    return pair;
}

typedef struct {
    const GLESSsoValue *value;
    GLint loc;
} GLESSsoPending;

static gint gles_sso_pending_order(gconstpointer a, gconstpointer b)
{
    uint64_t x = ((const GLESSsoPending *)a)->value->serial, y = ((const GLESSsoPending *)b)->value->serial;
    return x < y ? -1 : x > y;
}

/* The values set on the pipeline's programs (`guest[0]` vertex, `guest[1]` fragment) since the pair last drew, into
 * the pair's (current) program, oldest first: a uniform both stages name, or array elements two calls set, end as
 * the guest set them last. */
static void gles_sso_apply(GLESSsoPair *pair, const uint32_t guest[2])
{
    GArray *pending = NULL;
    GHashTableIter it;
    gpointer k, v, to;

    for (int s = 0; s < 2; s++) {
        GLESSsoProgram *p = gles_sso_program(guest[s], false);
        if (!p || !p->values || p->serial <= pair->synced) {
            continue;
        }
        g_hash_table_iter_init(&it, p->values);
        while (g_hash_table_iter_next(&it, &k, &v)) {
            GLESSsoValue *value = v;
            if (value->serial > pair->synced && g_hash_table_lookup_extended(pair->loc[s], k, NULL, &to)) {
                GLESSsoPending e = { value, GPOINTER_TO_INT(to) - 1 };
                if (!pending) pending = g_array_new(false, false, sizeof(e));
                g_array_append_val(pending, e);
            }
        }
    }
    if (!pending) {
        return;
    }
    g_array_sort(pending, gles_sso_pending_order);
    for (guint i = 0; i < pending->len; i++) {
        GLESSsoPending *e = &g_array_index(pending, GLESSsoPending, i);
        gles_sso_uniform(e->loc, e->value);
    }
    g_array_free(pending, true);
}

static int64_t gles_es2_draw(CPUState *cpu, bool elements, const uint32_t *a);

/* A draw with no glUseProgram program and a pipeline bound. */
static int64_t gles_sso_draw(CPUState *cpu, bool elements, const uint32_t *a)
{
    GLESSsoPipeline *pipeline = gles_sso_pipeline(gh.pipeline_bound);
    GLint current = 0;
    int64_t r;
    GLESSsoPair *pair = pipeline && pipeline->vertex && pipeline->fragment
                        ? gles_sso_pair(pipeline->vertex, pipeline->fragment) : NULL;

    if (!pair || !pair->host) {
        if (gles_refuse("sso:draw-incomplete")) {
            fprintf(stderr, "[gles] a draw with pipeline %u (vertex program %u, fragment program %u) that has no "
                    "program to draw with: GL_INVALID_OPERATION\n", gh.pipeline_bound,
                    pipeline ? pipeline->vertex : 0, pipeline ? pipeline->fragment : 0);
        }
        return gles_reject(GL_INVALID_OPERATION);
    }
    glGetIntegerv(GL_CURRENT_PROGRAM, &current);
    if ((GLuint)current != pair->host) {
        gles_es2_use_program(pair->host);
    }
    gles_sso_apply(pair, (const uint32_t[2]){ pipeline->vertex, pipeline->fragment });
    pair->synced = gles_sso_serial;
    gh.sso_draw = pair->host;
    gh.fetch_sampler = pair->fetch_sampler;
    gh.fetch_size = pair->fetch_size;
    r = gles_es2_draw(cpu, elements, a);
    gh.sso_draw = 0;
    gh.fetch_sampler = gh.fetch_size = -1;
    return r;
}

/* The host program a draw in progress draws with: the guest's glUseProgram one, or a pipeline's pair. */
static GLuint gles_draw_program(void)
{
    return gh.program ? gles_glsl_host(gh.program) : gh.sso_draw;
}

/* glUseProgramStagesEXT, glActiveShaderProgramEXT, glGetProgramPipelineivEXT and the rest take a name from
 * glGenProgramPipelinesEXT; the first of them (or a bind) makes the object. */
static GLESSsoPipeline *gles_sso_pipeline_use(uint32_t name)
{
    GLESSsoPipeline *pipeline = gles_sso_pipeline(name);
    if (pipeline) pipeline->created = true;
    return pipeline;
}

/* A program the pipeline calls take: 0, or a separable program that linked. */
static bool gles_sso_takes(uint32_t guest)
{
    GLint linked = 0;
    GLuint host = gles_glsl_host(guest);

    if (!guest) return true;
    if (host && glIsProgram(host)) glGetProgramiv(host, GL_LINK_STATUS, &linked);
    return linked && gles_sso_linked(guest);
}

/* The pipeline calls (689, 882-891), true if `slot` was one. */
static bool gles_sso_call(CPUState *cpu, uint32_t slot, uint32_t argc, const uint32_t *a, int64_t *r)
{
    GLESSsoPipeline *pipeline;

    if (slot != 689 && (slot < 882 || slot > 891)) {
        return false;
    }
    if (!gles_sso_on()) {
        return false;
    }
    *r = 0;
    switch (slot) {
    case 689:                                   /* glProgramParameteriEXT(program, pname, value) */
        if (!gles_glsl_host(a[0]) || !glIsProgram(gles_glsl_host(a[0]))) {
            *r = gles_reject(GL_INVALID_VALUE);
        } else if (a[1] == GLES_SSO_SEPARABLE) {
            gles_sso_program(a[0], true)->separable = a[2] != 0;
        } else if (a[1] != GLES_SSO_RETRIEVABLE) {
            *r = gles_reject(GL_INVALID_ENUM);
        }
        break;
    case 887: {                                 /* glGenProgramPipelinesEXT(n, pipelines*) */
        int32_t n = (int32_t)a[0];
        if (n < 0) {
            *r = gles_reject(GL_INVALID_VALUE);
            break;
        }
        if (!gh.pipelines) {
            gh.pipelines = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, g_free);
        }
        for (int32_t i = 0; i < n && i < 65536; i++) {
            uint32_t name = ++gh.pipeline_next;
            g_hash_table_insert(gh.pipelines, GUINT_TO_POINTER(name), g_new0(GLESSsoPipeline, 1));
            gles_es2_write(cpu, a[1] + i * 4, &name, 4);
        }
        break;
    }
    case 886: {                                 /* glDeleteProgramPipelinesEXT(n, pipelines*) */
        int32_t n = (int32_t)a[0];
        g_autofree uint32_t *names = n > 0 ? gles_es2_fetch(cpu, a[1], n) : NULL;
        if (n < 0) {
            *r = gles_reject(GL_INVALID_VALUE);
            break;
        }
        for (int32_t i = 0; names && i < n; i++) {
            if (names[i] == gh.pipeline_bound) gh.pipeline_bound = 0;
            if (gh.pipelines) g_hash_table_remove(gh.pipelines, GUINT_TO_POINTER(names[i]));
        }
        break;
    }
    case 888:                                   /* glIsProgramPipelineEXT(pipeline) */
        pipeline = gles_sso_pipeline(a[0]);
        *r = pipeline && pipeline->created;
        break;
    case 885:                                   /* glBindProgramPipelineEXT(pipeline) */
        if (a[0] && !gles_sso_pipeline_use(a[0])) {
            *r = gles_reject(GL_INVALID_OPERATION);
            break;
        }
        gh.pipeline_bound = a[0];
        break;
    case 882:                                   /* glUseProgramStagesEXT(pipeline, stages, program) */
        pipeline = gles_sso_pipeline_use(a[0]);
        if (!pipeline) {
            *r = gles_reject(GL_INVALID_OPERATION);
        } else if (a[1] != 0xFFFFFFFFu && (a[1] & ~(GLES_SSO_VERTEX_BIT | GLES_SSO_FRAGMENT_BIT))) {
            *r = gles_reject(GL_INVALID_VALUE);
        } else if (!gles_sso_takes(a[2])) {
            *r = gles_reject(a[2] && !gles_glsl_host(a[2]) ? GL_INVALID_VALUE : GL_INVALID_OPERATION);
        } else {
            GLESSsoProgram *p = gles_sso_linked(a[2]);
            uint32_t has = p ? p->stages : 0;
            if (a[1] & GLES_SSO_VERTEX_BIT) pipeline->vertex = has & GLES_SSO_VERTEX_BIT ? a[2] : 0;
            if (a[1] & GLES_SSO_FRAGMENT_BIT) pipeline->fragment = has & GLES_SSO_FRAGMENT_BIT ? a[2] : 0;
            pipeline->validated = false;
        }
        break;
    case 883:                                   /* glActiveShaderProgramEXT(pipeline, program) */
        pipeline = gles_sso_pipeline_use(a[0]);
        if (!pipeline) {
            *r = gles_reject(GL_INVALID_OPERATION);
        } else if (a[1] && !gles_glsl_host(a[1])) {
            *r = gles_reject(GL_INVALID_VALUE);
        } else {
            pipeline->active = a[1];
        }
        break;
    case 890:                                   /* glValidateProgramPipelineEXT(pipeline) */
        pipeline = gles_sso_pipeline_use(a[0]);
        if (!pipeline) {
            *r = gles_reject(GL_INVALID_OPERATION);
        } else {
            GLESSsoPair *pair = pipeline->vertex && pipeline->fragment
                                ? gles_sso_pair(pipeline->vertex, pipeline->fragment) : NULL;
            pipeline->validated = pair && pair->host;
        }
        break;
    case 889: {                                 /* glGetProgramPipelineivEXT(pipeline, pname, params*) */
        int32_t v = 0;
        pipeline = gles_sso_pipeline_use(a[0]);
        if (!pipeline) {
            *r = gles_reject(GL_INVALID_OPERATION);
            break;
        }
        switch (a[1]) {
        case GLES_SSO_ACTIVE: v = pipeline->active; break;
        case GL_VERTEX_SHADER: v = pipeline->vertex; break;
        case GL_FRAGMENT_SHADER: v = pipeline->fragment; break;
        case GL_VALIDATE_STATUS: v = pipeline->validated; break;
        case GL_INFO_LOG_LENGTH: v = 0; break;
        default:
            *r = gles_reject(GL_INVALID_ENUM);
            return true;
        }
        gles_es2_write(cpu, a[2], &v, 4);
        break;
    }
    case 891: {                                 /* glGetProgramPipelineInfoLogEXT(pipeline, bufSize, length*, log*) */
        int32_t zero = 0;
        if (!gles_sso_pipeline_use(a[0])) {
            *r = gles_reject(GL_INVALID_OPERATION);
            break;
        }
        if (a[2]) gles_es2_write(cpu, a[2], &zero, 4);
        if (a[3] && (int32_t)a[1] > 0) gles_es2_write(cpu, a[3], "", 1);
        break;
    }
    case 884: {                                 /* glCreateShaderProgramvEXT(type, count, strings**) */
        int64_t shader = 0, program = 0, ignored;
        uint32_t args[4] = { a[0] };
        if (a[0] != GL_VERTEX_SHADER && a[0] != GL_FRAGMENT_SHADER) {
            *r = gles_reject(GL_INVALID_ENUM);
            break;
        }
        gles_es2_call(cpu, 594, 1, args, &shader);
        gles_es2_call(cpu, 597, 0, args, &program);
        if (!shader || !program) {
            break;
        }
        args[0] = shader; args[1] = a[1]; args[2] = a[2]; args[3] = 0;
        gles_es2_call(cpu, 595, 4, args, &ignored);
        gles_es2_call(cpu, 596, 1, args, &ignored);
        gles_sso_program(program, true)->separable = true;
        args[0] = program; args[1] = shader;
        gles_es2_call(cpu, 598, 2, args, &ignored);
        gles_es2_call(cpu, 599, 1, args, &ignored);
        gles_es2_call(cpu, 593, 2, args, &ignored);
        args[0] = shader;
        gles_es2_call(cpu, 591, 1, args, &ignored);
        *r = program;
        break;
    }
    }
    (void)argc;
    return true;
}
