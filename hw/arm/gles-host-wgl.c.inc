/* SPDX-License-Identifier: GPL-2.0-or-later
 * Adapted from BerryPVZ/LightTouchWin7aecedc. Windows lifetime adapter for the desktop GL executor. A hidden drawable per
 * context keeps rendering independent of SDL's presentation thread. */
typedef struct LTWGLContext {
    HWND window;
    HDC dc;
    HGLRC context;
    unsigned refs;
} *CGLContextObj;
static __thread CGLContextObj ltw_current;

static int CGLSetCurrentContext(CGLContextObj c)
{
    if (!wglMakeCurrent(c ? c->dc : NULL, c ? c->context : NULL)) return -1;
    ltw_current = c;
    return 0;
}
static CGLContextObj CGLGetCurrentContext(void) { return ltw_current; }
static CGLContextObj CGLRetainContext(CGLContextObj c) { c->refs++; return c; }
static void CGLReleaseContext(CGLContextObj c)
{
    if (--c->refs) return;
    if (ltw_current == c) CGLSetCurrentContext(NULL);
    if (c->context) wglDeleteContext(c->context);
    if (c->dc) ReleaseDC(c->window, c->dc);
    if (c->window) DestroyWindow(c->window);
    g_free(c);
}
/*
 * The opengl32.dll this process loaded, in UTF-8. Windows looks for opengl32.dll beside the executable before
 * System32, so a Mesa build left in the folder Chestnut's .exe runs from (often Downloads) replaces the graphics
 * driver for the whole process (issue 49): the path says which one drew.
 */
static char *gles_wgl_module_path(void)
{
    wchar_t path[MAX_PATH];
    HMODULE module = GetModuleHandleW(L"opengl32.dll");
    DWORD n = module ? GetModuleFileNameW(module, path, MAX_PATH) : 0;
    char *utf8 = n && n < MAX_PATH ? g_utf16_to_utf8((const gunichar2 *)path, n, NULL, NULL, NULL) : NULL;
    return utf8 ? utf8 : g_strdup("unknown");
}

/*
 * One reason per failure, logged and kept for the app (gles_host_problem_set): "Unable to create a context (Win32 0)"
 * said nothing about which step failed. Software renderers (Mesa's llvmpipe, a Mesa opengl32.dll) are accepted as on
 * Linux: slow, but iOS reaches its Home screen. Only a renderer without OpenGL 2.1 and framebuffer objects is refused,
 * which includes Windows' own "GDI Generic" OpenGL 1.1.
 */
static bool gles_wgl_create(CGLContextObj share, CGLContextObj *out)
{
    static const wchar_t name[] = L"LightTouchWinOffscreenGL";
    static bool described;
    g_autofree char *module = gles_wgl_module_path();
    const char *step = NULL;
    const char *renderer = NULL, *version = NULL;
    DWORD error = 0;
    WNDCLASSW wc = {0};
    wc.style = CS_OWNDC;
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.lpszClassName = name;
    if (!RegisterClassW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        fprintf(stderr, "[gles-wgl] RegisterClass failed (Win32 %lu)\n", GetLastError());
        gles_host_problem_set("Windows refused the window OpenGL needs (error %lu)", GetLastError());
        return false;
    }
    CGLContextObj c = g_new0(struct LTWGLContext, 1);
    c->refs = 1;
    c->window = CreateWindowW(name, name, WS_POPUP, 0, 0, 1, 1, NULL, NULL, wc.hInstance, NULL);
    if (!c->window) { step = "CreateWindow"; goto win32_fail; }
    c->dc = GetDC(c->window);
    if (!c->dc) { step = "GetDC"; goto win32_fail; }
    PIXELFORMATDESCRIPTOR pfd = {0};
    pfd.nSize = sizeof(pfd); pfd.nVersion = 1;
    pfd.dwFlags = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL;
    pfd.iPixelType = PFD_TYPE_RGBA; pfd.cColorBits = 24; pfd.cAlphaBits = 8; pfd.cDepthBits = 24;
    int format = ChoosePixelFormat(c->dc, &pfd);
    if (!format) { step = "ChoosePixelFormat"; goto win32_fail; }
    if (!SetPixelFormat(c->dc, format, &pfd)) { step = "SetPixelFormat"; goto win32_fail; }
    c->context = wglCreateContext(c->dc);
    if (!c->context) { step = "wglCreateContext"; goto win32_fail; }
    if (share && !wglShareLists(share->context, c->context)) { step = "wglShareLists"; goto win32_fail; }
    if (CGLSetCurrentContext(c)) { step = "wglMakeCurrent"; goto win32_fail; }
    renderer = (const char *)glGetString(GL_RENDERER);
    version = (const char *)glGetString(GL_VERSION);
    renderer = renderer ? renderer : "an unknown renderer";
    version = version ? version : "an unknown version";
    glewExperimental = GL_TRUE;
    GLenum glew = glewInit();
    if (glew != GLEW_OK) {
        fprintf(stderr, "[gles-wgl] GLEW couldn't load OpenGL entry points (%u) on %s / %s (opengl32: %s)\n",
                glew, renderer, version, module);
        gles_host_problem_set("couldn't load OpenGL's functions from %s (OpenGL %s, opengl32.dll: %s)", renderer,
                              version, module);
        goto fail;
    }
    /* The version string, not GLEW_VERSION_2_1: with glewExperimental GLEW sets that whenever 2.1's entry points
     * load, which a driver can offer on an older context. */
    int major = 0, minor = 0;
    bool gl21 = sscanf(version, "%d.%d", &major, &minor) == 2 && (major > 2 || (major == 2 && minor >= 1));
    if (!gl21 || !GLEW_VERSION_2_1 || !GLEW_EXT_framebuffer_object) {
        fprintf(stderr, "[gles-wgl] %s / %s lacks %s (opengl32: %s)\n", renderer, version,
                !gl21 || !GLEW_VERSION_2_1 ? "OpenGL 2.1" : "GL_EXT_framebuffer_object", module);
        gles_host_problem_set("%s offers OpenGL %s; the emulated graphics need OpenGL 2.1 with framebuffer objects "
                              "(opengl32.dll: %s)", renderer, version, module);
        goto fail;
    }
    while (glGetError() != GL_NO_ERROR) { }
    if (!described) {
        g_autofree char *lower = g_ascii_strdown(renderer, -1);
        described = true;
        fprintf(stderr, "[gles-wgl] %s / %s (opengl32: %s)\n", renderer, version, module);
        if (strstr(lower, "llvmpipe") || strstr(lower, "softpipe") || strstr(lower, "swrast") ||
            strstr(lower, "swiftshader")) {
            fprintf(stderr, "[gles-wgl] software renderer: the CPU draws every frame, so games run slowly\n");
        }
    }
    *out = c;
    return true;
win32_fail:
    error = GetLastError();
    fprintf(stderr, "[gles-wgl] %s failed (Win32 %lu, opengl32: %s)\n", step, error, module);
    gles_host_problem_set("Windows couldn't create an OpenGL context: %s failed with error %lu (opengl32.dll: %s)",
                          step, error, module);
fail:
    CGLReleaseContext(c);
    return false;
}
