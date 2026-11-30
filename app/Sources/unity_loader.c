// SPDX-License-Identifier: GPL-3.0-or-later
// M3d: Android's Unity engine (libmain.so + libunity.so, ARM64) under Husk's Android runtime, next to
// the game's GameAssembly.dll under FEXCore. Built with Husk's translation layer (fetched by
// scripts/fetch-husk.sh, compiled into this app unmodified).
//
// Unity's Android libraries are not redistributable and never ship with the app: the user copies
// libmain.so, libunity.so and classes.dex from Unity's Android player for the game's exact version
// (2021.3.18f1 for Fellworld: Editor/Data/PlaybackEngines/AndroidPlayer/Variations/il2cpp/Release,
// Libs/arm64-v8a and Classes) into Files > On My iPhone > UB Probe > Unity. From them the app writes
// a minimal APK (stored zip: classes.dex, the two libraries under lib/arm64-v8a/) next to them,
// which is what Husk's Unity driver starts from.
//
// libil2cpp.so is ours: dlopen("libil2cpp.so") from Android code returns a handle of our own, and
// dlsym on it returns the il2cpp bridge's ARM64 entry points into GameAssembly.dll (ub_il2cpp_symbol).
// Everything else goes on to Husk's bionic. The interposition uses Husk's tl_ld_interpose, so every
// import of dlopen/dlsym the Android libraries make binds to the functions here.
//
// This step runs the Unity driver's startup up to NativeLoader.load (libmain's JNI_OnLoad, libunity
// loaded, relocated, initialised, its JNI_OnLoad): no graphics yet, and not the engine's own start
// (initJni/nativeRender), which would initialise il2cpp a second time.
#define _GNU_SOURCE  // Dl_info/dladdr on glibc (the host syntax check); Darwin has them anyway
#include "husk-tl-audio.h"
#include "husk-tl-bionic.h"
#include "husk-tl-dexindex.h"
#include "husk-tl-egl.h"
#include "husk-tl-jni.h"
#include "husk-tl-jni-internal.h"  // tl_jclass's natives, for the Unity 6 initJni diagnosis
#include "husk-tl-ld.h"
#include "husk-tl-unity.h"
#include "husk-tl-xmem.h"

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>  // free space before the APK is written
#include <unistd.h>
#include <dirent.h>
#include <dlfcn.h>
#include <pthread.h>
#include <zlib.h>
#include <sys/mman.h>
#ifdef __APPLE__
#include <mach/mach.h>
#endif

// Husk's runtime (husk-tl-jni-loop.c), not in its headers: call a method on a java.lang.reflect.Proxy
// the engine or C# built, through Unity's native proxy bridge.
jobj *tl_proxy_call(jobj *proxy, const char *iface, const char *name, const char *sig, jobj **args, int nargs);

// engine/unity_host.cpp
void *ub_il2cpp_symbol(const char *name);
void ub_unity_thread_enter(void);
void ub_unity_thread_leave(void);
void ub_il2cpp_engine_report(char *out, size_t capacity);
void ub_memory_dump(const char *tag);
// engine/shader_import.cpp
int ub_shader_import_version(void);
int ub_shader_import(const char *src, const char *dst, char *log, size_t logcap, void (*note)(const char *line));

// ---- report -----------------------------------------------------------------------------------

static char *g_out;
static size_t g_cap, g_len;

