/* Preloaded into the stock AR_Creator (plan B: overlay by intercepting EGL swap).
   1. Wraps eglSwapBuffers / eglSwapBuffersWithDamageEXT / ...KHR.
   2. Before each real swap, paints opaque rectangles from /dev/shm/hud_rect.bin
      straight into the stock surface (glClear + glScissor, no textures/shaders),
      so the native AR frame of that frame is replaced.
   3. Kill switch: while /dev/shm/hud_off exists, paint nothing and let the
      native frame through unchanged.
   No firmware bytes are modified on disk and no firmware function is called. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <link.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <errno.h>
#include <unistd.h>
#include <stdarg.h>
#include <pthread.h>
#include <time.h>
#include <fcntl.h>

typedef void *EGLDisplay;
typedef void *EGLSurface;
typedef unsigned EGLBoolean;
typedef long EGLint;

static EGLBoolean (*real_swap)(EGLDisplay, EGLSurface);
static EGLBoolean (*real_query)(EGLDisplay, EGLSurface, EGLint, EGLint *);
static EGLSurface g_surface;
static int g_sw, g_sh;
static EGLBoolean (*real_swap_damage)(EGLDisplay, EGLSurface, EGLint *, EGLint);
static EGLBoolean (*real_swap_khr)(EGLDisplay, EGLSurface, EGLint *, EGLint);
static void *(*real_get_proc)(const char *);
static unsigned entry_swap, entry_damage, entry_khr;
static int g_sleep_pump;
static EGLDisplay g_pump_dpy;
static EGLSurface g_pump_surf;
static void *g_pump_ctx;
static int g_pump_hz;
static int g_pump_started;
static unsigned g_pump_count;
static EGLBoolean (*real_make_current)(EGLDisplay, EGLSurface, EGLSurface, void *);
static void *(*real_get_ctx)(void);
static pthread_t g_render_tid;
static pthread_t g_swap_tid;
static int g_captured;
static int g_pending;


EGLBoolean eglSwapBuffers(EGLDisplay, EGLSurface);
EGLBoolean eglSwapBuffersWithDamageEXT(EGLDisplay, EGLSurface, EGLint *, EGLint);
EGLBoolean eglSwapBuffersWithDamageKHR(EGLDisplay, EGLSurface, EGLint *, EGLint);
static void (*glViewport)(int, int, int, int);
static void (*glClearColor)(float, float, float, float);
static void (*glClear)(unsigned);
static void (*glEnable)(unsigned);
static void (*glDisable)(unsigned);
static void (*glScissor)(int, int, int, int);
static void (*glGetIntegerv)(unsigned, int *);
static void (*glGetFloatv)(unsigned, float *);
static void (*glGetBooleanv)(unsigned, unsigned char *);
static unsigned char (*glIsEnabled)(unsigned);
static void (*glColorMask)(unsigned char, unsigned char, unsigned char, unsigned char);
static void (*glBindFramebuffer)(unsigned, unsigned);

static double now_seconds(void);
static int g_ready;
static int g_painted;
static double g_rect_time;
static int g_holding;
static int g_skip_frames;
static int g_hold_blanked;
static int g_blank_on_expiry = -1;
static double g_budget_us = -1;
static void band_refresh(void);
static void clear_box(int, int, int, int, float, float, float, float);
static int g_band_y0, g_band_y1, g_band_active;
static unsigned swaps;
static int g_pump;
static int g_overlay;
static long g_pump_total, g_pump_frames;

#define GL_COLOR_BUFFER_BIT 0x4000u
#define GL_SCISSOR_TEST 0x0C11u

__attribute__((unused)) static void logf(const char *format, ...) {
    va_list args;
    va_start(args, format);
    FILE *file = fopen("/tmp/hud_inject.log", "a");
    if (file) {
        vfprintf(file, format, args);
        fputc('\n', file);
        fclose(file);
    }
    va_end(args);
}

static void *pick(void *handle, const char *name) {
    if (handle == (void *) 1) {
        void *symbol = dlsym(RTLD_DEFAULT, name);
        if (symbol) return symbol;
    }
    void *entry = (handle == (void *) 1) ? 0 : (handle ? dlsym(handle, name) : 0);
    if (!entry) dprintf(2, "HUD_INJECT_MISSING %s\n", name);
    return entry;
}

static void load_gles(void) {
    if (glClear) return;
    void *g = dlopen("libGLESv2.so.2", RTLD_NOW | RTLD_GLOBAL);
    if (!g) g = dlopen("libGLESv2.so.1", RTLD_NOW | RTLD_GLOBAL);
    dprintf(2, "HUD_INJECT_GLES handle=%p\n", g);
    glViewport = (void *) pick(g, "glViewport");
    glClearColor = (void *) pick(g, "glClearColor");
    glClear = (void *) pick(g, "glClear");
    glEnable = (void *) pick(g, "glEnable");
    glDisable = (void *) pick(g, "glDisable");
    glScissor = (void *) pick(g, "glScissor");
    glGetIntegerv = (void *) pick(g, "glGetIntegerv");
    glGetFloatv = (void *) pick(g, "glGetFloatv");
    glGetBooleanv = (void *) pick(g, "glGetBooleanv");
    glIsEnabled = (void *) pick(g, "glIsEnabled");
    glColorMask = (void *) pick(g, "glColorMask");
    glBindFramebuffer = (void *) pick(g, "glBindFramebuffer");
}

static void band(int y, int height, float red, float green, float blue) {
    glEnable(GL_SCISSOR_TEST);
    glScissor(0, y, 1120, height);
    glClearColor(red, green, blue, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    glDisable(GL_SCISSOR_TEST);
}


/* ---- real-time frame channel: /dev/shm/hud_frame.bin -------------------- */
typedef unsigned GLuint; typedef int GLint; typedef unsigned GLenum;
typedef int GLsizei; typedef char GLchar; typedef unsigned char GLubyte;

