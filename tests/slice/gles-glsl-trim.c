/* gles_glsl_trim_directives: stray tokens after #else and #endif become spaces, the way Apple's compiler ignored
 * them; everything else stays byte for byte.
 *
 * Backstab (GitHub issue 40) ships the Glitch engine's textured fragment shader with `#endif]`. Mesa, NVIDIA and
 * Adreno refused it, and the game's text and minimap drew a pink outline around every quad.
 * With a file argument the test prints that file trimmed instead, to feed a real compiler.
 *
 * SLICE hw/arm/gles-host.c fn gles_glsl_scan gles_glsl_trim_directives
 * PKG glib-2.0
 */
#include <glib.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include "slice.h"

/* The text changes as `want` says (NULL: unchanged), keeps its length, and is settled after one pass. */
static void check(const char *name, const char *src, const char *want)
{
    g_autofree char *got = gles_glsl_trim_directives(src);

    if (g_strcmp0(got, want)) {
        fprintf(stderr, "%s: got\n%s\nwant\n%s\n", name, got ? got : "(NULL)", want ? want : "(NULL)");
        exit(1);
    }
    if (got) {
        g_autofree char *again = gles_glsl_trim_directives(got);
        if (again || strlen(got) != strlen(src)) {
            fprintf(stderr, "%s: not settled after one pass\n", name);
            exit(1);
        }
    }
}

int main(int argc, char **argv)
{
    if (argc > 1) {
        g_autofree char *text = NULL;
        if (!g_file_get_contents(argv[1], &text, NULL, NULL)) {
            return 2;
        }
        g_autofree char *out = gles_glsl_trim_directives(text);
        fputs(out ? out : text, stdout);
        return 0;
    }

    /* The issue's shader, shortened: the bracket after #endif goes. */
    check("backstab",
          "#ifndef TEXTURE_TYPE\n#    define TEXTURE_TYPE TEXTURE_2D\n#endif\n\n"
          "#if GL_ES && TEXTURE_TYPE == TEXTURE_3D && !defined(GL_OES_texture_3D)\n#   undef TEXTURE_TYPE\n"
          "#   define TEXTURE_TYPE TEXTURE_2D\n#endif]\n\nuniform lowp sampler2D texture;\n",
          "#ifndef TEXTURE_TYPE\n#    define TEXTURE_TYPE TEXTURE_2D\n#endif\n\n"
          "#if GL_ES && TEXTURE_TYPE == TEXTURE_3D && !defined(GL_OES_texture_3D)\n#   undef TEXTURE_TYPE\n"
          "#   define TEXTURE_TYPE TEXTURE_2D\n#endif \n\nuniform lowp sampler2D texture;\n");

    /* #else too, with spaces in the directive and words after it; a trailing comment stays, the last line may end
     * without a newline. */
    check("else and words", "#if A\nfloat a;\n  #  else  B // not A\nfloat b;\n#endif A /* was A */",
          "#if A\nfloat a;\n  #  else    // not A\nfloat b;\n#endif   /* was A */");

    /* A block comment opened after #endif carries on to the next lines, which stay as they are. */
    check("comment opened", "#if A\n#endif x /* a\n] b */ y\nvoid main() {}\n",
          "#if A\n#endif   /* a\n] b */ y\nvoid main() {}\n");

    /* Clean directives, directives in comments and other directives' tokens: untouched. */
    check("clean", "#if A\n#else\n#endif\n#endif // x\n#endif /* y */\nvoid main() {}\n", NULL);
    check("commented", "/*\n#endif ]\n*/\n// #endif ]\nvoid main() {}\n", NULL);
    check("others", "#ifdef A\n#elif B\n#define endif ]\n#endifx ]\n#endif\n", NULL);
    puts("gles-glsl-trim: ok");
    return 0;
}