static void line(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void line(const char *fmt, ...)
{
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    fprintf(stderr, "UB_UNITY %s\n", buf);
    if (g_out && g_len + 1 < g_cap) {
        int n = snprintf(g_out + g_len, g_cap - g_len, "%s\n", buf);
        if (n > 0) g_len += (size_t)n < g_cap - g_len ? (size_t)n : g_cap - g_len - 1;
    }
}

// ---- the virtual libil2cpp.so ------------------------------------------------------------------

typedef void *(*dlopen_fn)(const char *, int);
typedef void *(*dlsym_fn)(void *, const char *);

static dlopen_fn g_bionic_dlopen;
static dlsym_fn g_bionic_dlsym;
static int g_il2cpp_handle;  // its address is the handle
static int g_il2cpp_opens, g_il2cpp_syms, g_il2cpp_missing;

static bool is_il2cpp(const char *path)
{
    if (!path) return false;
    const char *base = strrchr(path, '/');
    return !strcmp(base ? base + 1 : path, "libil2cpp.so");
}

static void *ub_dlopen(const char *path, int flags)
{
    if (is_il2cpp(path)) {
        if (g_il2cpp_opens++ < 4) line("dlopen(%s): the il2cpp bridge to GameAssembly.dll", path);
        return &g_il2cpp_handle;
    }
    return g_bionic_dlopen ? g_bionic_dlopen(path, flags) : NULL;
}

// M8: Unity's own view of the render target formats (run 103/104: R16G16B16A16_SFloat refused, black
// photos). The engine resolves glGetInternalformativ and glCheckFramebufferStatus through dlsym; it
// gets wrappers that log its first queries and ANGLE's answers. On the first query (Unity's context
// is current then) each float format also gets a test framebuffer.
static void *g_gl_handle;
static void (*r_glGetInternalformativ)(unsigned, unsigned, unsigned, int, int *);
static unsigned (*r_glCheckFramebufferStatus)(unsigned);
static void gl_probe_in_engine_context(void)
{
    void *(*sym)(void *, const char *) = g_bionic_dlsym;
    if (!sym) return;
    const unsigned char *(*get_string)(unsigned) = (const unsigned char *(*)(unsigned))sym(g_gl_handle, "glGetString");
    void (*gen_textures)(int, unsigned *) = (void (*)(int, unsigned *))sym(g_gl_handle, "glGenTextures");
    void (*bind_texture)(unsigned, unsigned) = (void (*)(unsigned, unsigned))sym(g_gl_handle, "glBindTexture");
    void (*tex_image)(unsigned, int, int, int, int, int, unsigned, unsigned, const void *) =
        (void (*)(unsigned, int, int, int, int, int, unsigned, unsigned, const void *))sym(g_gl_handle, "glTexImage2D");
    void (*gen_framebuffers)(int, unsigned *) = (void (*)(int, unsigned *))sym(g_gl_handle, "glGenFramebuffers");
    void (*bind_framebuffer)(unsigned, unsigned) = (void (*)(unsigned, unsigned))sym(g_gl_handle, "glBindFramebuffer");
    void (*framebuffer_texture)(unsigned, unsigned, unsigned, unsigned, int) =
        (void (*)(unsigned, unsigned, unsigned, unsigned, int))sym(g_gl_handle, "glFramebufferTexture2D");
    void (*get_integerv)(unsigned, int *) = (void (*)(unsigned, int *))sym(g_gl_handle, "glGetIntegerv");
    unsigned (*get_error)(void) = (unsigned (*)(void))sym(g_gl_handle, "glGetError");
    void (*delete_textures)(int, const unsigned *) = (void (*)(int, const unsigned *))sym(g_gl_handle, "glDeleteTextures");
    void (*delete_framebuffers)(int, const unsigned *) = (void (*)(int, const unsigned *))sym(g_gl_handle, "glDeleteFramebuffers");
    if (!r_glCheckFramebufferStatus) r_glCheckFramebufferStatus = (unsigned (*)(unsigned))sym(g_gl_handle, "glCheckFramebufferStatus");
    if (!get_string || !gen_textures || !bind_texture || !tex_image || !gen_framebuffers || !bind_framebuffer ||
        !framebuffer_texture || !get_integerv || !get_error || !r_glCheckFramebufferStatus) { line("gl probe: entry points missing"); return; }
    const char *ext = (const char *)get_string(0x1F03);
    line("gl probe (engine context): %s; EXT_color_buffer_float %s, EXT_color_buffer_half_float %s",
         (const char *)get_string(0x1F02), ext && strstr(ext, "GL_EXT_color_buffer_float") ? "yes" : "no",
         ext && strstr(ext, "GL_EXT_color_buffer_half_float") ? "yes" : "no");
    int old_fbo = 0, old_tex = 0;
    get_integerv(0x8CA6 /* GL_FRAMEBUFFER_BINDING */, &old_fbo);
    get_integerv(0x8069 /* GL_TEXTURE_BINDING_2D */, &old_tex);
    static const struct { const char *name; unsigned internal, format, type; } fmts[] = {
        {"RGBA16F", 0x881A, 0x1908, 0x140B}, {"R11F_G11F_B10F", 0x8C3A, 0x1907, 0x140B}, {"RGBA32F", 0x8814, 0x1908, 0x1406},
        {"RGBA8", 0x8058, 0x1908, 0x1401},
    };
    while (get_error() != 0) {}
    for (size_t i = 0; i < sizeof(fmts) / sizeof(fmts[0]); i++) {
        int counts = -1, samples[4] = {0};
        if (r_glGetInternalformativ) {
            r_glGetInternalformativ(0x8D41, fmts[i].internal, 0x9380, 1, &counts);
            if (counts > 0) r_glGetInternalformativ(0x8D41, fmts[i].internal, 0x80A9, counts < 4 ? counts : 4, samples);
        }
        unsigned tex = 0, fbo = 0;
        gen_textures(1, &tex);
        bind_texture(0x0DE1, tex);
        tex_image(0x0DE1, 0, (int)fmts[i].internal, 16, 16, 0, fmts[i].format, fmts[i].type, NULL);
        const unsigned terr = get_error();
        gen_framebuffers(1, &fbo);
        bind_framebuffer(0x8D40, fbo);
        framebuffer_texture(0x8D40, 0x8CE0, 0x0DE1, tex, 0);
        const unsigned status = r_glCheckFramebufferStatus(0x8D40);
        line("gl probe: %-15s sample counts %d (%d %d %d %d), texture error %#x, framebuffer %s (%#x)", fmts[i].name, counts,
             samples[0], samples[1], samples[2], samples[3], terr, status == 0x8CD5 ? "complete" : "INCOMPLETE", status);
        bind_framebuffer(0x8D40, (unsigned)old_fbo);
        if (delete_framebuffers) delete_framebuffers(1, &fbo);
        if (delete_textures) delete_textures(1, &tex);
    }
    bind_texture(0x0DE1, (unsigned)old_tex);
    while (get_error() != 0) {}
}

static void w_glGetInternalformativ(unsigned target, unsigned internal, unsigned pname, int size, int *params)
{
    static atomic_int calls;
    const int n = atomic_fetch_add(&calls, 1);
    if (n == 0) gl_probe_in_engine_context();
    r_glGetInternalformativ(target, internal, pname, size, params);
    if (n < 80) line("gl: Unity glGetInternalformativ(%#x, %#x, %#x, %d) -> %d %d %d %d", target, internal, pname, size,
                     size > 0 && params ? params[0] : -1, size > 1 && params ? params[1] : -1, size > 2 && params ? params[2] : -1,
                     size > 3 && params ? params[3] : -1);
}

static unsigned w_glCheckFramebufferStatus(unsigned target)
{
    static atomic_int bad;
    const unsigned status = r_glCheckFramebufferStatus(target);
    if (status != 0x8CD5 && atomic_fetch_add(&bad, 1) < 40) line("gl: Unity glCheckFramebufferStatus -> %#x (incomplete)", status);
    return status;
}

// M8: Unity treats a GPU whose GL_VENDOR/GL_RENDERER names "Apple" as Apple's own iOS GLES driver
// and switches workarounds on for it (libunity 2022.3: the vendor scan at +0xf5dbcc sets a flag that
// later turns off EXT_color_buffer_float/_half_float use, among others). Run 105: ANGLE renders
// RGBA16F fine (complete framebuffers, 4x/2x MSAA), but Unity never even asked for it, and every
// HDR RenderTexture failed. ANGLE over Metal has none of that driver's bugs, so the engine is given
// the strings with "Apple" written as "Metal".
static const unsigned char *(*r_glGetString)(unsigned);
static const unsigned char *w_glGetString(unsigned name)
{
    const unsigned char *s = r_glGetString(name);
    if (!s || (name != 0x1F00 /* GL_VENDOR */ && name != 0x1F01 /* GL_RENDERER */)) return s;
    static char vendor[256], renderer[256];
    static atomic_int said;
    char *out = name == 0x1F00 ? vendor : renderer;
    snprintf(out, 256, "%s", (const char *)s);
    for (char *p = strstr(out, "Apple"); p; p = strstr(p + 5, "Apple")) memcpy(p, "Metal", 5);
    if (atomic_fetch_add(&said, 1) < 2) line("gl: %s for the engine: %s", name == 0x1F00 ? "GL_VENDOR" : "GL_RENDERER", out);
    return (const unsigned char *)out;
}

// M8: Direct3D's conventions for render targets (run 106: the scene green, black became bright green:
// PostProcessing's colour-grading LUT baked with its green axis upside down). The game's shaders are
// D3D11 programs: UNITY_UV_STARTS_AT_TOP is compiled into them (PostProcessing's fullscreen triangle
// flips v, ComputeScreenPos takes -1), and they expect what Unity does on D3D, Metal and Vulkan: the
// projection inverted while rendering into a RenderTexture, _ProjectionParams.x = -1 then, and clip
// y = +1 landing on the target's first row. Unity's GLES device does neither, because it sets
// GraphicsCaps.usesOpenGLTextureCoords (caps +0xe0; SystemInfo.graphicsUVStartsAtTop reads it).
// So: that flag is set to 0 in libunity (the store at +0xf5d9c4), and while a framebuffer object is
// bound for drawing, clip control puts the origin at the upper left (EXT_clip_control). A
// RenderTexture's rows then come out as on D3D, and the screen (framebuffer 0) stays as it is.
#define UB_UNITY_UVTOP_STORE 0xf5d9c4u  /* libunity 2022.3.62f3: mov w9, #1 before strb w9, [x27, #0xe0] */
#define UB_UNITY_UVTOP_STORE_2019_2 0x76f93cu  /* libunity 2019.2.15f1: orr w8, wzr, #1 before strb w8, [x19, #0xdc] */
static bool g_d3d_conventions;
static void (*r_glBindFramebuffer)(unsigned, unsigned);
static void (*p_glClipControl)(unsigned, unsigned);
static int g_clip_upper = -1;
// Run 107: the whole frame, UI included, upside down. Unity's GLES device draws the frame into a
// framebuffer object of its own and blits that to the window at the end; that object is the screen to
// Unity (no inverted projection), so it keeps the lower-left origin too. It is recognised by that
// blit (read framebuffer -> framebuffer 0) and from then on treated like framebuffer 0.
static unsigned g_draw_fbo, g_read_fbo, g_screen_fbo;
static bool g_window_upper_left = true;  // 2022.3; 2019.2: lower-left (see patch_uv_starts_at_top)
static void (*r_glBlitFramebuffer)(int, int, int, int, int, int, int, int, unsigned, unsigned);

// Run 110: almost every object see-through. ANGLE's upper-left clip origin flips the winding of what
// is drawn, and the front face did not follow: the back faces were drawn and the front ones culled. So
// while the origin is upper-left, the engine's glFrontFace is given the other way round.
static void (*r_glFrontFace)(unsigned);
static unsigned g_front_face = 0x0901;  /* GL_CCW, GL's default */
static void apply_front_face(void)
{
    if (!r_glFrontFace) r_glFrontFace = g_bionic_dlsym ? (void (*)(unsigned))g_bionic_dlsym(g_gl_handle, "glFrontFace") : NULL;
    if (!r_glFrontFace) return;
    const unsigned flipped = g_front_face == 0x0901 ? 0x0900 /* GL_CW */ : 0x0901;
    r_glFrontFace(g_clip_upper == 1 ? flipped : g_front_face);
}
static void w_glFrontFace(unsigned mode)
{
    g_front_face = mode;
    apply_front_face();
}

static void apply_clip_origin(void)
{
    if (!g_d3d_conventions || !p_glClipControl) return;
    // Run 108: Unity copies its back buffer to the window with a draw, not a blit, so it was never
    // recognised, and the frame stayed upside down. The window is drawn upper-left as well now: the
    // copy turns the back buffer's rows over once more, as on D3D, where every target is upper-left.
    const int upper = g_window_upper_left ? 1 : (g_draw_fbo != 0 && g_draw_fbo != g_screen_fbo);
    if (upper == g_clip_upper) return;
    p_glClipControl(upper ? 0x8CA2 /* GL_UPPER_LEFT */ : 0x8CA1 /* GL_LOWER_LEFT */, 0x935E /* GL_NEGATIVE_ONE_TO_ONE */);
    g_clip_upper = upper;
    apply_front_face();
}

static void w_glBlitFramebuffer(int sx0, int sy0, int sx1, int sy1, int dx0, int dy0, int dx1, int dy1, unsigned mask, unsigned filter)
{
    static atomic_int said;
    if (g_draw_fbo == 0 && g_read_fbo != 0 && g_read_fbo != g_screen_fbo) {
        line("gl: framebuffer %u is blitted to the window: Unity's back buffer, drawn with the lower-left origin from now on", g_read_fbo);
        g_screen_fbo = g_read_fbo;
    }
    if (atomic_fetch_add(&said, 1) < 6)
        line("gl: glBlitFramebuffer %u -> %u (%d,%d %d,%d -> %d,%d %d,%d) mask %#x", g_read_fbo, g_draw_fbo, sx0, sy0, sx1, sy1, dx0, dy0, dx1, dy1, mask);
    r_glBlitFramebuffer(sx0, sy0, sx1, sy1, dx0, dy0, dx1, dy1, mask, filter);
}

// Run 120: the footprint grew ~1 MiB/s in small malloc blocks (VM tag 2: 80 MiB at 1 min, 764 MiB at
// 18 min) until iOS ended the app at ~4 GB. ANGLE's Metal backend autoreleases objects every frame
// (command buffers, descriptors), and Unity's GL worker is a plain pthread with no autorelease pool
// that is ever drained. So the thread that draws gets one, emptied each time it binds the window
// (once a frame, for the copy to the screen), between GL calls, where a run loop would drain it.
void *objc_autoreleasePoolPush(void);
void objc_autoreleasePoolPop(void *pool);
static __thread void *t_gl_pool;

static void w_glBindFramebuffer(unsigned target, unsigned fb)
{
    if (fb == 0 && (target == 0x8D40 || target == 0x8CA9)) {
        if (t_gl_pool) objc_autoreleasePoolPop(t_gl_pool);
        t_gl_pool = objc_autoreleasePoolPush();
    }
    r_glBindFramebuffer(target, fb);
    if (target == 0x8D40 /* GL_FRAMEBUFFER */ || target == 0x8CA8 /* GL_READ_FRAMEBUFFER */) g_read_fbo = fb;
    if (target == 0x8D40 || target == 0x8CA9 /* GL_DRAW_FRAMEBUFFER */) g_draw_fbo = fb;
    if (!g_d3d_conventions || (target != 0x8D40 /* GL_FRAMEBUFFER */ && target != 0x8CA9 /* GL_DRAW_FRAMEBUFFER */)) return;
    if (!p_glClipControl && g_bionic_dlsym) {
        p_glClipControl = (void (*)(unsigned, unsigned))g_bionic_dlsym(g_gl_handle, "glClipControlEXT");
        line("gl: glClipControlEXT %s: render targets drawn with the upper-left origin", p_glClipControl ? "found" : "MISSING");
        if (!p_glClipControl) g_d3d_conventions = false;
        if (!p_glClipControl) return;
    }
    apply_clip_origin();
}

// One instruction of libunity rewritten, only when it is the one expected (this exact libunity build);
// else nothing changes. Written through Husk's writable view of the code, or with mprotect.
static bool patch_unity_insn(tl_lib *unity, uint32_t offset, uint32_t want, uint32_t patched, const char *what)
{
    if (!unity) return false;
    uint32_t *at = (uint32_t *)((uint8_t *)tl_ld_lib_base(unity) + offset);
    if (*at != want) { line("%s: libunity+%#x holds %#x, not %#x: left as it is", what, offset, *at, want); return false; }
    if (tl_xmem_contains(at) && tl_xmem_is_rx(at)) {
        *(volatile uint32_t *)((uint8_t *)at + tl_xmem_delta()) = patched;
        tl_xmem_flush(at, 4);
    } else {
        const uintptr_t page = (uintptr_t)at & ~(uintptr_t)16383;
        if (mprotect((void *)page, 16384, PROT_READ | PROT_WRITE) != 0) { line("%s: cannot write libunity's code (errno %d)", what, errno); return false; }
        *at = patched;
        mprotect((void *)page, 16384, PROT_READ | PROT_EXEC);
        __builtin___clear_cache((char *)at, (char *)at + 4);
    }
    return *at == patched;
}

// Run 112: about 6 FPS with every thread mostly idle (UnityMain 20-34 % CPU, the GL worker 11-38 %,
// nothing else). Unity's Android frame pacing, Swappy, paces frames by Android's display timing
// (presentation timestamps, refresh periods from SwappyDisplayManager), which here are stand-ins. Swappy
// is switched off the way Unity does when it is not under an Activity: the check at +0x9cfd0c
// (cbnz x8 past the "Swappy is disabled when not running under Activity" branch) becomes a nop, so the
// flag at +0x187f274 is set. Unity then paces with eglSwapInterval.
#define UB_UNITY_SWAPPY_CHECK 0x9cfd0cu

// ---- performance settings on the engine's main thread (M8) -----------------------------------------
// Run 114: the GL worker is the bottleneck (86-95 % CPU, ~22 FPS). Shadows draw every caster again for
// each cascade, and on this device they were drawn wrong anyway (user, run 111). So shadows are off.
// Unity's main-thread-only setters are its icalls; their native functions come from libunity's icall
// table (names at +0x1777018, functions at +0x177db50, relocated by Husk's loader). Each is used only
// when the table entry points where this libunity build has it. The bridge runs the hook on UnityMain
// every 2 s (from inside an il2cpp call), so a setting the game puts back is turned off again.
#define UB_ICALL_FUNCS 0x177db50u
static tl_lib *g_unity_lib;
static void *unity_icall(unsigned index, uint32_t expect)
{
    if (!g_unity_lib) return NULL;
    uint8_t *base = (uint8_t *)tl_ld_lib_base(g_unity_lib);
    void *fn = *(void **)(base + UB_ICALL_FUNCS + 8u * index);
    return fn == (void *)(base + expect) ? fn : NULL;
}

static void quality_hook(void)
{
    // Run 115 died during start-up with no report: the first il2cpp call on UnityMain came long before
    // Unity had made its quality settings. So nothing happens until the game has drawn 300 frames.
    if (tl_unity_frames() < 300) return;
    static int said;
    int (*get_shadows)(void) = (int (*)(void))unity_icall(935, 0x56d10c);
    void (*set_shadows)(int) = (void (*)(int))unity_icall(936, 0x56d130);
    int (*get_aa)(void) = (int (*)(void))unity_icall(975, 0x56d5f0);
    int (*get_level)(void) = (int (*)(void))unity_icall(1034, 0x56dfec);
    if (!said++)
        line("quality (UnityMain): level %d, shadows %d, antiAliasing %d%s", get_level ? get_level() : -1,
             get_shadows ? get_shadows() : -1, get_aa ? get_aa() : -1,
             get_shadows && set_shadows ? "" : "; setters not found in this libunity: nothing changed");
    if (!get_shadows || !set_shadows) return;
    const int shadows = get_shadows();
    if (shadows != 0) {
        set_shadows(0);
        line("quality: shadows %d -> off (QualitySettings.shadows = Disable; they cost a draw per caster and cascade)", shadows);
    }
    // Run 116: ~34 FPS, the GL worker still at 78-93 %. More settings that cost whole extra passes:
    // soft particles make the camera render a depth texture (every opaque object once more), each pixel
    // light beyond the first draws every object it lights again (forward add pass), and realtime
    // reflection probes render the scene up to six times.
    int (*get_pixel)(void) = (int (*)(void))unity_icall(933, 0x56d0d0);
    void (*set_pixel)(int) = (void (*)(int))unity_icall(934, 0x56d0f4);
    bool (*get_soft)(void) = (bool (*)(void))unity_icall(967, 0x56d4f4);
    void (*set_soft)(bool) = (void (*)(bool))unity_icall(968, 0x56d518);
    bool (*get_probes)(void) = (bool (*)(void))unity_icall(986, 0x56d8e0);
    void (*set_probes)(bool) = (void (*)(bool))unity_icall(987, 0x56d904);
    if (get_soft && set_soft && get_soft()) { set_soft(false); line("quality: soft particles -> off (no camera depth pass for them)"); }
    if (get_pixel && set_pixel) {
        const int pixel = get_pixel();
        if (pixel > 1) { set_pixel(1); line("quality: pixel lights %d -> 1 (fewer forward-add passes)", pixel); }
    }
    if (get_probes && set_probes && get_probes()) { set_probes(false); line("quality: realtime reflection probes -> off"); }
    // Run 118: some drops are the GPU's (the GL worker waits 76-94 % for a drawable): 2x MSAA on an HDR
    // target of 2202x1119 doubles what is drawn and resolved every frame. Off.
    void (*set_aa)(int) = (void (*)(int))unity_icall(976, 0x56d614);
    if (get_aa && set_aa) {
        const int aa = get_aa();
        if (aa > 1) { set_aa(0); line("quality: antiAliasing %dx -> off (the GPU's share of the drops)", aa); }
    }
}

void ub_il2cpp_set_main_hook(void (*hook)(void));

// ---- video (M9) -------------------------------------------------------------------------------------
// Unity's Android VideoPlayer (AndroidVideoMedia<AndroidMediaNDK>) picks a decoder path when a clip is
// made (its constructor, +0xdf00a8): under Vulkan, hardware buffers (2) or plain buffers (1); otherwise
// a SurfaceTexture (0), whose frames are drawn from a GL_TEXTURE_EXTERNAL_OES texture by the Android-only
// Hidden/VideoDecodeAndroid shader. The Windows game's data has no such shader (and Husk no
// SurfaceTexture), so every clip stayed black. The branch at +0xdf00b4 (b.ne past the Vulkan case) becomes
// a jump to "path = 1": the codec decodes to buffers (engine/android_media: YUV420 planar), which Unity
// converts like any software decoder's frames (ConvertToYUVPlanar, Hidden/VideoDecode, which the game has).
#define UB_UNITY_VIDEO_PATH_BRANCH 0xdf00b4u

// The colour formats Unity's buffer path compares a codec's output with, read from Java statics
// (MediaCodecInfo.CodecCapabilities); Husk's framework classes know no such constants.
static void video_constants(void)
{
    static const struct { const char *cls, *name; int value; } k[] = {
        {"android/media/MediaCodecInfo$CodecCapabilities", "COLOR_FormatYUV420Planar", 19},
        {"android/media/MediaCodecInfo$CodecCapabilities", "COLOR_FormatYUV420SemiPlanar", 21},
        {"android/media/MediaCodecInfo$CodecCapabilities", "COLOR_QCOM_FormatYUV420SemiPlanar", 0x7fa30c00},
        {"android/media/MediaFormat", "COLOR_RANGE_FULL", 1},
        {"android/media/MediaFormat", "COLOR_STANDARD_BT709", 1},
        {"android/media/MediaFormat", "COLOR_STANDARD_BT601_PAL", 2},
        {"android/media/MediaFormat", "COLOR_STANDARD_BT601_NTSC", 4},
        {"android/media/MediaFormat", "COLOR_STANDARD_BT2020", 6},
    };
    for (size_t i = 0; i < sizeof(k) / sizeof(k[0]); i++) {
        jvalue v;
        v.j = 0;
        v.i = k[i].value;
        tl_jni_set_static_field(k[i].cls, k[i].name, "I", v);
    }
}

static void patch_uv_starts_at_top(tl_lib *unity)
{
    g_unity_lib = unity;
    g_d3d_conventions = patch_unity_insn(unity, UB_UNITY_UVTOP_STORE, 0x52800029u /* mov w9, #1 */,
                                         0x52800009u /* mov w9, #0 */, "D3D conventions");
    // The quality hook reads libunity 2022.3.62f3's icall table at fixed offsets: only for that build
    // (which the D3D-conventions instruction identifies). M10: other versions (2019.2) are left alone.
    if (g_d3d_conventions) {
        ub_il2cpp_set_main_hook(quality_hook);
    } else {
        line("quality hook: not this libunity build (2022.3.62f3 only); settings left as the game makes them");
        // M10: libunity 2019.2.15f1 (gles::InitCaps at +0x76f390) stores the same flag at caps+0xdc:
        // orr w8, wzr, #1 at +0x76f93c before strb w8, [x19, #0xdc].
        g_d3d_conventions = patch_unity_insn(unity, UB_UNITY_UVTOP_STORE_2019_2, 0x320003e8u /* orr w8, wzr, #1 */,
                                             0x52800008u /* mov w8, #0 */, "D3D conventions (2019.2)");
        // Run 139 (Town of Temptation, 2019.2): with the window upper-left as for 2022.3 the loading screen
        // came out upside down. 2019.2 draws the frame to the window itself (2022.3 copies its back
        // buffer there with a draw, run 108): the window keeps GL's lower-left origin, render targets
        // stay upper-left.
        if (g_d3d_conventions) g_window_upper_left = false;
    }
    line("D3D conventions: %s (GraphicsCaps.usesOpenGLTextureCoords = 0, render targets drawn upper-left)",
         g_d3d_conventions ? "on" : "off");
    const bool swappy_off = patch_unity_insn(unity, UB_UNITY_SWAPPY_CHECK, 0xb50000c8u /* cbnz x8, +0x18 */,
                                             0xd503201fu /* nop */, "Swappy");
    line("Swappy frame pacing: %s", swappy_off ? "off (Unity paces with eglSwapInterval)" : "left as it is");
    const bool video_buffers = patch_unity_insn(unity, UB_UNITY_VIDEO_PATH_BRANCH, 0x540000a1u /* b.ne +0x14 */,
                                                0x14000014u /* b +0x50: path = 1 */, "video decoder path");
    video_constants();
    line("video: %s", video_buffers ? "decoded to buffers (YUV420 planar), converted by Unity"
                                    : "left on Unity's SurfaceTexture path (no video)");
}

// M10 (run 141: pink images, no message from the release player): GLSL that does not compile or link is
// logged with ANGLE's info log and the start of the source, at most 24 times.
static void (*r_glCompileShader)(unsigned);
static void (*r_glLinkProgram)(unsigned);
static int g_gl_errors_logged;
static void gl_log_info(const char *what, unsigned id, int program)
{
    void (*get_iv)(unsigned, unsigned, int *) = (void (*)(unsigned, unsigned, int *))
        (g_bionic_dlsym ? g_bionic_dlsym(g_gl_handle, program ? "glGetProgramiv" : "glGetShaderiv") : NULL);
    void (*get_log)(unsigned, int, int *, char *) = (void (*)(unsigned, int, int *, char *))
        (g_bionic_dlsym ? g_bionic_dlsym(g_gl_handle, program ? "glGetProgramInfoLog" : "glGetShaderInfoLog") : NULL);
    if (!get_iv || !get_log) return;
    int ok = 1;
    get_iv(id, program ? 0x8B82 /* GL_LINK_STATUS */ : 0x8B81 /* GL_COMPILE_STATUS */, &ok);
    if (ok || g_gl_errors_logged >= 24) return;
    ++g_gl_errors_logged;
    char log[1600] = {0};
    int len = 0;
    get_log(id, (int)sizeof(log) - 1, &len, log);
    for (char *c = log; *c; c++) if (*c == '\n') *c = ' ';
    line("GL %s %u failed: %s", what, id, log);
    if (!program) {
        void (*get_src)(unsigned, int, int *, char *) = (void (*)(unsigned, int, int *, char *))
            (g_bionic_dlsym ? g_bionic_dlsym(g_gl_handle, "glGetShaderSource") : NULL);
        if (get_src) {
            char src[900] = {0};
            get_src(id, (int)sizeof(src) - 1, &len, src);
            for (char *c = src; *c; c++) if (*c == '\n') *c = '|';
            line("GL   source: %s", src);
        }
    }
}
static void w_glCompileShader(unsigned shader)
{
    r_glCompileShader(shader);
    gl_log_info("shader", shader, 0);
}
static void w_glLinkProgram(unsigned program)
{
    r_glLinkProgram(program);
    gl_log_info("program", program, 1);
}

static int (*r_eglSwapInterval)(void *display, int interval);
static int ub_eglSwapInterval(void *display, int interval);
void ub_gpu_timing_install(void);
void ub_gpu_timing_take(double *busy_ms, double *sum_ms, double *max_ms, unsigned long *buffers);
int ub_thermal_state(void);

static void *ub_dlsym(void *handle, const char *name)
{
    if (handle == &g_il2cpp_handle) {
        void *fn = ub_il2cpp_symbol(name);
        ++g_il2cpp_syms;
        if (!fn && g_il2cpp_missing++ < 16) line("dlsym(libil2cpp.so, %s): not exported by GameAssembly.dll", name);
        return fn;
    }
    void *r = g_bionic_dlsym ? g_bionic_dlsym(handle, name) : NULL;
    if (r && name && !strcmp(name, "glGetInternalformativ")) {
        g_gl_handle = handle;
        r_glGetInternalformativ = (void (*)(unsigned, unsigned, unsigned, int, int *))r;
        return (void *)w_glGetInternalformativ;
    }
    if (r && name && !strcmp(name, "glFrontFace")) {
        r_glFrontFace = (void (*)(unsigned))r;
        return (void *)w_glFrontFace;
    }
    if (r && name && !strcmp(name, "glBlitFramebuffer")) {
        r_glBlitFramebuffer = (void (*)(int, int, int, int, int, int, int, int, unsigned, unsigned))r;
        return (void *)w_glBlitFramebuffer;
    }
    if (r && name && !strcmp(name, "glBindFramebuffer")) {
        if (!g_gl_handle) g_gl_handle = handle;
        r_glBindFramebuffer = (void (*)(unsigned, unsigned))r;
        return (void *)w_glBindFramebuffer;
    }
    if (r && name && !strcmp(name, "glCompileShader")) {
        if (!g_gl_handle) g_gl_handle = handle;
        r_glCompileShader = (void (*)(unsigned))r;
        return (void *)w_glCompileShader;
    }
    if (r && name && !strcmp(name, "glLinkProgram")) {
        if (!g_gl_handle) g_gl_handle = handle;
        r_glLinkProgram = (void (*)(unsigned))r;
        return (void *)w_glLinkProgram;
    }
    if (r && name && !strcmp(name, "glGetString")) {
        r_glGetString = (const unsigned char *(*)(unsigned))r;
        return (void *)w_glGetString;
    }
    if (r && name && !strcmp(name, "glCheckFramebufferStatus")) {
        if (!g_gl_handle) g_gl_handle = handle;
        r_glCheckFramebufferStatus = (unsigned (*)(unsigned))r;
        return (void *)w_glCheckFramebufferStatus;
    }
    if (r && name && !strcmp(name, "eglSwapInterval")) {
        r_eglSwapInterval = (int (*)(void *, int))r;
        return (void *)ub_eglSwapInterval;
    }
    // A global lookup of an il2cpp_* name: libil2cpp.so is not loaded in Husk's namespace, so answer it here.
    if (!r && name && !strncmp(name, "il2cpp_", 7) && handle == NULL) r = ub_il2cpp_symbol(name);
    return r;
}

// ---- the synthetic APK -------------------------------------------------------------------------
// A stored (uncompressed) zip, written by streaming each file twice (CRC, then data), so files of any
// size up to the zip32 limits work. Each entry's data starts on a 16 KiB boundary (padding in the
// local header's extra field, Android's 0xd935 tag), as zipalign -P 16 lays out an APK.

typedef struct {
    char name[600];   // entry name in the APK
    char path[1100];  // source file
    uint64_t size;
    long mtime;
    uint32_t crc;
    uint64_t offset;  // of the local header
    int64_t patch_at;  // file offset of a 4-byte rewrite applied while copying, or -1
    uint8_t patch[4];
} apk_entry;

static apk_entry *g_entries;
static int g_nentries, g_capentries;

static bool add_entry(const char *name, const char *path)
{
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) return false;
    if (g_nentries == g_capentries) {
        g_capentries = g_capentries ? g_capentries * 2 : 64;
        g_entries = realloc(g_entries, sizeof(apk_entry) * (size_t)g_capentries);
    }
    apk_entry *e = &g_entries[g_nentries++];
    memset(e, 0, sizeof(*e));
    snprintf(e->name, sizeof(e->name), "%s", name);
    snprintf(e->path, sizeof(e->path), "%s", path);
    e->size = (uint64_t)st.st_size;
    e->mtime = (long)st.st_mtime;
    e->patch_at = -1;
    return true;
}