static GLuint (*p_glCreateShader)(GLenum);
static void (*p_glShaderSource)(GLuint, GLsizei, const GLchar *const *, const GLint *);
static void (*p_glCompileShader)(GLuint);
static GLuint (*p_glCreateProgram)(void);
static void (*p_glAttachShader)(GLuint, GLuint);
static void (*p_glLinkProgram)(GLuint);
static void (*p_glUseProgram)(GLuint);
static GLint (*p_glGetUniformLocation)(GLuint, const GLchar *);
static void (*p_glUniform1i)(GLint, GLint);
static void (*p_glGenTextures)(GLsizei, GLuint *);
static void (*p_glBindTexture)(GLenum, GLuint);
static void (*p_glTexImage2D)(GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const void *);
static void (*p_glTexParameteri)(GLenum, GLenum, GLint);
static void (*p_glActiveTexture)(GLenum);
static GLint (*p_glGetAttribLocation)(GLuint, const GLchar *);
static void (*p_glVertexAttribPointer)(GLuint, GLint, GLenum, GLubyte, GLsizei, const void *);
static void (*p_glEnableVertexAttribArray)(GLuint);
static void (*p_glDrawArrays)(GLenum, GLint, GLsizei);
static void (*p_glPixelStorei)(GLenum, GLint);
static const unsigned char *(*p_glGetString)(GLenum);
static void (*p_glEnableClientState)(GLenum);
static void (*p_glDisableClientState)(GLenum);
static void (*p_glVertexPointer)(GLint, GLenum, GLsizei, const void *);
static void (*p_glTexCoordPointer)(GLint, GLenum, GLsizei, const void *);
static void (*p_glTexEnvi)(GLenum, GLenum, GLint);
static void (*p_glMatrixMode)(GLenum);
static void (*p_glLoadIdentity)(void);
static int g_gles1 = -1;

static GLuint g_program, g_texture;
static unsigned char *g_pixels; static int g_tex_w, g_tex_h;
static unsigned g_frame_seq;

struct frame_header { char magic[4]; unsigned seq, w, h, stride; };

static int load_shader_api(void) {
    static int done, ok;
    if (done) return ok;
    done = 1;
    void *h = (void *) 1;  /* prefer the app's already-loaded GL library */
    if (!dlsym(RTLD_DEFAULT, "glCreateShader")) {
        h = dlopen("libGLESv2.so.2", RTLD_LAZY);
        if (!h) h = dlopen("libGLESv2.so", RTLD_LAZY);
        if (!h) return 0;
    }
    p_glCreateShader = pick(h, "glCreateShader");
    p_glShaderSource = pick(h, "glShaderSource");
    p_glCompileShader = pick(h, "glCompileShader");
    p_glCreateProgram = pick(h, "glCreateProgram");
    p_glAttachShader = pick(h, "glAttachShader");
    p_glLinkProgram = pick(h, "glLinkProgram");
    p_glUseProgram = pick(h, "glUseProgram");
    p_glGetUniformLocation = pick(h, "glGetUniformLocation");
    p_glUniform1i = pick(h, "glUniform1i");
    p_glGenTextures = pick(h, "glGenTextures");
    p_glBindTexture = pick(h, "glBindTexture");
    p_glTexImage2D = pick(h, "glTexImage2D");
    p_glTexParameteri = pick(h, "glTexParameteri");
    p_glActiveTexture = pick(h, "glActiveTexture");
    p_glGetAttribLocation = pick(h, "glGetAttribLocation");
    p_glVertexAttribPointer = pick(h, "glVertexAttribPointer");
    p_glEnableVertexAttribArray = pick(h, "glEnableVertexAttribArray");
    p_glDrawArrays = pick(h, "glDrawArrays");
    p_glPixelStorei = pick(h, "glPixelStorei");
    p_glGetString = pick(h, "glGetString");
    p_glEnableClientState = pick(h, "glEnableClientState");
    p_glDisableClientState = pick(h, "glDisableClientState");
    p_glVertexPointer = pick(h, "glVertexPointer");
    p_glTexCoordPointer = pick(h, "glTexCoordPointer");
    p_glTexEnvi = pick(h, "glTexEnvi");
    p_glMatrixMode = pick(h, "glMatrixMode");
    p_glLoadIdentity = pick(h, "glLoadIdentity");
    ok = p_glCreateShader && p_glShaderSource && p_glCompileShader && p_glCreateProgram &&
         p_glAttachShader && p_glLinkProgram && p_glUseProgram && p_glGetUniformLocation &&
         p_glUniform1i && p_glGenTextures && p_glBindTexture && p_glTexImage2D &&
         p_glTexParameteri && p_glActiveTexture && p_glGetAttribLocation &&
         p_glVertexAttribPointer && p_glEnableVertexAttribArray && p_glDrawArrays && p_glPixelStorei;
    return ok;
}