// Unity's serialized files (globalgamemanagers, level*, *.assets, ...) record the build target they
// were made for, and the Android player refuses another one ("created for another build target",
// 19 = StandaloneWindows64). The field follows the Unity version string at the start of the
// metadata. If `path` is such a file built for a desktop target, the entry's copy in the APK says
// Android (13) instead; the game's own file is not changed. Header (big-endian): metadataSize,
// fileSize, version, dataOffset; from version 9 an endianness byte + 3 reserved; from 22 another
// 4 + 8 + 8 + 8 bytes. Then the version string and the int32 target (in the file's endianness).
static void plan_platform_patch(apk_entry *e)
{
    FILE *f = fopen(e->path, "rb");
    if (!f) return;
    uint8_t h[160];
    const size_t n = fread(h, 1, sizeof(h), f);
    fclose(f);
    if (n < 48) return;
    const uint32_t version = (uint32_t)h[8] << 24 | (uint32_t)h[9] << 16 | (uint32_t)h[10] << 8 | h[11];
    if (version < 9 || version > 30) return;
    const size_t header = version >= 22 ? 48 : 20;
    const bool big = h[16] != 0;
    size_t end = header;
    while (end < n && h[end] != 0) {
        if (!((h[end] >= '0' && h[end] <= '9') || h[end] == '.' || (h[end] >= 'a' && h[end] <= 'z'))) return;
        ++end;
    }
    // A Unity version like "2021.3.18f1": digits first, a dot, terminated in the bytes read.
    if (end >= n || end + 5 > n || end - header < 5 || h[header] < '1' || h[header] > '9' || !memchr(h + header, '.', end - header)) return;
    const size_t at = end + 1;
    const uint8_t *t = h + at;
    const uint32_t target = big ? ((uint32_t)t[0] << 24 | (uint32_t)t[1] << 16 | (uint32_t)t[2] << 8 | t[3])
                                : ((uint32_t)t[3] << 24 | (uint32_t)t[2] << 16 | (uint32_t)t[1] << 8 | t[0]);
    // Desktop targets: 2 StandaloneOSX, 5 StandaloneWindows, 19 StandaloneWindows64, 24 StandaloneLinux64.
    if (target != 2 && target != 5 && target != 19 && target != 24) return;
    const uint32_t android = 13;
    for (int i = 0; i < 4; i++) e->patch[i] = (uint8_t)(big ? android >> (24 - 8 * i) : android >> (8 * i));
    e->patch_at = (int64_t)at;
    static int logged;
    if (logged++ < 3) line("  %s: build target %u -> 13 (Android) in the APK copy", e->name, target);
}

// Applies an entry's planned rewrite to the chunk [pos, pos + n) of its file.
static void apply_patch(const apk_entry *e, uint8_t *buf, uint64_t pos, size_t n)
{
    if (e->patch_at < 0) return;
    for (int i = 0; i < 4; i++) {
        const uint64_t at = (uint64_t)e->patch_at + (uint64_t)i;
        if (at >= pos && at < pos + n) buf[at - pos] = e->patch[i];
    }
}

// M4d: Shader objects that carry D3D11 programs only get GLES3x ones (engine/shader_gles3.h), and a
// desktop BuildSettings' graphics API list becomes [OpenGLES3] (else the Android player falls back
// to GLES2 and asks for platform 5 programs), in a converted copy at <unity_dir>/shaders/<entry name>;
// the entry then points at the copy. A stamp next
// to it (<copy>.src: converter version, source path, size, mtime, result) keeps the work to the first
// run, and remembers files with nothing to convert too.
static void shader_note(const char *s) { line("  shaders:   %s", s); }

// A path as the caches compare it: from the app's Documents folder on. The part before holds the data
// container's UUID, which a reinstall changes (run 74 -> 75), and would make every stamp stale.
static const char *stable_path(const char *path)
{
    const char *docs = strstr(path, "/Documents/");
    return docs ? docs : path;
}

static void convert_shaders(const char *unity_dir, int first)
{
    char dir[1100];
    snprintf(dir, sizeof(dir), "%s/shaders", unity_dir);
    mkdir(dir, 0755);
    int converted = 0, cached = 0;
    // Decoded texture data a converted file streams from (<copy>.ub.resS), added once the loop is done
    // (add_entry may move g_entries).
    enum { kMaxResources = 64 };
    char res_names[kMaxResources][600], res_paths[kMaxResources][1100];
    int nres = 0;
    const int last = g_nentries;
    for (int i = first; i < last; i++) {
        apk_entry *e = &g_entries[i];
        const char *base = strrchr(e->name, '/');
        base = base ? base + 1 : e->name;
        // Serialized files: no extension (level0, globalgamemanagers, unity default resources) or .assets.
        const char *dot = strrchr(base, '.');
        if (dot && strcmp(dot, ".assets") != 0 && strcmp(dot, ".bundle") != 0) continue;  // .bundle: M6, Addressables
        if (!strncmp(e->name, "assets/bin/Data/Managed/", 24)) continue;
        char dst[1100], stamp[1110], want[1400], have[1400] = "";
        // Files in a subfolder get a folder of their own: Resources/unity default resources and the
        // Android "unity default resources" share a name and would take turns overwriting one stamp
        // (run 77: converted again on every start). The base name stays, since a converted file names
        // its decoded texture data "<base>.ub.resS".
        const char *rel = !strncmp(e->name, "assets/bin/Data/", 16) ? e->name + 16 : e->name;
        if (base > rel) {
            char sub[600];
            snprintf(sub, sizeof(sub), "%.*s", (int)(base - 1 - rel), rel);
            for (char *c = sub; *c; c++) if (*c == '/') *c = '_';
            snprintf(dst, sizeof(dst), "%s/%s", dir, sub);
            mkdir(dst, 0755);
            snprintf(dst, sizeof(dst), "%s/%s/%s", dir, sub, base);
        } else {
            snprintf(dst, sizeof(dst), "%s/%s", dir, base);
        }
        snprintf(stamp, sizeof(stamp), "%s.src", dst);
        snprintf(want, sizeof(want), "v%d\t%s\t%llu\t%ld\t", ub_shader_import_version(), stable_path(e->path),
                 (unsigned long long)e->size, e->mtime);
        char said[600] = "";  // the import's summary of this file, kept in the stamp's second line
        FILE *sf = fopen(stamp, "rb");
        if (sf) {
            if (!fgets(have, sizeof(have), sf)) have[0] = 0;
            if (!fgets(said, sizeof(said), sf)) said[0] = 0;
            fclose(sf);
        }
        said[strcspn(said, "\n")] = 0;
        struct stat sd;
        int result;
        if (!strncmp(have, want, strlen(want))) {
            result = have[strlen(want)] == '1' && stat(dst, &sd) == 0 ? 1 : 0;
            if (result) ++cached;
            if (said[0]) line("  shaders: %s (cached): %s", e->name, said);
        } else {
            char log[600] = "";
            line("  shaders: converting %s (%llu MiB) ...", e->name, (unsigned long long)(e->size >> 20));
            result = ub_shader_import(e->path, dst, log, sizeof(log), shader_note);
            line("  shaders: %s: %s", e->name, log);
            if (result < 0) continue;  // no stamp: tried again next time
            sf = fopen(stamp, "wb");
            if (sf) { fprintf(sf, "%s%d\n%s\n", want, result, log); fclose(sf); }
            if (result) ++converted;
        }
        if (result != 1 || stat(dst, &sd) != 0) continue;
        snprintf(e->path, sizeof(e->path), "%s", dst);
        e->size = (uint64_t)sd.st_size;
        e->mtime = (long)sd.st_mtime;
        char res[1110];
        snprintf(res, sizeof(res), "%s.ub.resS", dst);
        if (nres < kMaxResources && stat(res, &sd) == 0) {
            snprintf(res_paths[nres], sizeof(res_paths[nres]), "%s", res);
            snprintf(res_names[nres], sizeof(res_names[nres]), "%s.ub.resS", e->name);
            ++nres;
        }
    }
    for (int k = 0; k < nres; k++)
        if (add_entry(res_names[k], res_paths[k])) line("  textures: %s added (converted texture data)", res_names[k]);
    line("  shaders: %d files converted now, %d from the cache", converted, cached);
}

// Every file under `dir` as `prefix/<relative path>`, skipping top-level folders in `skip`.
static void add_tree(const char *dir, const char *prefix, const char *const *skip, int depth)
{
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *de;
    while ((de = readdir(d))) {
        if (de->d_name[0] == '.') continue;
        bool skipped = false;
        for (int i = 0; depth == 0 && skip && skip[i]; i++) if (!strcmp(de->d_name, skip[i])) skipped = true;
        if (skipped) continue;
        char path[1100], name[600];
        snprintf(path, sizeof(path), "%s/%s", dir, de->d_name);
        snprintf(name, sizeof(name), "%s/%s", prefix, de->d_name);
        struct stat st;
        if (stat(path, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) add_tree(path, name, skip, depth + 1);
        else add_entry(name, path);
    }
    closedir(d);
}

static void put16(FILE *f, uint16_t v) { fputc(v & 0xff, f); fputc(v >> 8, f); }
static void put32(FILE *f, uint32_t v) { put16(f, (uint16_t)v); put16(f, (uint16_t)(v >> 16)); }

static bool file_crc(const apk_entry *e, uint32_t *crc)
{
    FILE *f = fopen(e->path, "rb");
    if (!f) return false;
    static uint8_t buf[1 << 20];
    uLong c = crc32(0, NULL, 0);
    size_t n;
    uint64_t pos = 0;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) {
        apply_patch(e, buf, pos, n);
        c = crc32(c, buf, (uInt)n);
        pos += n;
    }
    const bool ok = !ferror(f);
    fclose(f);
    *crc = (uint32_t)c;
    return ok;
}

static bool copy_file(FILE *out, const apk_entry *e)
{
    FILE *f = fopen(e->path, "rb");
    if (!f) return false;
    static uint8_t buf[1 << 20];
    size_t n;
    bool ok = true;
    uint64_t pos = 0;
    while (ok && (n = fread(buf, 1, sizeof(buf), f)) > 0) {
        apply_patch(e, buf, pos, n);
        ok = fwrite(buf, 1, n, out) == n;
        pos += n;
    }
    ok = ok && !ferror(f);
    fclose(f);
    return ok;
}

static bool write_apk(const char *apk)
{
    char tmp[1100];
    snprintf(tmp, sizeof(tmp), "%s.tmp", apk);
    FILE *f = fopen(tmp, "wb");
    if (!f) return false;
    bool ok = true;
    for (int i = 0; i < g_nentries && ok; i++) {
        apk_entry *e = &g_entries[i];
        ok = file_crc(e, &e->crc);
        e->offset = (uint64_t)ftello(f);
        if (e->size >= 0xffffffffull || e->offset >= 0xffffffffull) { line("%s: past the zip32 limits (4 GiB)", e->name); ok = false; break; }
        const size_t nlen = strlen(e->name);
        size_t pad = (16384 - (e->offset + 30 + nlen) % 16384) % 16384;
        if (pad && pad < 4) pad += 16384;  // room for the extra field's own header
        put32(f, 0x04034b50); put16(f, 10); put16(f, 0); put16(f, 0); put16(f, 0); put16(f, 0);
        put32(f, e->crc); put32(f, (uint32_t)e->size); put32(f, (uint32_t)e->size);
        put16(f, (uint16_t)nlen); put16(f, (uint16_t)pad);
        fwrite(e->name, 1, nlen, f);
        if (pad) {
            put16(f, 0xd935); put16(f, (uint16_t)(pad - 4));
            for (size_t k = 4; k < pad; k++) fputc(0, f);
        }
        ok = ok && copy_file(f, e);
    }
    const uint64_t cd = (uint64_t)ftello(f);
    for (int i = 0; i < g_nentries && ok; i++) {
        const apk_entry *e = &g_entries[i];
        const size_t nlen = strlen(e->name);
        put32(f, 0x02014b50); put16(f, 20); put16(f, 10); put16(f, 0); put16(f, 0); put16(f, 0); put16(f, 0);
        put32(f, e->crc); put32(f, (uint32_t)e->size); put32(f, (uint32_t)e->size);
        put16(f, (uint16_t)nlen); put16(f, 0); put16(f, 0); put16(f, 0); put16(f, 0); put32(f, 0);
        put32(f, (uint32_t)e->offset);
        fwrite(e->name, 1, nlen, f);
    }
    const uint64_t end = (uint64_t)ftello(f);
    if (ok && (g_nentries > 0xffff || end >= 0xffffffffull)) { line("APK past the zip32 limits"); ok = false; }
    put32(f, 0x06054b50); put16(f, 0); put16(f, 0); put16(f, (uint16_t)g_nentries); put16(f, (uint16_t)g_nentries);
    put32(f, (uint32_t)(end - cd)); put32(f, (uint32_t)cd); put16(f, 0);
    ok = ok && !ferror(f);
    fclose(f);
    if (!ok) { remove(tmp); return false; }
    return rename(tmp, apk) == 0;
}