static int init_texture_pipeline(void) {
    if (g_program) return 1;
    if (!load_shader_api()) return 0;
    static const char *vs =
        "attribute vec2 pos; varying vec2 uv;"
        "void main(){ uv = vec2(pos.x * 0.5 + 0.5, 0.5 - pos.y * 0.5);"
        " gl_Position = vec4(pos, 0.0, 1.0); }";
    static const char *fs =
        "precision mediump float; varying vec2 uv; uniform sampler2D tex;"
        "void main(){ gl_FragColor = texture2D(tex, uv); }";
    GLuint v = p_glCreateShader(0x8B31u), f = p_glCreateShader(0x8B30u);
    p_glShaderSource(v, 1, &vs, 0); p_glCompileShader(v);
    p_glShaderSource(f, 1, &fs, 0); p_glCompileShader(f);
    g_program = p_glCreateProgram();
    p_glAttachShader(g_program, v); p_glAttachShader(g_program, f);
    p_glLinkProgram(g_program);
    p_glGenTextures(1, &g_texture);
    dprintf(2, "HUD_FRAME_PIPELINE program=%u texture=%u\n", g_program, g_texture);
    return g_program != 0;
}

static const unsigned char *frame_refresh(void) {
    static unsigned last_seq;
    FILE *f = fopen("/dev/shm/hud_frame.bin", "rb");
    if (!f) return g_pixels;
    struct frame_header head;
    if (fread(&head, sizeof head, 1, f) != 1 || memcmp(head.magic, "HUD1", 4) ||
        head.w == 0 || head.h == 0 || head.w > 4096 || head.h > 4096 ||
        head.seq == last_seq) {
        fclose(f);
        return g_pixels;
    }
    size_t bytes = (size_t) head.stride * head.h;
    unsigned char *buffer = malloc(bytes);
    if (!buffer) { fclose(f); return g_pixels; }
    if (fread(buffer, 1, bytes, f) != bytes) { free(buffer); fclose(f); return g_pixels; }
    fclose(f);
    free(g_pixels);
    g_pixels = buffer; g_tex_w = (int) head.w; g_tex_h = (int) head.h; g_frame_seq = head.seq;
    last_seq = head.seq;
    dprintf(2, "HUD_FRAME_LOAD seq=%u %dx%d\n", head.seq, g_tex_w, g_tex_h);
    return g_pixels;
}

static void detect_gles(void) {
    if (g_gles1 >= 0) return;
    if (!p_glGetString) p_glGetString = dlsym(RTLD_DEFAULT, "glGetString");
    const unsigned char *version = p_glGetString ? p_glGetString(0x1F02u) : 0;
    const unsigned char *renderer = p_glGetString ? p_glGetString(0x1F01u) : 0;
    dprintf(2, "HUD_FRAME_GL version=%s renderer=%s\n",
            version ? (const char *) version : "?", renderer ? (const char *) renderer : "?");
    g_gles1 = (version && version[0] == 'O' && strstr((const char *) version, "ES-CM")) ? 1 : 0;
}

static int draw_frame_gles1(void) {
    static const float verts[8] = {-1.f, -1.f, 1.f, -1.f, -1.f, 1.f, 1.f, 1.f};
    static const float uvs[8] = {0.f, 1.f, 1.f, 1.f, 0.f, 0.f, 1.f, 0.f};
    if (!p_glEnableClientState || !p_glVertexPointer || !p_glTexCoordPointer) return 0;
    if (p_glMatrixMode) { p_glMatrixMode(0x1701u); if (p_glLoadIdentity) p_glLoadIdentity();
                          p_glMatrixMode(0x1700u); if (p_glLoadIdentity) p_glLoadIdentity(); }
    glEnable(0x0DE1u);
    p_glBindTexture(0x0DE1u, g_texture);
    p_glTexParameteri(0x0DE1u, 0x2801u, 0x2601u);
    p_glTexParameteri(0x0DE1u, 0x2800u, 0x2601u);
    p_glTexImage2D(0x0DE1u, 0, 0x1908, g_tex_w, g_tex_h, 0, 0x1908, 0x1401u, g_pixels);
    if (p_glTexEnvi) p_glTexEnvi(0x2300u, 0x2200u, 0x1E01u);
    p_glEnableClientState(0x8074u);
    p_glEnableClientState(0x8078u);
    p_glVertexPointer(2, 0x1406u, 0, verts);
    p_glTexCoordPointer(2, 0x1406u, 0, uvs);
    p_glDrawArrays(0x0005u, 0, 4);
    p_glDisableClientState(0x8074u);
    p_glDisableClientState(0x8078u);
    return 1;
}

static int draw_frame(void) {
    if (!frame_refresh() || !g_tex_w) return 0;
    detect_gles();
    if (g_gles1 == 1) {
        static int reported;
        if (!reported) { reported = 1; dprintf(2, "HUD_FRAME_PATH gles1\n"); }
        return draw_frame_gles1();
    }
    if (!init_texture_pipeline()) return 0;
    static const float verts[8] = {-1.f, -1.f, 1.f, -1.f, -1.f, 1.f, 1.f, 1.f};
    p_glPixelStorei(0x0D05u, 1);
    p_glActiveTexture(0x84C0u);
    p_glBindTexture(0x0DE1u, g_texture);
    p_glTexParameteri(0x0DE1u, 0x2801u, 0x2601u);
    p_glTexParameteri(0x0DE1u, 0x2800u, 0x2601u);
    p_glTexImage2D(0x0DE1u, 0, 0x1908, g_tex_w, g_tex_h, 0, 0x1908, 0x1401u, g_pixels);
    p_glUseProgram(g_program);
    p_glUniform1i(p_glGetUniformLocation(g_program, "tex"), 0);
    GLint loc = p_glGetAttribLocation(g_program, "pos");
    p_glEnableVertexAttribArray((GLuint) loc);
    p_glVertexAttribPointer((GLuint) loc, 2, 0x1406u, 0, 0, verts);
    p_glDrawArrays(0x0005u, 0, 4);
    return 1;
}

static int draw_frame_letterboxed(void) {
    if (!g_pixels || !g_tex_w) return 0;
    int width = 1120, height = 780;
    float scale_w = (float) width / (float) g_tex_w;
    float scale_h = (float) height / (float) g_tex_h;
    float scale = scale_w < scale_h ? scale_w : scale_h;
    int draw_w = (int) (g_tex_w * scale), draw_h = (int) (g_tex_h * scale);
    int draw_x = (width - draw_w) / 2, draw_y = (height - draw_h) / 2;
    if (glBindFramebuffer) glBindFramebuffer(0x8D40, 0);
    glViewport(0, 0, width, height);
    glDisable(GL_SCISSOR_TEST);
    glClearColor(0.f, 0.f, 0.f, 1.f);
    glClear(GL_COLOR_BUFFER_BIT);
    glViewport(draw_x, draw_y, draw_w, draw_h);
    return draw_frame();
}

__attribute__((constructor)) static void install(void) {
    if (getenv("HUD_SLEEP_PUMP")) g_sleep_pump = 1;
    const char *pump = getenv("HUD_PUMP");
    const char *mode = getenv("HUD_MODE");
    g_overlay = mode && strstr(mode, "overlay") ? 1 : 0;
    if (pump) g_pump = atoi(pump);
    if (g_pump > 0) {
        const char *cap = getenv("HUD_PUMP_MAX");
        g_pump_total = cap ? atol(cap) : 3000;
        dprintf(2, "HUD_PUMP on extra=%d cap=%ld\n", g_pump, g_pump_total);
    }
    dprintf(2, "HUD_BUILD 55 pump=%d overlay=%d\n", g_pump, g_overlay);
    g_ready = 1;
}

/* ---- rect-list frame channel: /dev/shm/hud_rect.bin -------------------- */
struct rect_entry { int x, y, w, h; unsigned char r, g, b, a; };
static struct rect_entry *g_rects; static unsigned g_rect_count, g_rect_seq;

static int rect_refresh(void) {
    static unsigned last_seq;
    FILE *f = fopen("/dev/shm/hud_rect.bin", "rb");
    if (!f) return 0;
    char magic[4]; unsigned seq, count;
    if (fread(magic, 1, 4, f) != 4 || memcmp(magic, "HUDR", 4) ||
        fread(&seq, 4, 1, f) != 1 || fread(&count, 4, 1, f) != 1 ||
        count == 0 || count > 4096 || seq == last_seq) { fclose(f); return 0; }
    struct rect_entry *list = malloc(sizeof(struct rect_entry) * count);
    if (!list) { fclose(f); return 0; }
    if (fread(list, sizeof(struct rect_entry), count, f) != count) { free(list); fclose(f); return 0; }
    fclose(f);
    free(g_rects);
    g_rects = list; g_rect_count = count; g_rect_seq = seq; last_seq = seq;
    g_rect_time = now_seconds();
    g_hold_blanked = 0;
    if (g_holding) { g_holding = 0; dprintf(2, "HUD_HOLD resume\n"); }
    dprintf(2, "HUD_RECT_LOAD seq=%u count=%u\n", seq, count);
    struct timespec stamp; clock_gettime(1, &stamp);
    FILE *trace = fopen("/tmp/hud_trace.log", "a");
    if (trace) {
        fprintf(trace, "LOAD %u %.3f\n", seq, stamp.tv_sec + stamp.tv_nsec / 1e9);
        fclose(trace);
    }
    return 1;
}

struct gl_saved {
    int scissor[4], viewport[4], fbo;
    float clear[4];
    unsigned char mask[4];
    unsigned char scissor_en, blend_en, depth_en;
};

static void state_save(struct gl_saved *s) {
    int zero[4] = {0, 0, 0, 0};
    s->scissor[0] = s->scissor[1] = s->scissor[2] = s->scissor[3] = 0;
    s->viewport[0] = s->viewport[1] = s->viewport[2] = s->viewport[3] = 0;
    s->fbo = 0;
    s->clear[0] = s->clear[1] = s->clear[2] = s->clear[3] = 0.f;
    s->mask[0] = s->mask[1] = s->mask[2] = s->mask[3] = 1;
    if (glGetIntegerv) { glGetIntegerv(0x0C10, s->scissor); glGetIntegerv(0x0BA2, s->viewport); glGetIntegerv(0x8CA6, &s->fbo); }
    if (glGetFloatv) glGetFloatv(0x0C22, s->clear);
    if (glGetBooleanv) glGetBooleanv(0x0C23, s->mask);
    s->scissor_en = glIsEnabled ? glIsEnabled(0x0C11) : 1;
    s->blend_en = glIsEnabled ? glIsEnabled(0x0BE2) : 0;
    s->depth_en = glIsEnabled ? glIsEnabled(0x0B71) : 1;
    (void) zero;
}

static void state_restore(const struct gl_saved *s) {
    if (glBindFramebuffer && s->fbo) glBindFramebuffer(0x8D40, (unsigned) s->fbo);
    glViewport(s->viewport[0], s->viewport[1], s->viewport[2], s->viewport[3]);
    glScissor(s->scissor[0], s->scissor[1], s->scissor[2], s->scissor[3]);
    glClearColor(s->clear[0], s->clear[1], s->clear[2], s->clear[3]);
    if (glColorMask) glColorMask(s->mask[0], s->mask[1], s->mask[2], s->mask[3]);
    if (s->scissor_en) glEnable(0x0C11); else glDisable(0x0C11);
    if (s->blend_en) glEnable(0x0BE2); else glDisable(0x0BE2);
    if (s->depth_en) glEnable(0x0B71); else glDisable(0x0B71);
}