// The inputs as one line per entry; an APK whose recorded inputs match is not written again.
static char *inputs_text(void)
{
    size_t cap = 256 + (size_t)g_nentries * 1800, len = 0;
    char *t = malloc(cap);
    len = (size_t)snprintf(t, cap, "apk-format 2\n");  // bump when the APK's contents change for the same inputs
    for (int i = 0; i < g_nentries; i++)
        len += (size_t)snprintf(t + len, cap - len, "%s\t%s\t%llu\t%ld\t%lld\n", g_entries[i].name, stable_path(g_entries[i].path),
                                (unsigned long long)g_entries[i].size, g_entries[i].mtime, (long long)g_entries[i].patch_at);
    return t;
}

// Writes <unity_dir>/base.apk: classes.dex (Unity's Java side: UnityPlayer, NativeLoader, ..., which
// Husk's Dalvik runs), libmain.so and libunity.so under lib/arm64-v8a/, and, when game_data is given,
// that <Game>_Data folder as assets/bin/Data/ (its il2cpp_data as Managed/, the Android layout;
// without the Windows Plugins). A file named "unity default resources" in
// unity_dir (from Unity's Android player) takes the place of the game's Windows copy.
// Removes `dir` and everything under it; the bytes of the files removed.
static uint64_t remove_tree(const char *dir)
{
    uint64_t bytes = 0;
    DIR *d = opendir(dir);
    if (!d) return 0;
    struct dirent *de;
    while ((de = readdir(d))) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        char path[1100];
        snprintf(path, sizeof(path), "%s/%s", dir, de->d_name);
        struct stat st;
        if (lstat(path, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            bytes += remove_tree(path);
        } else if (unlink(path) == 0) {
            bytes += (uint64_t)st.st_size;
        }
    }
    closedir(d);
    rmdir(dir);
    return bytes;
}

static bool make_apk(const char *unity_dir, const char *game_data, char *apk, size_t apkcap)
{
    g_nentries = 0;
    char *sources = NULL;
    char sources_stamp[1120] = "", have_sources[64] = "";
    snprintf(apk, apkcap, "%s/base.apk", unity_dir);
    char p[1100];
    snprintf(p, sizeof(p), "%s/classes.dex", unity_dir);
    if (!add_entry("classes.dex", p)) line("  classes.dex: not there (Unity's Java classes; JNI_OnLoad will not find NativeLoader)");
    static const char *const libs[] = {"libmain.so", "libunity.so"};
    for (int i = 0; i < 2; i++) {
        char name[64];
        snprintf(p, sizeof(p), "%s/%s", unity_dir, libs[i]);
        snprintf(name, sizeof(name), "lib/arm64-v8a/%s", libs[i]);
        if (!add_entry(name, p)) { line("missing %s", p); return false; }
    }
    if (game_data) {
        static const char *const skip[] = {"il2cpp_data", "Plugins", "StreamingAssets", NULL};
        const int before = g_nentries;
        add_tree(game_data, "assets/bin/Data", skip, 0);
        // StreamingAssets: <Game>_Data/StreamingAssets on Windows, the APK's assets/ itself on Android
        // (Application.streamingAssetsPath = jar:file://<apk>!/assets). Addressables reads
        // {streamingAssetsPath}/aa/settings.json and its catalog and bundles from there (run 83: 404 for
        // assets/aa/settings.json, then "No Locale could be selected").
        snprintf(p, sizeof(p), "%s/StreamingAssets", game_data);
        add_tree(p, "assets", NULL, 0);
        // il2cpp's data (Metadata/, Resources/): <Game>_Data/il2cpp_data on Windows, assets/bin/Data/Managed
        // on Android, which the engine copies to files/il2cpp before it starts il2cpp ("Not enough
        // storage space to install required resources" when it is missing).
        snprintf(p, sizeof(p), "%s/il2cpp_data", game_data);
        add_tree(p, "assets/bin/Data/Managed", NULL, 0);
        // An Android build carries the app's GUID here; the engine logs an error without it.
        snprintf(p, sizeof(p), "%s/unity_app_guid", unity_dir);
        struct stat sg;
        if (stat(p, &sg) != 0) {
            FILE *g = fopen(p, "wb");
            if (g) { fputs("0c2a4f1e7b3d4e5f9a8b6c7d1e2f3a4b", g); fclose(g); }
        }
        add_entry("assets/bin/Data/unity_app_guid", p);
        // The engine's built-in resources (error shader, default materials, fonts): on Windows in
        // <Game>_Data/Resources/, on Android at assets/bin/Data/ itself. Unity's Android copy carries
        // the GLES3 shader programs; the game's Windows copy only D3D11 ones, so the engine loads it
        // but cannot draw with its shaders.
        static const char *const kDefaultRes = "assets/bin/Data/unity default resources";
        snprintf(p, sizeof(p), "%s/unity default resources", unity_dir);
        if (add_entry(kDefaultRes, p)) {
            line("  unity default resources: Unity's Android copy");
        } else {
            snprintf(p, sizeof(p), "%s/Resources/unity default resources", game_data);
            if (add_entry(kDefaultRes, p))
                line("  unity default resources: the game's Windows copy (D3D11 shaders only; put Unity's Android "
                     "copy into Documents/Unity for GLES3)");
            else
                line("  unity default resources: none (the engine will not find its error shader)");
        }
        // M8: the APK holds a full copy of the game (Snapshot!: 3.6 GB). If it was written from these
        // same sources by this converter, it is used as it is: no conversion, no copies (run 101: the
        // iPhone ran out of space, errno 28, with the game, its converted copies and the APK side by side).
        sources = inputs_text();
        snprintf(sources_stamp, sizeof(sources_stamp), "%s.sources", apk);
        snprintf(have_sources, sizeof(have_sources), "import v%d\n", ub_shader_import_version());
        {
            struct stat sa;
            FILE *sf = fopen(sources_stamp, "rb");
            bool same = false;
            if (sf && stat(apk, &sa) == 0) {
                const size_t hn = strlen(have_sources), n = strlen(sources);
                char *buf = malloc(hn + n + 2);
                const size_t got = fread(buf, 1, hn + n + 1, sf);
                same = got == hn + n && !memcmp(buf, have_sources, hn) && !memcmp(buf + hn, sources, n);
                free(buf);
            }
            if (sf) fclose(sf);
            if (same) {
                line("APK up to date (game files unchanged since it was written): %s (%lld bytes)", apk,
                     (long long)sa.st_size);
                free(sources);
                return true;
            }
        }
        remove(sources_stamp);
        convert_shaders(unity_dir, before);
        int patched = 0;
        for (int i = before; i < g_nentries; i++) {
            plan_platform_patch(&g_entries[i]);
            if (g_entries[i].patch_at >= 0) ++patched;
        }
        line("  %d serialized files rewritten to build target Android (13)", patched);
        uint64_t bytes = 0;
        for (int i = before; i < g_nentries; i++) bytes += g_entries[i].size;
        line("  game data: %d files, %llu MiB as assets/bin/Data", g_nentries - before, (unsigned long long)(bytes >> 20));
        // Enough room for the APK? An old one is replaced, so its size counts as free.
        struct statvfs fs;
        struct stat old_apk;
        if (statvfs(unity_dir, &fs) == 0) {
            uint64_t free_bytes = (uint64_t)fs.f_bavail * (uint64_t)fs.f_frsize;
            if (stat(apk, &old_apk) == 0) free_bytes += (uint64_t)old_apk.st_size;
            const uint64_t need = bytes + (64ull << 20);
            line("  storage: %llu MiB free, the APK needs about %llu MiB", (unsigned long long)(free_bytes >> 20),
                 (unsigned long long)(need >> 20));
            if (free_bytes < need) {
                line("NOT ENOUGH STORAGE: free %llu MiB more on the iPhone (Settings > General > iPhone Storage), "
                     "then start again. Converted files are kept, so the next start goes faster.",
                     (unsigned long long)((need - free_bytes) >> 20));
                free(sources);
                return false;
            }
        }
    }
    char *want = inputs_text();
    char stamp[1110];
    snprintf(stamp, sizeof(stamp), "%s.inputs", apk);
    bool fresh = false;
    struct stat sa;
    FILE *sf = fopen(stamp, "rb");
    if (sf && stat(apk, &sa) == 0) {
        size_t n = strlen(want);
        char *have = malloc(n + 2);
        size_t got = fread(have, 1, n + 1, sf);
        fresh = got == n && !memcmp(have, want, n);
        free(have);
    }
    if (sf) fclose(sf);
    bool ok = true;
    if (fresh) {
        line("APK up to date: %s (%lld bytes, %d entries)", apk, (long long)sa.st_size, g_nentries);
    } else {
        ok = write_apk(apk);
        if (ok && stat(apk, &sa) == 0) {
            line("APK written: %s (%lld bytes, %d entries)", apk, (long long)sa.st_size, g_nentries);
            FILE *w = fopen(stamp, "wb");
            if (w) { fputs(want, w); fclose(w); }
        } else {
            const int err = errno;
            line("could not write %s (errno %d%s)", apk, err, err == 28 ? ": the iPhone's storage is full" : "");
        }
    }
    free(want);
    if (ok && game_data) {
        // The converted copies are in the APK now: removed with their stamps (a stamp without its copy
        // would read as "nothing to convert"). The sources stamp lets the next start skip all of it.
        char dir[1100];
        snprintf(dir, sizeof(dir), "%s/shaders", unity_dir);
        uint64_t freed = remove_tree(dir);
        line("  converted copies removed (%llu MiB freed; the APK holds them)", (unsigned long long)(freed >> 20));
        FILE *w = fopen(sources_stamp, "wb");
        if (w) { fputs(have_sources, w); fputs(sources, w); fclose(w); }
    }
    if (game_data) free(sources);
    return ok;
}

// ---- Android threads report their faults too --------------------------------------------------

typedef int (*pthread_create_fn)(void *, const void *, void *(*)(void *), void *);
static pthread_create_fn g_bionic_pthread_create;
typedef struct { void *(*fn)(void *); void *arg; } thread_start;

static void *thread_trampoline(void *p)
{
    thread_start s = *(thread_start *)p;
    free(p);
    ub_unity_thread_enter();
    void *r = s.fn(s.arg);
    ub_unity_thread_leave();
    return r;
}

static int g_threads;  // started by the Android libraries

static int ub_pthread_create(void *thread, const void *attr, void *(*fn)(void *), void *arg)
{
    __atomic_add_fetch(&g_threads, 1, __ATOMIC_RELAXED);
    thread_start *s = malloc(sizeof(*s));
    if (!s) return 12;  // ENOMEM
    s->fn = fn;
    s->arg = arg;
    const int r = g_bionic_pthread_create(thread, attr, thread_trampoline, s);
    if (r != 0) free(s);
    return r;
}

// ---- fewer cores ----------------------------------------------------------------------------------
// The engine starts a job worker per core but one (and per-thread allocators with their own 256 MiB
// regions, below), which the address space of an app without the extended-virtual-addressing
// entitlement cannot hold (M3f). Husk reports TL_NCPU cores in sysconf and /proc and /sys; its
// sched_getaffinity, where Unity reads its big.LITTLE mask, does not, hence this one.
// M8: 4 since run 114. The app has the extended-virtual-addressing entitlement granted now (over 400 GB
// of address space in the logs), so the regions fit, and Unity gets job workers for animation,
// culling and skinning beside UnityMain (run 113: one job worker, UnityMain at 45-70 %).
#define UB_NCPU "4"
// eglSwapInterval: QualitySettings.vSyncCount reaches EGL as the swap interval. Desktop quality levels ask for
// 2 (Town of Temptation's "Ultra": every second vblank), which on the iPhone's 60 Hz display means 30 FPS
// (run 159: 60 FPS at first, then settling at 30). Intervals above 1 are taken as 1.
static int ub_eglSwapInterval(void *display, int interval)
{
    static int logged;
    if (interval > 1) {
        if (logged++ < 4) line("eglSwapInterval(%d) -> 1 (vSyncCount %d would halve the frame rate)", interval, interval);
        interval = 1;
    }
    if (!r_eglSwapInterval) r_eglSwapInterval = (int (*)(void *, int))tl_bionic_find("eglSwapInterval");
    return r_eglSwapInterval ? r_eglSwapInterval(display, interval) : 1;
}

static int ub_sched_getaffinity(int pid, size_t size, void *mask)
{
    (void)pid;
    memset(mask, 0, size);
    const long n = atol(getenv("TL_NCPU") ? getenv("TL_NCPU") : UB_NCPU);
    for (long i = 0; i < n && (size_t)(i / 8) < size; i++) ((uint8_t *)mask)[i / 8] |= (uint8_t)(1u << (i % 8));
    return 0;
}

// ---- Unity's 256 MiB regions, reserved as far as they are used ----------------------------------
// Unity's low-level virtual-memory allocator gives each of its allocators a region of 256 MiB aligned
// to 256 MiB (it keys ownership by address >> 28). Baselib reserves one as twice that less a page (an
// mmap of 0x1fffc000, PROT_NONE) and unmaps the edges outside the aligned window. An app without the
// extended-virtual-addressing entitlement has ~8 GiB beside the shared cache (M3f), and the engine
// wants ~16 regions, 4 GiB, while committing at most the first 16 MiB of each, always from the start.
// So such a request gets an aligned window whose first UB_REGION_HEAD bytes are reserved (vm_map with
// an alignment mask: Baselib finds it aligned and skips the front unmap); the rest stays unmapped and
// is mapped, in UB_REGION_STEP steps from the reserved end, when the engine commits there (mprotect).
// That extension asks for a fixed range and fails, as an out-of-memory commit, if something else got
// there first. munmap and madvise only ever touch what is mapped here; the tail Baselib unmaps after
// the reservation was never mapped and is ignored.
typedef void *(*mmap_fn)(void *, size_t, int, int, int, long);
typedef int (*munmap_fn)(void *, size_t);
typedef int (*mprotect_fn)(void *, size_t, int);
typedef int (*madvise_fn)(void *, size_t, int);
static mmap_fn g_bionic_mmap;
static munmap_fn g_bionic_munmap;
static mprotect_fn g_bionic_mprotect;
static madvise_fn g_bionic_madvise;
// How much of a window is reserved up front. The whole window (M8): the rest used to be mapped on demand
// by ub_mprotect, which can fail once another mapping has landed behind the head ("no room to commit",
// run 94: a 64 MiB allocation at start-up, as soon as mprotect was really interposed). The head was 64
// MiB when the app's address space was a few GB (M3f). It now has about 63 GB with 50+ GB free, and a
// reservation without access costs no memory. Should a full window not fit, Husk's own mmap reserves
// the whole request anyway.
#define UB_REGION_HEAD ((size_t)1 << 40)  /* no limit: the window itself */
#define UB_REGION_STEP ((uintptr_t)16 << 20)
#define UB_MAX_REGIONS 256
// base..base+size: what the engine believes it owns (window plus Baselib's tail); base..mapped_end: mapped.
static struct { uintptr_t base, window, size, mapped_end; } g_regions[UB_MAX_REGIONS];
static pthread_mutex_t g_regions_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_aligned, g_aligned_failed, g_extended, g_extend_failed;

// The window size R if (len, prot, flags) is "R aligned to R" in Baselib's form: len = 2R - page, R a
// power of two of at least 64 MiB, an anonymous private reservation with no address asked for.
static size_t aligned_request(void *addr, size_t len, int prot, int flags, int fd)
{
    if (addr || prot != 0 || fd != -1 || flags != 0x22) return 0;  // MAP_PRIVATE | MAP_ANONYMOUS
    static const size_t pages[] = {4096, 16384, 65536};
    for (int i = 0; i < 3; i++) {
        const size_t r = (len + pages[i]) / 2;
        if ((len + pages[i]) % 2 == 0 && r >= ((size_t)64 << 20) && (r & (r - 1)) == 0) return r;
    }
    return 0;
}