static int mode_overlay(void) {
    static double checked;
    static int state;
    double now = now_seconds();
    if (now - checked < 0.5) return state;
    checked = now;
    int overlay = g_overlay;
    char buf[32] = {0};
    FILE *f = fopen("/dev/shm/hud_mode", "r");
    if (!f) f = fopen("/tmp/hud_mode", "r");
    if (f) {
        if (fgets(buf, sizeof buf, f)) overlay = strstr(buf, "overlay") ? 1 : 0;
        fclose(f);
    }
    if (overlay != state) dprintf(2, overlay ? "HUD_MODE overlay\n" : "HUD_MODE full\n");
    state = overlay;
    return state;
}

static int draw_rects(void) {
    rect_refresh();
    if (!g_rects || !g_rect_count) return 0;
    if (g_sw < 64 || g_sh < 64) return 0;
    struct gl_saved saved;
    state_save(&saved);
    int overlay = mode_overlay();
    band_refresh();
    float sx = (float) g_sw / 1120.f, sy = (float) g_sh / 780.f;
    int by0 = g_band_active ? (int) (g_band_y0 * sy) : 0;
    int by1 = g_band_active ? (int) (g_band_y1 * sy) : g_sh;
    if (glBindFramebuffer) glBindFramebuffer(0x8D40, 0);
    glViewport(0, 0, g_sw, g_sh);
    glDisable(GL_SCISSOR_TEST);
    glEnable(GL_SCISSOR_TEST);
    if (!overlay) {
        if (g_band_active) {
            clear_box(0, 0, g_sw, by0, 0.f, 0.f, 0.f, 1.f);
            clear_box(0, by1, g_sw, g_sh - by1, 0.f, 0.f, 0.f, 1.f);
        } else {
            glScissor(0, 0, g_sw, g_sh);
            glClearColor(0.f, 0.f, 0.f, 1.f);
            glClear(GL_COLOR_BUFFER_BIT);
        }
    }
    for (unsigned i = 0; i < g_rect_count; ++i) {
        const struct rect_entry *r = &g_rects[i];
        int rx = (int) (r->x * sx), ry = (int) (r->y * sy);
        int rw = (int) (r->w * sx), rh = (int) (r->h * sy);
        if (rx < 0) { rw += rx; rx = 0; }
        if (ry < 0) { rh += ry; ry = 0; }
        if (rx + rw > g_sw) rw = g_sw - rx;
        if (ry + rh > g_sh) rh = g_sh - ry;
        if (rw <= 0 || rh <= 0) continue;
        float cr = r->r / 255.f, cg = r->g / 255.f, cb = r->b / 255.f, ca = r->a / 255.f;
        if (!g_band_active) {
            clear_box(rx, ry, rw, rh, cr, cg, cb, ca);
            continue;
        }
        int top_end = ry + rh < by0 ? ry + rh : by0;
        if (top_end > ry) clear_box(rx, ry, rw, top_end - ry, cr, cg, cb, ca);
        int bot_start = ry > by1 ? ry : by1;
        if (ry + rh > bot_start) clear_box(rx, bot_start, rw, ry + rh - bot_start, cr, cg, cb, ca);
    }
    glDisable(GL_SCISSOR_TEST);
    state_restore(&saved);
    return 1;
}

static void surface_size(EGLDisplay display, EGLSurface surface) {
    if (surface == g_surface && g_sw > 0) return;
    if (!real_query) real_query = (void *) dlsym(RTLD_NEXT, "eglQuerySurface");
    EGLint width = 0, height = 0;
    if (real_query) {
        real_query(display, surface, 0x3057, &width);
        real_query(display, surface, 0x3056, &height);
    }
    g_surface = surface; g_sw = (int) width; g_sh = (int) height;
    dprintf(2, "HUD_SURFACE ptr=%p %dx%d\n", (void *) surface, g_sw, g_sh);
}

static void band_refresh(void) {
    static double checked;
    double now = now_seconds();
    if (now - checked < 0.5) return;
    checked = now;
    int y0 = 0, y1 = 0, active = 0;
    const char *env = getenv("HUD_BAND");
    char buf[64] = {0};
    if (env) snprintf(buf, sizeof buf, "%s", env);
    FILE *f = fopen("/dev/shm/hud_band", "r");
    if (!f) f = fopen("/tmp/hud_band", "r");
    if (f) {
        if (fgets(buf, sizeof buf, f)) { }
        fclose(f);
    }
    if (buf[0]) {
        int a = 0, b = 0;
        char sep = 0;
        if (sscanf(buf, "%d%c%d", &a, &sep, &b) == 3 && (sep == ',' || sep == ' ' || sep == ':') && b > a) {
            y0 = a; y1 = b; active = 1;
        }
    }
    if (active) {
        if (y0 < 0) y0 = 0;
        if (y1 > 780) y1 = 780;
    }
    if (active != g_band_active || y0 != g_band_y0 || y1 != g_band_y1) {
        g_band_active = active; g_band_y0 = y0; g_band_y1 = y1;
        if (active) dprintf(2, "HUD_BAND y=%d..%d\n", y0, y1);
        else dprintf(2, "HUD_BAND off\n");
    }
}

static void clear_box(int rx, int ry, int rw, int rh, float r, float g, float b, float a) {
    if (rw <= 0 || rh <= 0) return;
    int y = g_sh - (ry + rh);
    glScissor(rx, y, rw, rh);
    glClearColor(r, g, b, a);
    glClear(GL_COLOR_BUFFER_BIT);
}

static int surface_ok(void) {
    if (g_sw < 64 || g_sh < 64) return 0;
    const char *env = getenv("HUD_MIN_H");
    int min_h = env ? atoi(env) : 400;
    if (g_sh < min_h) return 0;
    return 1;
}

static EGLBoolean swap_full(EGLDisplay display, EGLSurface surface, int prefer_khr) {
    if (!real_swap) real_swap = (void *) dlsym(RTLD_NEXT, "eglSwapBuffers");
    if (real_swap) return real_swap(display, surface);
    EGLint full[4] = {0, 0, g_sw, g_sh};
    if (prefer_khr) {
        if (!real_swap_khr) real_swap_khr = (void *) dlsym(RTLD_NEXT, "eglSwapBuffersWithDamageKHR");
        if (real_swap_khr) return real_swap_khr(display, surface, full, 1);
    }
    if (!real_swap_damage) real_swap_damage = (void *) dlsym(RTLD_NEXT, "eglSwapBuffersWithDamageEXT");
    if (real_swap_damage) return real_swap_damage(display, surface, full, 1);
    return 0;
}

static double now_seconds(void) {
    struct timespec stamp;
    clock_gettime(1, &stamp);
    return stamp.tv_sec + stamp.tv_nsec / 1e9;
}

static double g_fps_mark;
static unsigned g_fps_frames;
static double g_paint_us;
static unsigned g_paint_count;

static void paint_body(void);
static int g_force_clear = -1;