// Reserves (no access) `size` bytes at an address aligned to `align`, or exactly at `at` (align 0).
static uintptr_t reserve(uintptr_t at, size_t size, size_t align)
{
#ifdef __APPLE__
    vm_address_t a = at;
    if (vm_map(mach_task_self(), &a, size, align ? align - 1 : 0, align ? VM_FLAGS_ANYWHERE : VM_FLAGS_FIXED,
               MACH_PORT_NULL, 0, FALSE, VM_PROT_NONE, VM_PROT_ALL, VM_INHERIT_COPY) != KERN_SUCCESS)
        return 0;
    return a;
#else
    if (!align) {  // only for the syntax check on other hosts
        void *p = mmap((void *)at, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p == MAP_FAILED) return 0;
        if ((uintptr_t)p != at) { munmap(p, size); return 0; }
        return at;
    }
    void *p = mmap(NULL, size + align, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) return 0;
    const uintptr_t b = (uintptr_t)p, a = (b + align - 1) & ~(uintptr_t)(align - 1);
    if (a > b) munmap(p, a - b);
    munmap((void *)(a + size), b + size + align - (a + size));
    return a;
#endif
}

// Other mappings of the Android libraries that the kernel placed in a window's unmapped part: calls on
// them go on to Husk unchanged. (The host's own mappings there are never unmapped or protected through
// these functions; a commit onto one fails as out of memory.)
#define UB_MAX_FOREIGN 512
static struct { uintptr_t start, end; } g_foreign[UB_MAX_FOREIGN];

static bool in_window(uintptr_t a, uintptr_t e)  // caller holds g_regions_lock
{
    for (int i = 0; i < UB_MAX_REGIONS; i++)
        if (g_regions[i].base && a < g_regions[i].base + g_regions[i].window && e > g_regions[i].mapped_end) return true;
    return false;
}

static int foreign_of(uintptr_t a)  // caller holds g_regions_lock
{
    for (int i = 0; i < UB_MAX_FOREIGN; i++)
        if (g_foreign[i].start && a >= g_foreign[i].start && a < g_foreign[i].end) return i;
    return -1;
}

// Address space we just reserved was free, so no recorded foreign mapping can still be there: one
// that was only partly unmapped keeps its entry, and once a window took its place, region_of took
// the window's own pages for foreign ones (run 66: a commit past a window's head went to the kernel
// unextended and failed). Caller holds g_regions_lock.
static void forget_foreign(uintptr_t a, uintptr_t e)
{
    for (int i = 0; i < UB_MAX_FOREIGN; i++)
        if (g_foreign[i].start && g_foreign[i].start < e && g_foreign[i].end > a) g_foreign[i].start = g_foreign[i].end = 0;
}

// The region whose claimed range overlaps [a, e) and that [a, e) belongs to, or -1. Caller holds
// g_regions_lock.
static int region_of(uintptr_t a, uintptr_t e)
{
    if (foreign_of(a) >= 0) return -1;
    for (int i = 0; i < UB_MAX_REGIONS; i++)
        if (g_regions[i].base && a < g_regions[i].base + g_regions[i].size && e > g_regions[i].base) return i;
    return -1;
}

static void *ub_mmap(void *addr, size_t len, int prot, int flags, int fd, long off)
{
    const size_t r = aligned_request(addr, len, prot, flags, fd);
    if (r) {
        const size_t head = r < UB_REGION_HEAD ? r : UB_REGION_HEAD;
        const uintptr_t a = reserve(0, head, r);
        pthread_mutex_lock(&g_regions_lock);
        int slot = -1;
        for (int i = 0; a && i < UB_MAX_REGIONS && slot < 0; i++) if (!g_regions[i].base) slot = i;
        if (a) forget_foreign(a, a + head);
        if (slot >= 0) {
            g_regions[slot].base = a;
            g_regions[slot].window = r;
            g_regions[slot].size = len;
            g_regions[slot].mapped_end = a + head;
            ++g_aligned;
        } else {
            ++g_aligned_failed;
        }
        const int n = g_aligned;
        pthread_mutex_unlock(&g_regions_lock);
        if (slot >= 0) {
            if (n <= 3) line("  region: %zu MiB window at %#lx, first %zu MiB reserved (asked %#zx)", r >> 20, (unsigned long)a,
                             head >> 20, len);
            return (void *)a;
        }
        if (a) munmap((void *)a, head);  // no slot left: Husk's way instead
    }
    void *m = g_bionic_mmap(addr, len, prot, flags, fd, off);
    if (m != MAP_FAILED) {
        const uintptr_t s = (uintptr_t)m, e = s + len;
        pthread_mutex_lock(&g_regions_lock);
        if (in_window(s, e)) {
            for (int i = 0; i < UB_MAX_FOREIGN; i++)
                if (!g_foreign[i].start) { g_foreign[i].start = s; g_foreign[i].end = e; break; }
        }
        pthread_mutex_unlock(&g_regions_lock);
    }
    return m;
}

static int ub_munmap(void *addr, size_t len)
{
    const uintptr_t a = (uintptr_t)addr, e = a + len;
    pthread_mutex_lock(&g_regions_lock);
    const int f = foreign_of(a);
    if (f >= 0) {  // another mapping: unmapped for real, and forgotten once all of it is
        if (e >= g_foreign[f].end && a <= g_foreign[f].start) g_foreign[f].start = g_foreign[f].end = 0;
        pthread_mutex_unlock(&g_regions_lock);
        return g_bionic_munmap(addr, len);
    }
    const int i = region_of(a, e);
    if (i < 0) { pthread_mutex_unlock(&g_regions_lock); return g_bionic_munmap(addr, len); }
    const uintptr_t base = g_regions[i].base, mapped = g_regions[i].mapped_end, claimed = base + g_regions[i].size;
    // The whole window given back: the region ends (the tail Baselib unmaps right after the reservation
    // does not end it).
    if (a <= base && e >= base + g_regions[i].window) g_regions[i].base = 0;
    else if (a >= base + g_regions[i].window) g_regions[i].size = g_regions[i].window;  // Baselib's tail: no longer claimed
    else if (a <= mapped && e >= mapped && a > base) g_regions[i].mapped_end = a;  // its mapped end given back
    pthread_mutex_unlock(&g_regions_lock);
    int rc = 0;
    // Only what is mapped here, and whatever lies outside the region's claim, is unmapped for real.
    const uintptr_t s1 = a > base ? a : base, e1 = e < mapped ? e : mapped;
    if (s1 < e1 && g_bionic_munmap((void *)s1, e1 - s1) != 0) rc = -1;
    if (a < base && g_bionic_munmap(addr, base - a) != 0) rc = -1;
    if (e > claimed && g_bionic_munmap((void *)claimed, e - claimed) != 0) rc = -1;
    return rc;
}

static int ub_mprotect(void *addr, size_t len, int prot)
{
    const uintptr_t a = (uintptr_t)addr, e = a + len;
    pthread_mutex_lock(&g_regions_lock);
    const int i = region_of(a, e);
    if (i >= 0 && prot != 0 && e > g_regions[i].mapped_end) {
        // A commit past the mapped part: map up to the next step (inside the window), or fail as
        // out of memory if another mapping took that space.
        const uintptr_t limit = g_regions[i].base + g_regions[i].window;
        uintptr_t want = (e + UB_REGION_STEP - 1) & ~(UB_REGION_STEP - 1);
        if (want > limit) want = limit;
        const uintptr_t from = g_regions[i].mapped_end;
        const bool ok = e <= limit && reserve(from, want - from, 0) == from;
        if (ok) { g_regions[i].mapped_end = want; ++g_extended; forget_foreign(from, want); }
        else ++g_extend_failed;
        const int grown = g_extended;
        pthread_mutex_unlock(&g_regions_lock);
        if (ok && grown <= 8)
            line("region at %#lx: grown to %lu MiB", (unsigned long)g_regions[i].base,
                 (unsigned long)((want - g_regions[i].base) >> 20));
        if (!ok) {
            line("region at %#lx: no room to commit up to +%lu MiB (something else is mapped there)",
                 (unsigned long)g_regions[i].base, (unsigned long)((e - g_regions[i].base) >> 20));
            tl_set_guest_errno(12);  // ENOMEM
            return -1;
        }
        return g_bionic_mprotect(addr, len, prot);
    }
    if (i >= 0 && a >= g_regions[i].mapped_end) { pthread_mutex_unlock(&g_regions_lock); return 0; }  // decommit of nothing
    if (i >= 0 && e > g_regions[i].mapped_end) len = g_regions[i].mapped_end - a;
    const int f = foreign_of(a);
    pthread_mutex_unlock(&g_regions_lock);
    const int r = g_bionic_mprotect(addr, len, prot);
    static int said;
    if (r != 0 && prot != 0 && said++ < 8)  // a commit the kernel refused: whose memory we took it for
        line("mprotect(%#lx, %#zx, %d) failed: region %d, foreign %d", (unsigned long)a, len, prot, i, f);
    return r;
}

// MADV_DONTNEED inside a region: the pages read as zero afterwards (Husk does this for the mappings it
// made itself, not these), by mapping fresh anonymous memory over them with their protection.
static int ub_madvise(void *addr, size_t len, int advice)
{
    const uintptr_t a = (uintptr_t)addr, e = a + len;
    pthread_mutex_lock(&g_regions_lock);
    const int i = region_of(a, e);
    uintptr_t s = 0, t = 0;
    if (i >= 0) {
        s = a > g_regions[i].base ? a : g_regions[i].base;
        t = e < g_regions[i].mapped_end ? e : g_regions[i].mapped_end;
    }
    pthread_mutex_unlock(&g_regions_lock);
    if (i < 0) return g_bionic_madvise(addr, len, advice);
    if (advice != 4 || s >= t) return 0;  // MADV_DONTNEED; the others are hints
#ifdef __APPLE__
    for (uintptr_t p = s & ~(uintptr_t)16383; p < t;) {
        vm_address_t ra = p;
        vm_size_t rs = 0;
        vm_region_basic_info_data_64_t info;
        mach_msg_type_number_t cnt = VM_REGION_BASIC_INFO_COUNT_64;
        mach_port_t obj;
        if (vm_region_64(mach_task_self(), &ra, &rs, VM_REGION_BASIC_INFO_64, (vm_region_info_t)&info, &cnt, &obj) != KERN_SUCCESS)
            break;
        if (ra > p) { p = ra; continue; }
        const uintptr_t re = ra + rs < t ? ra + rs : t;
        const int prot = (info.protection & VM_PROT_READ ? PROT_READ : 0) | (info.protection & VM_PROT_WRITE ? PROT_WRITE : 0);
        mmap((void *)p, re - p, prot, MAP_FIXED | MAP_PRIVATE | MAP_ANON, -1, 0);
        p = re;
    }
#endif
    return 0;
}

// ---- dialogs are answered -----------------------------------------------------------------------
// Husk's Java world shows an AlertDialog by logging it ("DIALOG ...") and never presses a button, so
// an engine that waits for the answer (Unity's "device does not match the hardware requirements"
// warning, M3f) waits forever. These HLE methods, registered before Husk's (the first table wins),
// keep the positive button's listener and press it half a second after show(), on a thread of its
// own (the engine may hold a lock while it shows the dialog), as a user tapping OK would.

static jvalue jl(void *p) { jvalue v; v.j = 0; v.l = p; return v; }
static void ub_Builder_setPositive(tl_jcall *c)
{
    tl_jni_set_field(c->self, "ub_positive", "Ljava/lang/Object;", jl(c->args[1].l ? tl_jni_ref(c->args[1].l) : NULL));
    c->ret = jl(tl_jni_ref(c->self));
}
static jobj *dialog_from(jobj *builder)
{
    jobj *d = tl_jni_new_object(tl_jni_class("android/app/AlertDialog"));
    static const char *const fields[][2] = {{"title", "Ljava/lang/String;"}, {"message", "Ljava/lang/String;"},
                                           {"ub_positive", "Ljava/lang/Object;"}};
    for (int i = 0; i < 3; i++) {
        jobj *v = tl_jni_get_field(builder, fields[i][0], fields[i][1]).l;
        tl_jni_set_field(d, fields[i][0], fields[i][1], jl(v ? tl_jni_ref(v) : NULL));
    }
    return d;
}
typedef struct { jobj *listener, *dialog; } pending_click;
static void *press_positive(void *p)
{
    pending_click *pc = p;
    usleep(500 * 1000);
    jvalue args[2];
    args[0] = jl(pc->dialog);
    args[1].j = 0;
    args[1].i = -1;  // DialogInterface.BUTTON_POSITIVE
    line("dialog answered: OK (the positive button's onClick)");
    const char *sig = "(Landroid/content/DialogInterface;I)V";
    if (!strcmp(tl_jni_class_name(pc->listener), "java/lang/reflect/Proxy")) {
        // The engine's own listener: a Proxy from ReflectionHelper whose calls go to the native
        // nativeProxyInvoke(handle, "onClick", args), with the int boxed as Java would.
        jobj *which = tl_jni_new_object(tl_jni_class("java/lang/Integer"));
        tl_jni_set_field(which, "value", "I", args[1]);
        jobj *pargs[2] = {pc->dialog, which};
        jobj *r = tl_proxy_call(pc->listener, "android/content/DialogInterface$OnClickListener", "onClick", sig, pargs, 2);
        line("  through the engine's proxy (nativeProxyInvoke)%s", r ? ", returned an object" : "");
        if (r) tl_jni_unref(r);
        tl_jni_unref(which);
    } else {
        tl_jni_call(pc->listener, "onClick", sig, args);
    }
    if (tl_jni_pending()) { line("  onClick threw; cleared"); tl_jni_clear(); }
    free(pc);
    return NULL;
}
static void ub_Dialog_show(tl_jcall *c)
{
    const char *title = tl_jni_string(tl_jni_get_field(c->self, "title", "Ljava/lang/String;").l);
    const char *message = tl_jni_string(tl_jni_get_field(c->self, "message", "Ljava/lang/String;").l);
    line("DIALOG \"%s\": %s", title ? title : "", message ? message : "");
    jobj *listener = tl_jni_get_field(c->self, "ub_positive", "Ljava/lang/Object;").l;
    if (!listener) { line("  (no positive button to press)"); return; }
    pending_click *pc = malloc(sizeof(*pc));
    pc->listener = tl_jni_ref(listener);
    pc->dialog = tl_jni_ref(c->self);
    pthread_t t;
    if (pthread_create(&t, NULL, press_positive, pc) == 0) pthread_detach(t);
    else free(pc);
}
static void ub_Builder_create(tl_jcall *c) { c->ret = jl(dialog_from(c->self)); }
static void ub_Builder_show(tl_jcall *c)
{
    jobj *d = dialog_from(c->self);
    ub_Dialog_show(&(tl_jcall){.self = d});
    c->ret = jl(d);
}
// Husk starts UnityMain with the host's pthread_create, so it is not one of the threads that
// ub_pthread_create registers for fault reports, and under StikDebug a fault there ends the app with no
// trace (runs 74-77: the log stops a few seconds in, and no hang dump came). The Java methods the engine
// calls on that thread as it starts register it on their first call. A second register is a no-op.
// Their Java bodies are what Husk did before, which was nothing: the job queue is always empty here,
// and there is no game-state manager.
static void ub_register_caller(const char *what)
{
    static __thread int done;
    if (done) return;
    done = 1;
    ub_unity_thread_enter();
    char name[64] = "";
    pthread_getname_np(pthread_self(), name, sizeof(name));
    fprintf(stderr, "UB_UNITY thread '%s' registered for fault reports (first call: %s)\n", name, what);
}
static void ub_executeMainThreadJobs(tl_jcall *c) { (void)c; ub_register_caller("executeMainThreadJobs"); }
static void ub_shouldSetGameState(tl_jcall *c) { ub_register_caller("shouldSetGameState"); c->ret.z = 0; }
// Class.forName(String, boolean, ClassLoader): Unity 6's initJni and the engine's class lookups go
// through the player's class loader (run 78: "UNIMPLEMENTED ... Class.forName(...ClassLoader)",
// then getPackageCodePath() gave null and strlen(NULL) faulted on UnityMain). Husk answers only
// forName(String). This applies its rule: the class is there if the framework or the APK has it,
// otherwise ClassNotFoundException.
static void ub_Class_forName3(tl_jcall *c)
{
    const char *given = c->args[0].l ? tl_jni_string(c->args[0].l) : NULL;
    char name[300];
    snprintf(name, sizeof(name), "%s", given ? given : "");
    for (char *p = name; *p; p++) if (*p == '.') *p = '/';
    const bool framework = !strncmp(name, "android/", 8) || !strncmp(name, "java/", 5) || !strncmp(name, "javax/", 6) ||
                           !strncmp(name, "dalvik/", 7) || !strncmp(name, "libcore/", 8) || !strncmp(name, "sun/", 4) ||
                           !strncmp(name, "org/json/", 9);
    if (name[0] && (name[0] == '[' || framework || tl_dexidx_has_class(name))) {
        c->ret.l = tl_jni_class_object(name);
        fprintf(stderr, "UB_UNITY Class.forName(%s, loader) -> found\n", name);
        return;
    }
    fprintf(stderr, "UB_UNITY Class.forName(%s, loader) -> ClassNotFoundException\n", name);
    tl_jni_throw("java/lang/ClassNotFoundException", name);
    c->ret.l = NULL;
}
static const tl_jhle g_dialog_hle[] = {
    {"java/lang/Class", "forName", "(Ljava/lang/String;ZLjava/lang/ClassLoader;)Ljava/lang/Class;", ub_Class_forName3},
    {"com/unity3d/player/UnityPlayer", "executeMainThreadJobs", "()V", ub_executeMainThreadJobs},
    {"com/unity3d/player/UnityPlayerForActivityOrService", "executeMainThreadJobs", "()V", ub_executeMainThreadJobs},
    {"com/unity3d/player/UnityPlayer", "shouldSetGameState", "()Z", ub_shouldSetGameState},
    {"com/unity3d/player/UnityPlayerForActivityOrService", "shouldSetGameState", "()Z", ub_shouldSetGameState},
    {"android/app/AlertDialog$Builder", "setPositiveButton",
     "(Ljava/lang/CharSequence;Landroid/content/DialogInterface$OnClickListener;)Landroid/app/AlertDialog$Builder;", ub_Builder_setPositive},
    {"android/app/AlertDialog$Builder", "create", "()Landroid/app/AlertDialog;", ub_Builder_create},
    {"android/app/AlertDialog$Builder", "show", "()Landroid/app/AlertDialog;", ub_Builder_show},
    {"android/app/Dialog", "show", "()V", ub_Dialog_show},
    {"android/app/AlertDialog", "show", "()V", ub_Dialog_show},
    {NULL, NULL, NULL, NULL},
};