static void force_clear(void) {
    if (g_force_clear < 0) g_force_clear = getenv("HUD_FORCE_CLEAR") ? 1 : 0;
    if (!g_force_clear) return;
    if (!glClearColor || !glClear || !glViewport || !glDisable) return;
    if (glBindFramebuffer) glBindFramebuffer(0x8D40, 0);
    glViewport(0, 0, g_sw, g_sh);
    glDisable(GL_SCISSOR_TEST);
    glClearColor(1.0f, 0.0f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    g_painted = 1;
}

int nanosleep(const struct timespec *request, struct timespec *remaining) {
    static int (*real_nanosleep)(const struct timespec *, struct timespec *);
    if (!real_nanosleep) real_nanosleep = (void *) dlsym(RTLD_NEXT, "nanosleep");
    if (g_sleep_pump && g_captured && real_swap && g_pump_dpy) {
        if (pthread_equal(pthread_self(), g_render_tid)) {
            /* 回到构建 53：在渲染线程上自己画+swap */
            if (real_make_current && g_pump_ctx
                && real_make_current(g_pump_dpy, g_pump_surf, g_pump_surf, g_pump_ctx)) {
                paint_body();
                force_clear();
                real_swap(g_pump_dpy, g_pump_surf);
            }
        }
        ++g_pump_count;
        if (g_pump_count % 10 == 1)
            dprintf(2, "HUD_SLEEP_PUMP n=%u\n", g_pump_count);
    }
    if (getenv("HUD_NO_SLEEP") && request && request->tv_sec >= 1) {
        struct timespec zero = {0, 0};
        return real_nanosleep ? real_nanosleep(&zero, remaining) : 0;
    }
    return real_nanosleep ? real_nanosleep(request, remaining) : -1;
}

static void paint_timed(void) {
    static double previous;
    static unsigned calls;
    double begin = now_seconds();
    if (calls < 200) {
        FILE *calls_log = fopen("/dev/shm/hud_calls.log", "a");
        if (calls_log) {
            fprintf(calls_log, "CALL %u t=%.3f dt=%.4f\n", calls, begin,
                    previous > 0 ? begin - previous : 0.0);
            fclose(calls_log);
        }
    }
    previous = begin;
    ++calls;
    paint_body();
    double spent = (now_seconds() - begin) * 1e6;
    if (g_budget_us < 0) {
        const char *b = getenv("HUD_BUDGET_US");
        g_budget_us = b ? atof(b) : 8000.0;
    }
    if (g_budget_us > 0 && g_painted && spent > g_budget_us) {
        g_skip_frames = 1;
        static double last_warn;
        if (begin - last_warn > 5.0) {
            last_warn = begin;
            dprintf(2, "HUD_BUDGET over spent_us=%.0f budget_us=%.0f skip=1\n", spent, g_budget_us);
        }
    }
    g_paint_us += spent;
    ++g_paint_count;
    ++g_fps_frames;
    if (g_fps_mark == 0.0) g_fps_mark = begin;
    double elapsed = begin - g_fps_mark;
    if (elapsed >= 5.0) {
        dprintf(2, "HUD_PERF fps=%.2f frames=%u avg_paint_us=%.0f pid=%d\n",
                g_fps_frames / elapsed, g_fps_frames, g_paint_us / (g_paint_count ? g_paint_count : 1), getpid());
        FILE *perf = fopen("/tmp/hud_perf.log", "a");
        if (perf) {
            fprintf(perf, "PERF fps=%.2f frames=%u avg_paint_us=%.0f\n",
                    g_fps_frames / elapsed, g_fps_frames, g_paint_us / (g_paint_count ? g_paint_count : 1));
            fclose(perf);
        }
        g_fps_mark = begin; g_fps_frames = 0; g_paint_us = 0; g_paint_count = 0;
    }
}

/* 存在 /dev/shm/hud_off 或 /tmp/hud_off 时不画，交还原厂画面（kill switch） */
static int hud_off(void) {
    static double checked;
    static int state, logged = -1;
    double now = now_seconds();
    if (now - checked < 0.5) return state;
    checked = now;
    int a = access("/dev/shm/hud_off", 0), b = access("/tmp/hud_off", 0);
    state = (a == 0) || (b == 0);
    if (state != logged) {
        logged = state;
        dprintf(2, state ? "HUD_OFF on shm=%d tmp=%d\n" : "HUD_OFF off shm=%d tmp=%d\n", a, b);
    }
    return state;
}

static int surface_ok(void);
static void band_refresh(void);
static void clear_box(int, int, int, int, float, float, float, float);

static void paint_body(void) {
    g_painted = 0;
    if (hud_off()) return;
    if (g_skip_frames > 0) { --g_skip_frames; return; }
    static double hold = -1;
    if (hold < 0) {
        const char *h = getenv("HUD_HOLD");
        hold = h ? atof(h) : 0.0;
        g_blank_on_expiry = getenv("HUD_HOLD_BLANK") ? 1 : 0;
    }
    {
        static double checked;
        double now = now_seconds();
        if (now - checked > 0.5) {
            checked = now;
            char buf[32] = {0};
            FILE *hf = fopen("/dev/shm/hud_hold", "r");
            if (!hf) hf = fopen("/tmp/hud_hold", "r");
            if (hf) {
                if (fgets(buf, sizeof buf, hf)) hold = atof(buf);
                fclose(hf);
            }
        }
    }
    if (g_rects && hold > 0 && now_seconds() - g_rect_time > hold) {
        if (!g_holding) { g_holding = 1; dprintf(2, "HUD_HOLD release %.0fs\n", hold); }
        if (g_blank_on_expiry && !g_hold_blanked && g_sw > 0) {
            g_hold_blanked = 1;
            if (glClear) {
                struct gl_saved saved;
                state_save(&saved);
                if (glBindFramebuffer) glBindFramebuffer(0x8D40, 0);
                glViewport(0, 0, g_sw, g_sh);
                glEnable(GL_SCISSOR_TEST);
                if (g_band_active) {
                    int by0 = (int) (g_band_y0 * (float) g_sh / 780.f);
                    int by1 = (int) (g_band_y1 * (float) g_sh / 780.f);
                    clear_box(0, 0, g_sw, by0, 0.f, 0.f, 0.f, 1.f);
                    clear_box(0, by1, g_sw, g_sh - by1, 0.f, 0.f, 0.f, 1.f);
                } else {
                    clear_box(0, 0, g_sw, g_sh, 0.f, 0.f, 0.f, 1.f);
                }
                glDisable(GL_SCISSOR_TEST);
                state_restore(&saved);
                g_painted = 1;
                dprintf(2, "HUD_HOLD blank\n");
            }
        }
        return;
    }
    load_gles();
    if (!glClear || !glScissor) return;
    {
        if (draw_rects()) {
            g_painted = 1;
            if (swaps % 30 == 0)
                dprintf(2, "HUD_RECT_SWAP pid=%d n=%u seq=%u count=%u\n",
                        getpid(), swaps, g_rect_seq, g_rect_count);
            return;
        }
        frame_refresh();
        if (g_pixels && draw_frame_letterboxed()) {
            if (swaps % 30 == 0)
                dprintf(2, "HUD_FRAME_SWAP pid=%d n=%u seq=%u %dx%d\n",
                        getpid(), swaps, g_frame_seq, g_tex_w, g_tex_h);
            g_painted = 1;
            ++swaps;
            --swaps;
            return;
        }
    }
    if (g_sw < 64 || g_sh < 64) return;
    static int demo = -1;
    if (demo < 0) demo = getenv("HUD_DEMO") ? 1 : 0;
    if (!demo) return;
    g_painted = 1;
    if (glBindFramebuffer) glBindFramebuffer(0x8D40, 0);
    glViewport(0, 0, g_sw, g_sh);
    glDisable(GL_SCISSOR_TEST);
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    band(600 * g_sh / 780, 120 * g_sh / 780, 1.0f, 0.0f, 1.0f);
    band(330 * g_sh / 780, 120 * g_sh / 780, 0.0f, 1.0f, 1.0f);
    int x = 60 + (int) ((swaps / 45) % 4) * 250;
    glEnable(GL_SCISSOR_TEST);
    glScissor(x, 60, 120, 120);
    glClearColor(1.0f, 1.0f, 1.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    glDisable(GL_SCISSOR_TEST);
    if (swaps == 0) {
        FILE *pidout = fopen("/tmp/ar_pid.txt", "w");
        if (pidout) { fprintf(pidout, "%d\n", getpid()); fclose(pidout); }
        pidout = fopen("/mnt/oem/tmp/ar_pid.txt", "w");
        if (pidout) { fprintf(pidout, "%d\n", getpid()); fclose(pidout); }
    }
    if (swaps % 30 == 0) dprintf(2, "HUD_INJECT_SWAP pid=%d n=%u marker_x=%d\n", getpid(), swaps, x);
}

EGLBoolean eglSwapBuffersWithDamageKHR(EGLDisplay display, EGLSurface surface,
                                       EGLint *rects, EGLint count) {
    if (!real_swap_khr) real_swap_khr = (void *) dlsym(RTLD_NEXT, "eglSwapBuffersWithDamageKHR");
    if (real_swap_khr) {
        ++entry_khr;
        if (g_ready) { surface_size(display, surface); if (surface_ok()) paint_timed(); }
        ++swaps;
        if (g_painted) return swap_full(display, surface, 1);
        return real_swap_khr(display, surface, rects, count);
    }
    return eglSwapBuffersWithDamageEXT(display, surface, rects, count);
}

void *eglGetProcAddress(const char *name) {
    if (!real_get_proc) real_get_proc = (void *) dlsym(RTLD_NEXT, "eglGetProcAddress");
    void *resolved = real_get_proc ? real_get_proc(name) : 0;
    if (!name) return resolved;
    if (!strcmp(name, "eglSwapBuffers")) return (void *) eglSwapBuffers;
    if (!strcmp(name, "eglSwapBuffersWithDamageEXT")) return (void *) eglSwapBuffersWithDamageEXT;
    if (!strcmp(name, "eglSwapBuffersWithDamageKHR")) return (void *) eglSwapBuffersWithDamageKHR;
    return resolved;
}

/* ---- pump: keep the panel refreshing when the stock AR stops swapping ---- */

static void capture_render(EGLDisplay display, EGLSurface surface) {
    if (g_captured) return;
    if (!real_get_ctx) real_get_ctx = (void *) dlsym(RTLD_NEXT, "eglGetCurrentContext");
    if (!real_make_current) real_make_current = (void *) dlsym(RTLD_NEXT, "eglMakeCurrent");
    g_pump_dpy = display;
    g_pump_surf = surface;
    g_pump_ctx = real_get_ctx ? real_get_ctx() : 0;
    g_render_tid = pthread_self();
    g_swap_tid = pthread_self();
    g_captured = 1;
    dprintf(2, "HUD_CAPTURE tid=%lu ctx=%p\n", (unsigned long) g_render_tid, g_pump_ctx);
}


static void *pump_main(void *arg) {
    (void) arg;
    int fails = 0;
    while (1) {
        int hz = g_pump_hz > 0 ? g_pump_hz : 10;
        usleep(1000000 / hz);
        if (!real_make_current || !real_swap || !g_pump_dpy || !g_pump_surf) continue;
        if (!real_make_current(g_pump_dpy, g_pump_surf, g_pump_surf, g_pump_ctx)) {
            if (++fails < 4) dprintf(2, "HUD_PUMP_MAKECURRENT_FAIL n=%d\n", fails);
            continue;
        }
        paint_body();
        real_swap(g_pump_dpy, g_pump_surf);
        real_make_current(g_pump_dpy, 0, 0, 0);
        if (++g_pump_count % 60 == 1)
            dprintf(2, "HUD_PUMP_TICK n=%u hz=%d\n", g_pump_count, hz);
    }
    return 0;
}

static void start_pump(void) {
    if (g_pump_started || !g_captured) return;
    const char *hz = getenv("HUD_PUMP_HZ");
    if (!hz) return;
    return;  /* 跨线程泵在真车 Mali 上不工作，已废弃 */
    int v = atoi(hz);
    if (v <= 0 || v > 60) return;
    if (!real_make_current) real_make_current = (void *) dlsym(RTLD_NEXT, "eglMakeCurrent");
    if (!real_get_ctx) real_get_ctx = (void *) dlsym(RTLD_NEXT, "eglGetCurrentContext");
    if (!real_make_current || !real_get_ctx) return;
    g_pump_hz = v;
    g_pump_started = 1;
    pthread_t t;
    if (pthread_create(&t, 0, pump_main, 0) == 0) {
        pthread_detach(t);
        dprintf(2, "HUD_PUMP on hz=%d ctx=%p\n", g_pump_hz, g_pump_ctx);
    } else {
        g_pump_started = 0;
        dprintf(2, "HUD_PUMP create_failed\n");
    }
}

EGLBoolean eglSwapBuffers(EGLDisplay display, EGLSurface surface) {
    if (!real_swap) real_swap = (void *) dlsym(RTLD_NEXT, "eglSwapBuffers");
    ++entry_swap;
    if (swaps % 60 == 1)
        dprintf(2, "HUD_ENTRY swap=%u damage=%u khr=%u\n", entry_swap, entry_damage, entry_khr);
    if (g_ready) { surface_size(display, surface); if (surface_ok()) { paint_timed(); force_clear(); } }
    capture_render(display, surface);
    start_pump();
    ++swaps;
    EGLBoolean result = real_swap ? real_swap(display, surface) : 0;
    if (g_pump > 0) {
        for (int i = 0; i < g_pump; ++i) {
            paint_timed();
            ++swaps;
            if (real_swap) real_swap(display, surface);
            if (++g_pump_frames >= g_pump_total) {
                g_pump = 0;
                dprintf(2, "HUD_PUMP_DONE frames=%ld\n", g_pump_frames);
                break;
            }
        }
    }
    return result;
}

EGLBoolean eglSwapBuffersWithDamageEXT(EGLDisplay display, EGLSurface surface,
                                       EGLint *rects, EGLint count) {
    if (!real_swap_damage)
        real_swap_damage = (void *) dlsym(RTLD_NEXT, "eglSwapBuffersWithDamageEXT");
    if (real_swap_damage) {
        ++entry_damage;
        if (g_ready) { surface_size(display, surface); if (surface_ok()) paint_timed(); }
        ++swaps;
        if (g_painted) return swap_full(display, surface, 0);
        return real_swap_damage(display, surface, rects, count);
    }
    return eglSwapBuffers(display, surface);
}