// ---- the run -----------------------------------------------------------------------------------

static int g_ran;
int ub_unity_probe_ran(void) { return g_ran; }

// engine/android_media.cpp (M9)
void *ub_android_media_symbol(const char *name);
const char *ub_android_media_name(int index);
void ub_android_media_set_guest_io(int (*open)(const char *, int, unsigned), long (*pread)(int, void *, size_t, long),
                                   int (*close)(int));

static bool interpose(void)
{
    g_bionic_dlopen = (dlopen_fn)tl_bionic_find("dlopen");
    g_bionic_dlsym = (dlsym_fn)tl_bionic_find("dlsym");
    g_bionic_pthread_create = (pthread_create_fn)tl_bionic_find("pthread_create");
    g_bionic_mmap = (mmap_fn)tl_bionic_find("mmap");
    g_bionic_munmap = (munmap_fn)tl_bionic_find("munmap");
    g_bionic_mprotect = (mprotect_fn)tl_bionic_find("mprotect");
    g_bionic_madvise = (madvise_fn)tl_bionic_find("madvise");
    if (!g_bionic_dlopen || !g_bionic_dlsym) { line("FAIL Husk's bionic has no dlopen/dlsym"); return false; }
    // Husk keeps at most 8 interposed names (MAX_INTERPOSE in husk-tl-ld.c) and drops the rest without a
    // word. With 10 asked for, mprotect and madvise, the last two, were never in effect: a region never
    // grew past its first 64 MiB, and Unity 6 ran out of memory there after a few minutes of play (run
    // 93: "Could not allocate memory", FMOD samples, mprotect ENOMEM at a window's head). These are the
    // names the Android libraries import (libunity 6000.3 and 2021.3: dlopen, dlsym, mmap, munmap,
    // mprotect, madvise, pthread_create; 2021.3 also sched_getaffinity; libmain: dlopen, dlsym). Neither
    // imports mmap64 or android_dlopen_ext, so those two are left out.
    // scripts/fetch-husk.sh raises the limit to 128 (M9: the NDK media API below is interposed as well).
    enum { kHuskMaxInterpose = 128 };
    int asked = 0;
    tl_ld_interpose("dlopen", (void *)&ub_dlopen), ++asked;
    tl_ld_interpose("dlsym", (void *)&ub_dlsym), ++asked;
    if (g_bionic_mmap && g_bionic_munmap && g_bionic_mprotect && g_bionic_madvise) {
        tl_ld_interpose("mmap", (void *)&ub_mmap), ++asked;
        tl_ld_interpose("munmap", (void *)&ub_munmap), ++asked;
        tl_ld_interpose("mprotect", (void *)&ub_mprotect), ++asked;
        tl_ld_interpose("madvise", (void *)&ub_madvise), ++asked;
    }
    if (g_bionic_pthread_create) tl_ld_interpose("pthread_create", (void *)&ub_pthread_create), ++asked;
    tl_ld_interpose("sched_getaffinity", (void *)&ub_sched_getaffinity), ++asked;
    tl_ld_interpose("eglSwapInterval", (void *)&ub_eglSwapInterval), ++asked;
    // M9: Android's NDK media API (AMediaExtractor, AMediaCodec, AMediaFormat, AMediaDataSource), which Husk
    // leaves as stubs, from engine/android_media: Unity's VideoPlayer demuxes and decodes through it. Guest
    // file descriptors are read through Husk's own open/pread (some are virtual ranges of the APK).
    ub_android_media_set_guest_io((int (*)(const char *, int, unsigned))tl_bionic_find("open"),
                                  (long (*)(int, void *, size_t, long))tl_bionic_find("pread64"),
                                  (int (*)(int))tl_bionic_find("close"));
    int media = 0;
    for (const char *name; (name = ub_android_media_name(media)) != NULL; ++media)
        tl_ld_interpose(name, ub_android_media_symbol(name)), ++asked;
    line("NDK media API: %d functions from engine/android_media (MP4 demuxing, VideoToolbox decoding)", media);
    if (asked > kHuskMaxInterpose)
        line("WARNING: %d functions interposed, Husk keeps only %d: the last ones are not in effect", asked, kHuskMaxInterpose);
    tl_ld_set_verbosity(1);
    return true;
}

// ANGLE (EGL + GLES over Metal, scripts/build-angle-ios.sh), embedded in the app's Frameworks folder:
// its path next to this executable, or NULL when the app carries none.
static const char *angle_path(void)
{
    static char path[1100];
    Dl_info info;
    if (!dladdr((const void *)&angle_path, &info) || !info.dli_fname) return NULL;
    const char *slash = strrchr(info.dli_fname, '/');
    if (!slash) return NULL;
    snprintf(path, sizeof(path), "%.*s/Frameworks/libANGLE-shared.dylib", (int)(slash - info.dli_fname), info.dli_fname);
    struct stat st;
    return stat(path, &st) == 0 ? path : NULL;
}

// The app's game view (M5): a CAMetalLayer the engine presents into, its size in pixels. Set by the
// app on the main thread before ub_unity_engine_run; without it frames go to BMP files (M3f).
static void *g_layer;
static int g_layer_width, g_layer_height;

void ub_unity_set_surface(void *metal_layer, int width, int height)
{
    g_layer = metal_layer;
    g_layer_width = width;
    g_layer_height = height;
}

// A finger on the game view, in the layer's pixels (y down): phase 0 down, 1 move, 2 up.
void ub_unity_touch(int phase, int id, float x, float y)
{
    tl_unity_touch(phase, id, x, y);
}

// The FPS counter in the game view: frames presented so far, and frames the engine rendered.
unsigned long ub_unity_frames_presented(void) { return (unsigned long)tl_egl_frames_presented(); }
unsigned long ub_unity_frames_rendered(void) { return (unsigned long)tl_unity_frames(); }


// `frames` (M3f): with ANGLE, draw off-screen and keep frames 1-3 and the latest one (every 60th
// frame) as BMP files in that folder (Husk's frame capture). NULL: no graphics (M3d/M3e). With the
// app's layer set (ub_unity_set_surface), ANGLE presents into it instead.
void ub_player_prefs_set_file(const char *path);

static bool start(const char *apk, const char *app_data, const char *frames)
{
    mkdir(app_data, 0755);
    // M8: PlayerPrefs kept natively (engine/player_prefs.h), in the app's data folder.
    {
        char prefs[1100];
        snprintf(prefs, sizeof(prefs), "%s/playerprefs.txt", app_data);
        ub_player_prefs_set_file(prefs);
    }
    tl_unity_config cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.apk_path = apk;
    cfg.data_dir = app_data;
    cfg.package_name = "io.github.pander0212.unitybridge.game";
    cfg.width = 2556;
    cfg.height = 1179;
    if (frames) {
        cfg.angle_egl = angle_path();
        if (cfg.angle_egl && g_layer) {
            cfg.metal_layer = g_layer;
            cfg.width = g_layer_width;
            cfg.height = g_layer_height;
            line("graphics: ANGLE %s, presenting into the game view (%dx%d)", cfg.angle_egl, cfg.width, cfg.height);
        } else if (cfg.angle_egl) {
            mkdir(frames, 0755);
            cfg.frame_dir = frames;
            cfg.frame_every = -60;
            line("graphics: ANGLE %s, frames (BMP) to %s", cfg.angle_egl, frames);
        } else {
            line("graphics: no libANGLE-shared.dylib in the app's Frameworks: the engine has no EGL");
        }
    }
    // Sound (M9): Husk's FMOD device (org.fmod.FMODAudioDevice) hands each mixed block to
    // tl_cocos_audio_hook, which only Husk's own app launcher sets (tl_audio_install, before it starts any
    // engine). Started directly, the hook stayed NULL and every block was dropped: FMOD mixed, nothing
    // played (runs 92-129, "no sound at all"). The hook writes to an AudioQueue (24 kHz doubled to 48 kHz).
    tl_audio_install();
    line("sound: FMOD's output goes to an AudioQueue (Husk's tl_audio_install)");
    line("tl_unity_start: libmain.so JNI_OnLoad, then NativeLoader.load (libunity.so) ...");
    const bool started = tl_unity_start(&cfg);
    line("tl_unity_start -> %s", started ? "true" : "false");
    tl_lib *unity = tl_ld_find_lib("libunity.so"), *mainlib = tl_ld_find_lib("libmain.so");
    line("libmain.so %s, libunity.so %s", mainlib ? "loaded" : "not loaded", unity ? "loaded" : "not loaded");
    if (unity) line("  libunity.so at %p, JNI_OnLoad %p", tl_ld_lib_base(unity), tl_ld_sym(unity, "JNI_OnLoad"));
    patch_uv_starts_at_top(unity);
    line("unresolved imports (bound to logging stubs): %zu", tl_ld_unresolved_count());
    return started && unity;
}

// M6: Unity 6 posts work to the Android UI thread through that thread's ALooper, which libunity's
// JNI_OnLoad takes with ALooper_forThread. Husk's loopers are per thread and made by ALooper_prepare,
// which nothing had called on the thread that loads the engine. That gave "Couldn't retrieve native
// ALooper for UI thread", and run 79 faulted at libunity +0xabb708 posting to the null looper. This
// thread stands in for the UI thread: it prepares a looper before the engine loads, and polls it (which
// runs the posted callbacks) instead of sleeping, for as long as the engine runs.
typedef void *(*alooper_prepare_fn)(int opts);
typedef int (*alooper_poll_fn)(int timeout_ms, int *out_fd, int *out_events, void **out_data);
static alooper_poll_fn g_ui_poll;
static int g_unity6;  // the Unity 6 initJni was called: the engine posts to the UI thread's looper
void *tl_bionic_find(const char *name);
static void ui_looper_prepare(void)
{
    alooper_prepare_fn prepare = (alooper_prepare_fn)tl_bionic_find("ALooper_prepare");
    g_ui_poll = (alooper_poll_fn)tl_bionic_find("ALooper_pollOnce");
    void *looper = prepare ? prepare(0) : NULL;
    line("UI thread: ALooper %p on this thread (ALooper_pollOnce %s)", looper, g_ui_poll ? "found" : "missing");
}
// Runs the UI thread's posted callbacks for `ms` milliseconds (or just sleeps, without a looper).
static void ui_looper_run(int ms)
{
    if (!g_ui_poll) { usleep((useconds_t)ms * 1000); return; }
    struct timespec t0, t;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (;;) {
        clock_gettime(CLOCK_MONOTONIC, &t);
        const long spent = (long)(t.tv_sec - t0.tv_sec) * 1000 + (t.tv_nsec - t0.tv_nsec) / 1000000;
        if (spent >= ms) return;
        int fd, events;
        void *data;
        g_ui_poll((int)(ms - spent), &fd, &events, &data);
    }
}

// M6: Milf Idle Life (runs 74-76) stopped after UnityMain started, with no fault report and not even
// this thread's "after 1 s" line. Two causes leave no trace: a hang, or the engine ending the process.
// probe.log is stderr itself (freopen), so its size says whether anything still writes. 10 s of silence
// gets every thread's stack (at most 3 times, each after the log has moved again); an exit() gets the
// stacks too, the exiting thread among them (it waits for the dump).
void ub_thread_dump(const char *tag);
static void *thread_dump_main(void *arg) { ub_thread_dump((const char *)arg); return NULL; }
static void dump_threads_now(const char *tag)
{
    pthread_t t;
    if (pthread_create(&t, NULL, thread_dump_main, (void *)tag) == 0) pthread_join(t, NULL);
}
static void on_exit_dump(void)
{
    fprintf(stderr, "UB_UNITY the process is exiting (exit() called); the threads:\n");
    dump_threads_now("UB_EXIT");
    fflush(stderr);
}
static void *hang_watch(void *arg)
{
    (void)arg;
#ifdef __APPLE__
    pthread_setname_np("UB hang watch");
#endif
    off_t last = -1;
    int quiet = 0, dumps = 0;
    while (dumps < 3) {
        sleep(1);
        fflush(stderr);
        struct stat st;
        if (fstat(2, &st) != 0) return NULL;
        if (st.st_size != last) { last = st.st_size; quiet = 0; continue; }
        if (++quiet < 10) continue;
        fprintf(stderr, "UB_UNITY probe.log has been quiet for 10 s (%lu frames so far); the threads:\n", tl_unity_frames());
        dump_threads_now("UB_HANG");
        fflush(stderr);
        dumps++;
        fstat(2, &st);
        last = st.st_size;
        quiet = -50;  // still silent: the next dump after 60 s; once the log moves, after 10 s of silence again
    }
    return NULL;
}

// ---- where the engine's time goes (M8: Snapshot! runs at 6-9 FPS) ---------------------------------
// Every 5 ms UnityMain and the GL worker are stopped for a moment and their pc noted: in which library
// (Husk's for the Android ones, dyld's for the app's), or in neither (FEXCore's JIT code: the game's
// x86 code). Every 15 s, for the first two minutes, the shares are logged.
#if defined(__APPLE__)
#define PROF_BUCKETS 48
typedef struct { const char *name; unsigned long n; } prof_bucket;
static prof_bucket g_prof[2][PROF_BUCKETS];
static bool g_prof_symbols;  /* names with symbols: only for the callers of waits */
static unsigned long g_prof_total[2];

// The current quarter second, separately: a slow one (a drop) is logged with what the threads did in it.
static prof_bucket g_win[2][PROF_BUCKETS];
static unsigned long g_win_total[2];

static void win_note(int which, const char *name)
{
    g_win_total[which]++;
    for (int i = 0; i < PROF_BUCKETS; i++) {
        if (!g_win[which][i].name) { g_win[which][i].name = name; g_win[which][i].n = 1; return; }
        if (g_win[which][i].name == name || !strcmp(g_win[which][i].name, name)) { g_win[which][i].n++; return; }
    }
}

static void prof_note(int which, const char *name)
{
    win_note(which, name);
    g_prof_total[which]++;
    for (int i = 0; i < PROF_BUCKETS; i++) {
        if (!g_prof[which][i].name) { g_prof[which][i].name = name; g_prof[which][i].n = 1; return; }
        if (g_prof[which][i].name == name || !strcmp(g_prof[which][i].name, name)) { g_prof[which][i].n++; return; }
    }
}

// A stable name for where `pc` is: interned so the buckets can keep the pointer.
static const char *prof_where(uint64_t pc)
{
    static char interned[256][96];
    static int ninterned;
    char buf[96];
    const char *lib = NULL;
    const void *sa = NULL;
    const char *sym = tl_ld_symbol_at((const void *)pc, &lib, &sa);
    Dl_info di;
    if (lib) {
        const char *slash = strrchr(lib, '/');
        const char *base = slash ? slash + 1 : lib;
        tl_lib *l = g_prof_symbols ? tl_ld_find_lib(base) : NULL;
        if (l && !strcmp(base, "libunity.so"))  /* stripped: the offset, to look up in the disassembly */
            snprintf(buf, sizeof(buf), "libunity+%#lx", (unsigned long)(pc - (uint64_t)(uintptr_t)tl_ld_lib_base(l)));
        else
            snprintf(buf, sizeof(buf), "%s%s%.50s", base, g_prof_symbols && sym ? ":" : "", g_prof_symbols && sym ? sym : "");
    } else if (dladdr((const void *)pc, &di) && di.dli_fname) {
        const char *slash = strrchr(di.dli_fname, '/');
        const char *base = slash ? slash + 1 : di.dli_fname;
        if (!strcmp(base, "UnityBridgeProbe") && di.dli_sname) snprintf(buf, sizeof(buf), "app:%.60s", di.dli_sname);
        else if (g_prof_symbols && di.dli_sname) snprintf(buf, sizeof(buf), "%.30s:%.55s", base, di.dli_sname);
        else snprintf(buf, sizeof(buf), "%s", base);
    } else {
        snprintf(buf, sizeof(buf), "JIT (game code under FEX)");
    }
    for (int i = 0; i < ninterned; i++) if (!strcmp(interned[i], buf)) return interned[i];
    if (ninterned >= 256) return "other";
    snprintf(interned[ninterned], sizeof(interned[0]), "%s", buf);
    return interned[ninterned++];
}

static const char *prof_where_name(const char *buf)
{
    static char interned[128][120];
    static int ninterned;
    for (int i = 0; i < ninterned; i++) if (!strcmp(interned[i], buf)) return interned[i];
    if (ninterned >= 128) return "wait<-other";
    snprintf(interned[ninterned], sizeof(interned[0]), "%s", buf);
    return interned[ninterned++];
}

static int prof_cmp(const void *a, const void *b)
{
    const prof_bucket *x = a, *y = b;
    return x->n < y->n ? 1 : x->n > y->n ? -1 : 0;
}

static int prof_cmp(const void *a, const void *b);
// "top three" of a window's buckets, into out.
static void win_top(int which, char *out, size_t cap)
{
    prof_bucket sorted[PROF_BUCKETS];
    memcpy(sorted, g_win[which], sizeof(sorted));
    qsort(sorted, PROF_BUCKETS, sizeof(sorted[0]), prof_cmp);
    size_t k = 0;
    out[0] = 0;
    for (int i = 0; i < 4 && sorted[i].name && g_win_total[which] && k + 100 < cap; i++)
        k += (size_t)snprintf(out + k, cap - k, "%s%s %.0f%%", i ? ", " : "", sorted[i].name,
                              100.0 * (double)sorted[i].n / (double)g_win_total[which]);
}

static void prof_report(int which, const char *who)
{
    if (!g_prof_total[which]) return;
    prof_bucket sorted[PROF_BUCKETS];
    memcpy(sorted, g_prof[which], sizeof(sorted));
    qsort(sorted, PROF_BUCKETS, sizeof(sorted[0]), prof_cmp);
    char out[1000];
    size_t k = 0;
    for (int i = 0; i < 12 && sorted[i].name && k + 130 < sizeof(out); i++)
        k += (size_t)snprintf(out + k, sizeof(out) - k, "%s%s %.0f%%", i ? ", " : "", sorted[i].name,
                              100.0 * (double)sorted[i].n / (double)g_prof_total[which]);
    line("profile %s (%lu samples): %s", who, g_prof_total[which], out);
    memset(g_prof[which], 0, sizeof(g_prof[which]));
    g_prof_total[which] = 0;
}


// ---- who holds the memory that grows (M8: run 121, ~50 MiB/min in small malloc blocks) ----------
// libmalloc calls `malloc_logger` (what MallocStackLogging uses) for every allocation and free. One in
// 16 allocations of 512 bytes or more is noted with the first three return addresses outside libmalloc,
// and dropped again when it is freed; every 2 minutes the call sites holding the most of these live
// samples are logged. Nothing in the logger allocates: fixed tables under an unfair lock.
#include <os/lock.h>
#include <mach-o/loader.h>
#include <malloc/malloc.h>
typedef void (malloc_logger_t)(uint32_t type, uintptr_t arg1, uintptr_t arg2, uintptr_t arg3, uintptr_t result, uint32_t skip);
extern malloc_logger_t *malloc_logger;
#define LEAK_SLOTS (1u << 20)
#define LEAK_SITES 65536u
typedef struct { uintptr_t ptr; uint32_t size, site; } leak_slot;
typedef struct { uintptr_t pc[6]; uint64_t live; uint32_t n; } leak_site;
static leak_slot *g_leak_slots;
static leak_site *g_leak_sites;
static os_unfair_lock g_leak_lock = OS_UNFAIR_LOCK_INIT;
static _Atomic uint32_t g_leak_tick;
static uintptr_t g_malloc_lo, g_malloc_hi;  /* libsystem_malloc's text, to skip its frames */

// Run 123: keyed by all three frames, the table (then 4096) filled within minutes with the game's
// code's many distinct return addresses, and everything after was dropped. Now keyed by the nearest
// frame only (the two outer ones are those of its first sample), in a bigger table, with the drops counted.
static uint64_t g_leak_dropped, g_leak_live_total;
// Run 126: keyed by the nearest two frames, six kept (from the first sample of a site), to see who
// calls Husk's JNI code that leaks.
static uint32_t leak_site_of(const uintptr_t pc[6])
{
    const uintptr_t k0 = pc[0] ? pc[0] : 1;
    uint32_t h = (uint32_t)((k0 >> 2) * 2654435761u ^ (pc[1] >> 2) * 40503u) % LEAK_SITES;
    for (uint32_t probe = 0; probe < 64; probe++, h = (h + 1) % LEAK_SITES) {
        leak_site *s = &g_leak_sites[h];
        if (!s->pc[0]) { s->pc[0] = k0; for (int i = 1; i < 6; i++) s->pc[i] = pc[i]; return h; }
        if (s->pc[0] == k0 && s->pc[1] == pc[1]) return h;
    }
    return UINT32_MAX;
}

static void leak_logger(uint32_t type, uintptr_t arg1, uintptr_t arg2, uintptr_t arg3, uintptr_t result, uint32_t skip)
{
    (void)arg1; (void)skip;
    const bool alloc = type & 2, dealloc = type & 4;
    uintptr_t freed = 0, made = 0, size = 0;
    if (alloc && dealloc) { freed = arg2; made = result; size = arg3; }       /* realloc */
    else if (alloc) { made = result; size = arg2; }
    else if (dealloc) { freed = arg2; }
    if (freed) {
        uint32_t h = (uint32_t)((freed >> 4) * 2654435761u) % LEAK_SLOTS;
        os_unfair_lock_lock(&g_leak_lock);
        for (uint32_t probe = 0; probe < 32; probe++, h = (h + 1) % LEAK_SLOTS) {
            if (g_leak_slots[h].ptr == freed) {
                leak_site *st = &g_leak_sites[g_leak_slots[h].site];
                if (g_leak_live_total >= g_leak_slots[h].size) g_leak_live_total -= g_leak_slots[h].size;
                if (st->live >= g_leak_slots[h].size) st->live -= g_leak_slots[h].size;
                if (st->n) st->n--;
                g_leak_slots[h].ptr = 1;  /* a tombstone: probing goes on past it */
                break;
            }
            if (!g_leak_slots[h].ptr) break;
        }
        os_unfair_lock_unlock(&g_leak_lock);
    }
    if (!made || !size || (atomic_fetch_add_explicit(&g_leak_tick, 1, memory_order_relaxed) & 63)) return;
    uintptr_t pc[6] = {0, 0, 0, 0, 0, 0};
    int got = 0;
    // Run 122: a FEX thread's frame chain held garbage (fp 0xffff...ff0) and reading it faulted. Only
    // frames inside this thread's own stack are followed.
    static __thread uintptr_t t_stack_lo, t_stack_hi;
    if (!t_stack_hi) {
        t_stack_hi = (uintptr_t)pthread_get_stackaddr_np(pthread_self());
        t_stack_lo = t_stack_hi - pthread_get_stacksize_np(pthread_self());
    }
    uintptr_t fp = (uintptr_t)__builtin_frame_address(0);
    for (int depth = 0; depth < 32 && got < 6 && fp >= t_stack_lo && fp + 16 <= t_stack_hi && !(fp & 7); depth++) {
        const uintptr_t next = ((uintptr_t *)fp)[0], ret = ((uintptr_t *)fp)[1] & 0x0000ffffffffffffull;
        if (ret && (ret < g_malloc_lo || ret >= g_malloc_hi) && ret != (uintptr_t)&leak_logger) pc[got++] = ret;
        if (next <= fp) break;
        fp = next;
    }
    os_unfair_lock_lock(&g_leak_lock);
    const uint32_t site = leak_site_of(pc);
    bool kept = false;
    if (site != UINT32_MAX) {
        uint32_t h = (uint32_t)((made >> 4) * 2654435761u) % LEAK_SLOTS;
        for (uint32_t probe = 0; probe < 32; probe++, h = (h + 1) % LEAK_SLOTS) {
            if (g_leak_slots[h].ptr <= 1) {
                g_leak_slots[h].ptr = made; g_leak_slots[h].size = (uint32_t)size; g_leak_slots[h].site = site;
                g_leak_sites[site].live += size; g_leak_sites[site].n++;
                g_leak_live_total += size;
                kept = true;
                break;
            }
        }
    }
    if (!kept) g_leak_dropped++;
    os_unfair_lock_unlock(&g_leak_lock);
}

static void leak_start(void)
{
    g_leak_slots = calloc(LEAK_SLOTS, sizeof(leak_slot));
    g_leak_sites = calloc(LEAK_SITES, sizeof(leak_site));
    if (!g_leak_slots || !g_leak_sites) return;
    // libsystem_malloc's __TEXT, from its Mach-O header (the shared cache puts other libraries right
    // after it, so a fixed size would skip their frames too).
    Dl_info di;
    if (dladdr((const void *)&malloc, &di) && di.dli_fbase) {
        const struct mach_header_64 *mh = (const struct mach_header_64 *)di.dli_fbase;
        const uint8_t *cmd = (const uint8_t *)(mh + 1);
        for (uint32_t i = 0; i < mh->ncmds; i++) {
            const struct load_command *lc = (const struct load_command *)cmd;
            if (lc->cmd == LC_SEGMENT_64 && !strcmp(((const struct segment_command_64 *)lc)->segname, "__TEXT")) {
                g_malloc_lo = (uintptr_t)di.dli_fbase;
                g_malloc_hi = g_malloc_lo + ((const struct segment_command_64 *)lc)->vmsize;
                break;
            }
            cmd += lc->cmdsize;
        }
    }
    malloc_logger = leak_logger;
    line("leak finder: sampling allocations of any size (1 in 64)");
}

// Run 125: the growing site printed as "other" (the profiler's name table was full). A return address
// as library+offset (and symbol where there is one), not interned.
static void leak_describe(uintptr_t pc, char *out, size_t cap)
{
    if (!pc || pc == 1) { snprintf(out, cap, "-"); return; }
    const char *lib = NULL;
    const void *sa = NULL;
    const char *sym = tl_ld_symbol_at((const void *)pc, &lib, &sa);
    if (lib) {
        const char *slash = strrchr(lib, '/');
        const char *base = slash ? slash + 1 : lib;
        tl_lib *l = tl_ld_find_lib(base);
        snprintf(out, cap, "%s+%#lx%s%.60s", base, l ? (unsigned long)(pc - (uintptr_t)tl_ld_lib_base(l)) : 0ul, sym ? " " : "", sym ? sym : "");
        return;
    }
    Dl_info di;
    if (dladdr((const void *)pc, &di) && di.dli_fname) {
        const char *slash = strrchr(di.dli_fname, '/');
        snprintf(out, cap, "%s:%.70s+%#lx", slash ? slash + 1 : di.dli_fname, di.dli_sname ? di.dli_sname : "?",
                 (unsigned long)(pc - (uintptr_t)(di.dli_saddr ? di.dli_saddr : di.dli_fbase)));
        return;
    }
    snprintf(out, cap, "%#lx%s", (unsigned long)pc, tl_xmem_contains((const void *)pc) ? " (Husk code region)" : " (JIT code or unknown)");
}

static void leak_report(void)
{
    if (!g_leak_sites) return;
    enum { TOP = 8 };
    leak_site top[TOP];
    memset(top, 0, sizeof(top));
    os_unfair_lock_lock(&g_leak_lock);
    for (uint32_t i = 0; i < LEAK_SITES; i++) {
        const leak_site *s = &g_leak_sites[i];
        if (!s->live) continue;
        int at = -1;
        for (int k = 0; k < TOP; k++) if (s->live > top[k].live) { at = k; break; }
        if (at < 0) continue;
        memmove(&top[at + 1], &top[at], sizeof(top[0]) * (size_t)(TOP - 1 - at));
        top[at] = *s;
    }
    const uint64_t total = g_leak_live_total, dropped = g_leak_dropped;
    os_unfair_lock_unlock(&g_leak_lock);
    line("leak finder: ~%llu MiB live in all samples (x64), %llu samples dropped (tables full)",
         (unsigned long long)((total * 64) >> 20), (unsigned long long)dropped);
    // Run 124: the sampled live total stayed at ~121 MiB while tag 2 grew to 894 MiB. Each malloc zone's
    // own count tells a leak (in use grows) from memory malloc keeps after frees (allocated grows).
    vm_address_t *zones = NULL;
    unsigned nzones = 0;
    if (malloc_get_all_zones(mach_task_self(), NULL, &zones, &nzones) == KERN_SUCCESS) {
        for (unsigned i = 0; i < nzones && i < 16; i++) {
            malloc_zone_t *z = (malloc_zone_t *)zones[i];
            malloc_statistics_t st;
            memset(&st, 0, sizeof(st));
            malloc_zone_statistics(z, &st);
            const char *name = malloc_get_zone_name(z);
            line("malloc zone %s: %llu MiB in use (%u blocks), %llu MiB allocated from the system", name ? name : "?",
                 (unsigned long long)(st.size_in_use >> 20), st.blocks_in_use, (unsigned long long)(st.size_allocated >> 20));
        }
    }
    for (int k = 0; k < TOP && top[k].live; k++) {
        char fr[6][120];
        for (int i = 0; i < 6; i++) leak_describe(top[k].pc[i], fr[i], sizeof(fr[i]));
        line("leak finder: ~%llu MiB live (%u samples x64, ~%llu bytes each) from %s <- %s <- %s <- %s <- %s <- %s",
             (unsigned long long)((top[k].live * 64) >> 20), top[k].n,
             (unsigned long long)(top[k].n ? top[k].live / top[k].n : 0), fr[0], fr[1], fr[2], fr[3], fr[4], fr[5]);
    }
}

static void *profiler(void *arg)
{
    (void)arg;
    pthread_setname_np("UB profiler");
    leak_start();
    mach_port_t ports[2] = {0, 0};
    const char *names[2] = {"UnityMain", "UnityGfxDeviceWorker"};
    for (int round = 0;; round++) {  // drop detection for as long as the game runs; full reports for 2 minutes
        for (int tick = 0; tick < 3000; tick++) {  // 15 s
            usleep(5000);
            // Every 250 ms: fewer than 8 frames (under ~30 FPS) after the game is up is a drop, logged
            // with what UnityMain and the GL worker did in that quarter second (at most 40 of them).
            if (tick % 50 == 49) {
                static unsigned long last_frames;
                static int drops_logged;
                const unsigned long frames = tl_egl_frames_presented();
                const unsigned long got = frames - last_frames;
                last_frames = frames;
                if (frames > 600 && got < 8 && drops_logged < 40) {
                    char a[420], b[420];
                    win_top(0, a, sizeof(a));
                    win_top(1, b, sizeof(b));
                    line("drop: %lu frames in 250 ms; UnityMain: %s | GL worker: %s", got, a, b);
                    drops_logged++;
                }
                memset(g_win, 0, sizeof(g_win));
                memset(g_win_total, 0, sizeof(g_win_total));
            }
            for (int w = 0; w < 2; w++) {
                if (!ports[w]) {
                    if (tick % 200) continue;
                    thread_act_array_t list;
                    mach_msg_type_number_t count = 0;
                    if (task_threads(mach_task_self(), &list, &count) != KERN_SUCCESS) continue;
                    for (mach_msg_type_number_t i = 0; i < count; i++) {
                        char nm[64] = "";
                        pthread_t pt = pthread_from_mach_thread_np(list[i]);
                        if (pt) pthread_getname_np(pt, nm, sizeof(nm));
                        if (!ports[w] && !strcmp(nm, names[w])) ports[w] = list[i];
                        else mach_port_deallocate(mach_task_self(), list[i]);
                    }
                    vm_deallocate(mach_task_self(), (vm_address_t)list, count * sizeof(list[0]));
                    if (!ports[w]) continue;
                }
                arm_thread_state64_t st;
                mach_msg_type_number_t n = ARM_THREAD_STATE64_COUNT;
                if (thread_suspend(ports[w]) != KERN_SUCCESS) { ports[w] = 0; continue; }
                const kern_return_t kr = thread_get_state(ports[w], ARM_THREAD_STATE64, (thread_state_t)&st, &n);
                thread_resume(ports[w]);
                if (kr != KERN_SUCCESS) continue;
                const char *where = prof_where((uint64_t)arm_thread_state64_get_pc(st));
                // A wait: who waits. The frame chain (read with vm_read_overwrite, so a bad pointer
                // cannot fault) up to the first frame outside the system's libraries.
                if (!strncmp(where, "libsystem_", 10) || !strncmp(where, "libdispatch", 11) || !strncmp(where, "libc++", 6)) {
                    uint64_t fp = (uint64_t)arm_thread_state64_get_fp(st), lr = (uint64_t)arm_thread_state64_get_lr(st);
                    g_prof_symbols = true;
                    const char *caller = prof_where(lr & 0x0000ffffffffffffull);
                    for (int depth = 0; depth < 16 && (!strncmp(caller, "libsystem_", 10) || !strncmp(caller, "libdispatch", 11) ||
                                                       !strncmp(caller, "libc++", 6) || !strncmp(caller, "app:tl_", 7) ||
                                                       !strncmp(caller, "app:b_", 6) || !strncmp(caller, "app:w_", 6) ||
                                                       !strncmp(caller, "app:bionic_", 11) || !strcmp(caller, "UnityBridgeProbe")); depth++) {
                        uint64_t frame[2] = {0, 0};
                        vm_size_t got = 0;
                        if (!fp || (fp & 7) || vm_read_overwrite(mach_task_self(), (vm_address_t)fp, sizeof(frame), (vm_address_t)frame, &got) != KERN_SUCCESS)
                            break;
                        fp = frame[0];
                        caller = prof_where(frame[1] & 0x0000ffffffffffffull);
                    }
                    g_prof_symbols = false;
                    char nm[120];
                    snprintf(nm, sizeof(nm), "wait<-%s", caller);
                    where = prof_where_name(nm);
                }
                prof_note(w, where);
            }
        }
        // The memory, every 2 minutes for the whole session (run 119: ended after 20 minutes, the
        // footprint 3.1 GB of ~4.1 GB at one minute): what grows, by VM tag.
        if (round % 8 == 7) { ub_memory_dump("UB_MEM"); leak_report(); }
        if (round >= 8) {
            memset(g_prof, 0, sizeof(g_prof));
            memset(g_prof_total, 0, sizeof(g_prof_total));
            continue;
        }
        line("profile: %lu frames presented so far", tl_egl_frames_presented());
        {
            // GPU time (gpu_timing.m): busy is the union of the command buffers' GPU intervals.
            static unsigned long last_frames;
            static struct timespec last_t;
            struct timespec now;
            clock_gettime(CLOCK_MONOTONIC, &now);
            const unsigned long frames = tl_egl_frames_presented();
            double busy, sum, longest;
            unsigned long buffers;
            ub_gpu_timing_take(&busy, &sum, &longest, &buffers);
            if (last_t.tv_sec) {
                const double secs = (now.tv_sec - last_t.tv_sec) + (now.tv_nsec - last_t.tv_nsec) / 1e9;
                const unsigned long n = frames - last_frames;
                static const char *const thermal[] = {"nominal", "fair", "serious", "critical"};
                const int th = ub_thermal_state();
                line("gpu: %.1f FPS over %.0f s; GPU busy %.0f%% (%.1f ms a frame), %.1f command buffers a frame, longest %.1f ms; thermal %s",
                     n / secs, secs, 100.0 * busy / (secs * 1e3), n ? busy / n : 0.0, n ? (double)buffers / n : 0.0, longest,
                     th >= 0 && th < 4 ? thermal[th] : "?");
            }
            last_frames = frames;
            last_t = now;
        }
        // Which threads work: each thread's CPU use now (thread_basic_info.cpu_usage, of TH_USAGE_SCALE),
        // the busiest ones.
        {
            thread_act_array_t list;
            mach_msg_type_number_t count = 0;
            if (task_threads(mach_task_self(), &list, &count) == KERN_SUCCESS) {
                struct { char name[32]; int usage; } busy[64];
                int nb = 0;
                for (mach_msg_type_number_t i = 0; i < count; i++) {
                    thread_basic_info_data_t info;
                    mach_msg_type_number_t n = THREAD_BASIC_INFO_COUNT;
                    if (thread_info(list[i], THREAD_BASIC_INFO, (thread_info_t)&info, &n) == KERN_SUCCESS && info.cpu_usage > 20 && nb < 64) {
                        busy[nb].name[0] = 0;
                        pthread_t pt = pthread_from_mach_thread_np(list[i]);
                        if (pt) pthread_getname_np(pt, busy[nb].name, sizeof(busy[nb].name));
                        if (!busy[nb].name[0]) snprintf(busy[nb].name, sizeof(busy[nb].name), "thread %u", i);
                        busy[nb++].usage = info.cpu_usage;
                    }
                    mach_port_deallocate(mach_task_self(), list[i]);
                }
                vm_deallocate(mach_task_self(), (vm_address_t)list, count * sizeof(list[0]));
                char out[900];
                size_t k = 0;
                for (int i = 0; i < nb && k + 60 < sizeof(out); i++)
                    k += (size_t)snprintf(out + k, sizeof(out) - k, "%s%s %d%%", i ? ", " : "", busy[i].name, busy[i].usage * 100 / TH_USAGE_SCALE);
                line("profile threads using CPU (%u threads): %s", count, nb ? out : "none above 2%");
            }
        }
        prof_report(0, "UnityMain");
        prof_report(1, "GL worker");
    }
    return NULL;
}

static void start_profiler(void)
{
    pthread_t t;
    if (pthread_create(&t, NULL, profiler, NULL) == 0) pthread_detach(t);
}
#else
static void start_profiler(void) {}
#endif

static void start_hang_watch(void)
{
    atexit(on_exit_dump);
    pthread_t t;
    if (pthread_create(&t, NULL, hang_watch, NULL) == 0) pthread_detach(t);
}

// M6: Unity 6000.3 registers initJni as (Context, int contextType, String)V on
// UnityPlayerForActivityOrService, where Husk's tl_unity_run looks for (Context)V or (Context, int)V on
// UnityPlayer and so never calls it. The engine keeps the object initJni is called on and finds the
// player's Java methods (executeMainThreadJobs, initializeGoogleAr, ...) through its class; without the
// call it holds no class at all. UnityPlayer.initialize calls it as initJni(context, 0 (ActivityOrService), "").
jobj *tl_hle_activity(void);
static void unity6_init_jni(void)
{
    // RegisterNatives puts the table on UnityPlayer (run 75: nothing under the host class); either is looked at.
    static const char kHost[] = "com/unity3d/player/UnityPlayerForActivityOrService";
    static const char kSig[] = "(Landroid/content/Context;ILjava/lang/String;)V";
    static const char *const kClasses[] = { "com/unity3d/player/UnityPlayer", kHost, "com/unity3d/player/UnityPlayerForGameActivity" };
    void *fn = NULL;
    const char *where = NULL;
    for (size_t i = 0; i < sizeof(kClasses) / sizeof(kClasses[0]) && !fn; i++) fn = tl_jni_native(where = kClasses[i], "initJni", kSig);
    if (!fn) {
        if (!tl_jni_native("com/unity3d/player/UnityPlayer", "initJni", "(Landroid/content/Context;)V") &&
            !tl_jni_native("com/unity3d/player/UnityPlayer", "initJni", "(Landroid/content/Context;I)V")) {
            // Neither form: say what the engine did register, so the next run can call it.
            line("Unity 6: no initJni%s registered on any player class; what is registered:", kSig);
            for (size_t i = 0; i < sizeof(kClasses) / sizeof(kClasses[0]); i++) {
                tl_jclass *c = tl_jni_class(kClasses[i]);
                char names[900];
                size_t len = 0;
                names[0] = 0;
                for (int k = 0; k < c->nnatives && len + 2 < sizeof(names); k++) {
                    const bool init = strstr(c->natives[k].name, "init") || strstr(c->natives[k].name, "Init");
                    int n = snprintf(names + len, sizeof(names) - len, "%s%s%s", k ? " " : "", c->natives[k].name,
                                     init ? c->natives[k].sig : "");
                    if (n < 0) break;
                    len += (size_t)n < sizeof(names) - len ? (size_t)n : sizeof(names) - len - 1;
                }
                line("  %s (super %s): %d natives: %s", kClasses[i], c->super ? c->super->name : "-", c->nnatives, names);
            }
        }
        return;  // an older player: Husk calls its initJni
    }
    g_unity6 = 1;
    tl_jni_declare(kHost, "com/unity3d/player/UnityPlayer");
    jobj *player = tl_jni_new_object(tl_jni_class(kHost));
    jobj *empty = tl_jni_new_string("");
    // Fixed arity: AAPCS64 code reads these from registers (env, this, context, int, String).
    ((void (*)(void *, void *, void *, uintptr_t, void *))fn)(tl_jni_env(), player, tl_hle_activity(), 0, empty);
    line("Unity 6: initJni(Context, 0, \"\") (registered on %s) done%s", where, tl_jni_pending() ? " (an exception is pending)" : "");
    if (tl_jni_pending()) tl_jni_clear();
}

// M3d: after our own il2cpp_init and tests, the engine loaded up to NativeLoader.load.
int ub_unity_probe_run(const char *unity_dir, const char *app_data, char *out, size_t capacity)
{
    g_out = out; g_cap = capacity; g_len = 0;
    if (capacity) out[0] = 0;
    line("--- Unity's Android engine under Husk's runtime (M3d) ---");
    if (g_ran++) { line("already ran in this app session; reopen the app"); return 3; }
    char apk[1100];
    if (!make_apk(unity_dir, NULL, apk, sizeof(apk))) {
        line("Put libmain.so, libunity.so (Libs/arm64-v8a) and classes.dex (Classes) from Unity's Android player");
        line("(the game's Unity version, Variations/il2cpp/Release) into %s and run again.", unity_dir);
        return 2;
    }
    ub_unity_thread_enter();
    if (!interpose()) { ub_unity_thread_leave(); return 1; }
    {   // the virtual libil2cpp.so as libunity will open it
        void *h = ub_dlopen("/data/app/lib/arm64/libil2cpp.so", 2);
        void *(*domain_get)(void) = (void *(*)(void))ub_dlsym(h, "il2cpp_domain_get");
        void *domain = domain_get ? domain_get() : NULL;
        line("libil2cpp.so (virtual): il2cpp_domain_get() = %p %s", domain, domain ? "ok" : "FAIL");
    }
    const bool ok = start(apk, app_data, NULL);
    line("libil2cpp.so: %d dlopen, %d dlsym (%d not exported)", g_il2cpp_opens, g_il2cpp_syms, g_il2cpp_missing);
    line("UNITY: %s", ok ? "engine loaded (NativeLoader.load succeeded)" : "did not get through (see above)");
    ub_unity_thread_leave();
    return ok ? 0 : 1;
}

// M3e: GameAssembly loaded and wired but il2cpp not started (ub_il2cpp_probe_set_engine_mode); the
// engine starts it. The game's <Game>_Data goes into the APK as the engine's data, then the
// UnityPlayer start-up runs (initJni, the UnityMain thread with nativeRecreateGfxState, nativeResume,
// nativeRender), with file and dlopen traces in the log. Graphics (M3f): ANGLE when the app carries
// it, drawing off-screen into Documents/Frames.
int ub_unity_engine_run(const char *unity_dir, const char *game_data, const char *app_data, char *out, size_t capacity)
{
    g_out = out; g_cap = capacity; g_len = 0;
    if (capacity) out[0] = 0;
    line("--- Unity engine start (M3e): the engine runs il2cpp itself ---");
    if (g_ran++) { line("already ran in this app session; reopen the app"); return 3; }
    char apk[1100];
    if (!make_apk(unity_dir, game_data, apk, sizeof(apk))) return 2;
    // TL_FILE_TRACE off since M3f ran 60 s: file access works, and the engine polls the CPU frequency files
    // every frame (7,500 of 8,200 log lines).
    setenv("TL_DL_TRACE", "1", 1);
    // M3f: who holds the address space. Every guest mmap/munmap; one of 64 MiB or more also names
    // the library function that asked. (TL_EGL_TRACE showed EGL working; off again, it is noisy.)
    setenv("TL_MM_TRACE", "1", 1);
    setenv("TL_NCPU", UB_NCPU, 0);  // job workers: see ub_sched_getaffinity
    // M8: a GL context without error checking (Husk patched in scripts/fetch-husk.sh): ANGLE skips its
    // per-call validation on the GL worker (run 113: busy 82-86 %, a third of it in ANGLE).
    setenv("TL_EGL_NO_ERROR", "1", 0);
    ub_gpu_timing_install();  // GPU time per frame in the profile lines
    tl_jni_register_hle(g_dialog_hle);  // before Husk's own tables: these win
    ub_unity_thread_enter();
    if (!interpose()) { ub_unity_thread_leave(); return 1; }
    ub_memory_dump("UB_MEM before the engine:");
    char frames[1100];
    snprintf(frames, sizeof(frames), "%s/../Frames", unity_dir);
    ui_looper_prepare();  // before libunity's JNI_OnLoad takes the UI thread's looper
    if (!start(apk, app_data, frames)) { ub_unity_thread_leave(); line("UNITY: did not get through NativeLoader.load"); return 1; }
    ub_memory_dump("UB_MEM after NativeLoader.load:");
    // M6: JNI lookups (FindClass, Get*MethodID, unanswered Java methods) for the first 10 s of Unity 6's start.
    tl_jni_set_trace(1);
    unity6_init_jni();
    line("tl_unity_run: initJni, then the UnityMain thread (surface, resume, nativeRender) ...");
    const bool running = tl_unity_run();
    line("tl_unity_run -> %s", running ? "UnityMain started" : "false");
    if (running) start_hang_watch();
    if (running) start_profiler();
    char report[2048];
    for (int s = 1; running && s <= 60; s++) {
        ui_looper_run(1000);
        if (s == 10) tl_jni_set_trace(0);
        if (s == 1 || s == 5 || s == 10 || s == 30 || s == 60) {
            ub_il2cpp_engine_report(report, sizeof(report));
            line("after %d s: %lu frames (%lu presented); libil2cpp.so %d dlopen, %d dlsym (%d not exported); %d regions "
                 "(%d not), %d grown (%d could not); %d threads started; %s", s, tl_unity_frames(), tl_egl_frames_presented(),
                 g_il2cpp_opens, g_il2cpp_syms, g_il2cpp_missing, g_aligned, g_aligned_failed, g_extended, g_extend_failed,
                 g_threads, report);
            ub_memory_dump("UB_MEM");
        }
    }
    line("UNITY: %s, %lu frames", running ? "engine running" : "UnityMain did not start", tl_unity_frames());
    if (running && g_unity6 && g_ui_poll) {
        // Unity 6 keeps posting to the UI thread for as long as it runs: this thread goes on serving it.
        line("UI thread: serving the engine's looper from here on");
        for (;;) ui_looper_run(60000);
    }
    ub_unity_thread_leave();
    return running ? 0 : 1;
}
