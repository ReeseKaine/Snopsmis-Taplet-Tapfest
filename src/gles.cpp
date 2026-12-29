// gles.cpp -- the game's OpenGL ES 2 calls, forwarded to an SDL3 OpenGL ES 2 context.
// glMapBufferOES is emulated (a host copy uploaded with glBufferSubData on unmap), so the
// GL_OES_mapbuffer extension is not needed.
#include "host.h"
#include "gles.h"

#include <SDL3/SDL.h>
#include <algorithm>

#include <map>
#include <mutex>
#include <vector>

typedef unsigned int GLenum;
typedef unsigned int GLuint;
typedef int GLint;
typedef int GLsizei;
typedef unsigned char GLboolean;
typedef float GLfloat;
typedef unsigned int GLbitfield;
typedef int64_t GLsizeiptr;
typedef int64_t GLintptr;

#define GL_ARRAY_BUFFER_BINDING 0x8894
#define GL_ELEMENT_ARRAY_BUFFER_BINDING 0x8895
#define GL_ARRAY_BUFFER 0x8892

static SDL_Window *win;
static SDL_GLContext ctx;
int g_win_w = 1280, g_win_h = 720;

// ---- function pointers ------------------------------------------------------------------------
#define GLFN(ret, name, params) typedef ret (*PFN_##name) params; static PFN_##name p_##name;
GLFN(void, glActiveTexture, (GLenum))
GLFN(void, glAttachShader, (GLuint, GLuint))
GLFN(void, glBindAttribLocation, (GLuint, GLuint, const char *))
GLFN(void, glBindBuffer, (GLenum, GLuint))
GLFN(void, glBindTexture, (GLenum, GLuint))
GLFN(void, glBlendFunc, (GLenum, GLenum))
GLFN(void, glBufferData, (GLenum, GLsizeiptr, const void *, GLenum))
GLFN(void, glBufferSubData, (GLenum, GLintptr, GLsizeiptr, const void *))
GLFN(void, glClear, (GLbitfield))
GLFN(void, glClearColor, (GLfloat, GLfloat, GLfloat, GLfloat))
GLFN(void, glCompileShader, (GLuint))
GLFN(GLuint, glCreateProgram, ())
GLFN(GLuint, glCreateShader, (GLenum))
GLFN(void, glCullFace, (GLenum))
GLFN(void, glDeleteBuffers, (GLsizei, const GLuint *))
GLFN(void, glDeleteProgram, (GLuint))
GLFN(void, glDeleteShader, (GLuint))
GLFN(void, glDeleteTextures, (GLsizei, const GLuint *))
GLFN(void, glDisable, (GLenum))
GLFN(void, glDisableVertexAttribArray, (GLuint))
GLFN(void, glDrawArrays, (GLenum, GLint, GLsizei))
GLFN(void, glDrawElements, (GLenum, GLsizei, GLenum, const void *))
GLFN(void, glEnable, (GLenum))
GLFN(void, glEnableVertexAttribArray, (GLuint))
GLFN(void, glFrontFace, (GLenum))
GLFN(void, glGenBuffers, (GLsizei, GLuint *))
GLFN(void, glGenTextures, (GLsizei, GLuint *))
GLFN(void, glGetIntegerv, (GLenum, GLint *))
GLFN(void, glGetProgramiv, (GLuint, GLenum, GLint *))
GLFN(void, glGetShaderiv, (GLuint, GLenum, GLint *))
GLFN(void, glGetShaderInfoLog, (GLuint, GLsizei, GLsizei *, char *))
GLFN(void, glGetProgramInfoLog, (GLuint, GLsizei, GLsizei *, char *))
GLFN(GLint, glGetUniformLocation, (GLuint, const char *))
GLFN(void, glLineWidth, (GLfloat))
GLFN(void, glLinkProgram, (GLuint))
GLFN(void, glScissor, (GLint, GLint, GLsizei, GLsizei))
GLFN(void, glShaderSource, (GLuint, GLsizei, const char *const *, const GLint *))
GLFN(void, glTexImage2D, (GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const void *))
GLFN(void, glTexParameterf, (GLenum, GLenum, GLfloat))
GLFN(void, glTexParameteri, (GLenum, GLenum, GLint))
GLFN(void, glTexSubImage2D, (GLenum, GLint, GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, const void *))
GLFN(void, glUniform1f, (GLint, GLfloat))
GLFN(void, glUniform1fv, (GLint, GLsizei, const GLfloat *))
GLFN(void, glUniform1i, (GLint, GLint))
GLFN(void, glUniform2fv, (GLint, GLsizei, const GLfloat *))
GLFN(void, glUniform3fv, (GLint, GLsizei, const GLfloat *))
GLFN(void, glUniform4fv, (GLint, GLsizei, const GLfloat *))
GLFN(void, glUniformMatrix4fv, (GLint, GLsizei, GLboolean, const GLfloat *))
GLFN(void, glUseProgram, (GLuint))
GLFN(void, glValidateProgram, (GLuint))
GLFN(void, glVertexAttribPointer, (GLuint, GLint, GLenum, GLboolean, GLsizei, const void *))
GLFN(void, glViewport, (GLint, GLint, GLsizei, GLsizei))
GLFN(const unsigned char *, glGetString, (GLenum))
GLFN(void, glReadPixels, (GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void *))
GLFN(GLenum, glGetError, ())
GLFN(void, glPixelStorei, (GLenum, GLint))

static bool load_gl() {
    bool ok = true;
#define LOAD(name) p_##name = (PFN_##name)SDL_GL_GetProcAddress(#name); if (!p_##name) { glog("[gl] missing %s\n", #name); ok = false; }
    LOAD(glActiveTexture) LOAD(glAttachShader) LOAD(glBindAttribLocation) LOAD(glBindBuffer) LOAD(glBindTexture)
    LOAD(glBlendFunc) LOAD(glBufferData) LOAD(glBufferSubData) LOAD(glClear) LOAD(glClearColor) LOAD(glCompileShader)
    LOAD(glCreateProgram) LOAD(glCreateShader) LOAD(glCullFace) LOAD(glDeleteBuffers) LOAD(glDeleteProgram)
    LOAD(glDeleteShader) LOAD(glDeleteTextures) LOAD(glDisable) LOAD(glDisableVertexAttribArray) LOAD(glDrawArrays)
    LOAD(glDrawElements) LOAD(glEnable) LOAD(glEnableVertexAttribArray) LOAD(glFrontFace) LOAD(glGenBuffers)
    LOAD(glGenTextures) LOAD(glGetIntegerv) LOAD(glGetProgramiv) LOAD(glGetShaderiv) LOAD(glGetShaderInfoLog)
    LOAD(glGetProgramInfoLog) LOAD(glGetUniformLocation) LOAD(glLineWidth) LOAD(glLinkProgram) LOAD(glScissor)
    LOAD(glShaderSource) LOAD(glTexImage2D) LOAD(glTexParameterf) LOAD(glTexParameteri) LOAD(glTexSubImage2D)
    LOAD(glUniform1f) LOAD(glUniform1fv) LOAD(glUniform1i) LOAD(glUniform2fv) LOAD(glUniform3fv) LOAD(glUniform4fv)
    LOAD(glUniformMatrix4fv) LOAD(glUseProgram) LOAD(glValidateProgram) LOAD(glVertexAttribPointer) LOAD(glViewport)
    LOAD(glGetString) LOAD(glReadPixels) LOAD(glGetError) LOAD(glPixelStorei)
#undef LOAD
    return ok;
}

// ---- buffer mapping emulation -------------------------------------------------------------------
static std::map<GLuint, GLsizeiptr> buf_size;
static std::map<GLenum, std::vector<u8>> mapped;   // target -> host copy
static GLuint bound_buffer(GLenum target) {
    GLint b = 0;
    p_glGetIntegerv(target == GL_ARRAY_BUFFER ? GL_ARRAY_BUFFER_BINDING : GL_ELEMENT_ARRAY_BUFFER_BINDING, &b);
    return (GLuint)b;
}
static void w_glBufferData(GLenum t, GLsizeiptr n, const void *d, GLenum u) { buf_size[bound_buffer(t)] = n; p_glBufferData(t, n, d, u); }
static u64 w_glMapBufferOES(GLenum t, GLenum) {
    auto &v = mapped[t];
    v.assign((size_t)buf_size[bound_buffer(t)], 0);
    return gptr(v.data());
}
static GLboolean w_glUnmapBufferOES(GLenum t) {
    auto &v = mapped[t];
    if (!v.empty()) p_glBufferSubData(t, 0, (GLsizeiptr)v.size(), v.data());
    v.clear();
    return 1;
}

// ---- shader logging (helps when a shader fails on a PC driver) --------------------------------
static void w_glCompileShader(GLuint s) {
    p_glCompileShader(s);
    GLint ok = 0;
    p_glGetShaderiv(s, 0x8B81 /*COMPILE_STATUS*/, &ok);
    if (!ok) {
        char log[2048] = {0};
        p_glGetShaderInfoLog(s, sizeof log, nullptr, log);
        glog("[gl] shader %u failed to compile: %s\n", s, log);
    }
}
static void w_glLinkProgram(GLuint p) {
    p_glLinkProgram(p);
    GLint ok = 0;
    p_glGetProgramiv(p, 0x8B82 /*LINK_STATUS*/, &ok);
    if (!ok) {
        char log[2048] = {0};
        p_glGetProgramInfoLog(p, sizeof log, nullptr, log);
        glog("[gl] program %u failed to link: %s\n", p, log);
    }
}

static int gl_debug = -1;
static bool gl_dbg() { if (gl_debug < 0) gl_debug = getenv("TSTO_GL_DEBUG") ? 1 : 0; return gl_debug; }
// ---- typed wrappers (the template wrapper needs real functions) --------------------------------
#define W0(ret, name) static ret w_##name() { return p_##name(); }
#define W1(ret, name, A) static ret w_##name(A a) { return p_##name(a); }
#define W2(ret, name, A, B) static ret w_##name(A a, B b) { return p_##name(a, b); }
#define W3(ret, name, A, B, C) static ret w_##name(A a, B b, C c) { return p_##name(a, b, c); }
#define W4(ret, name, A, B, C, D) static ret w_##name(A a, B b, C c, D d) { return p_##name(a, b, c, d); }
W1(void, glActiveTexture, GLenum) W2(void, glAttachShader, GLuint, GLuint) W3(void, glBindAttribLocation, GLuint, GLuint, const char *)
W2(void, glBindBuffer, GLenum, GLuint) W2(void, glBindTexture, GLenum, GLuint) W2(void, glBlendFunc, GLenum, GLenum)
static void w_glClear(GLbitfield m) {
    static int n = 0;
    if (gl_dbg() && n++ < 40) glog("[gl] clear %x\n", m);
    p_glClear(m);
}
void gl_debug_mark(const char *what) {
    if (!gl_dbg()) return;
    static int n = 0;
    if (n++ > 40) return;
    u8 px[4] = {0};
    p_glReadPixels(640, 360, 1, 1, 0x1908, 0x1401, px);
    glog("[gl] %s center=%d,%d,%d,%d\n", what, px[0], px[1], px[2], px[3]);
}
static void w_glClearColor(GLfloat r, GLfloat g, GLfloat b, GLfloat a) {
    static int n = 0;
    if (gl_dbg() && n++ < 40) glog("[gl] clear color %.3f %.3f %.3f %.3f\n", r, g, b, a);
    p_glClearColor(r, g, b, a);
}
W0(GLuint, glCreateProgram) W1(GLuint, glCreateShader, GLenum) W1(void, glCullFace, GLenum)
W2(void, glDeleteBuffers, GLsizei, const GLuint *) W1(void, glDeleteProgram, GLuint) W1(void, glDeleteShader, GLuint)
W2(void, glDeleteTextures, GLsizei, const GLuint *) W1(void, glDisable, GLenum) W1(void, glDisableVertexAttribArray, GLuint)
W3(void, glDrawArrays, GLenum, GLint, GLsizei)
static void w_glDrawElements(GLenum m, GLsizei n, GLenum t, const void *ix) {
    p_glDrawElements(m, n, t, ix);
    static int cnt = 0;
    if (gl_dbg() && cnt++ < 30) {
        GLint prog = 0, tex = 0, vp[4], sc = 0;
        p_glGetIntegerv(0x8B8D /*CURRENT_PROGRAM*/, &prog);
        p_glGetIntegerv(0x8069 /*TEXTURE_BINDING_2D*/, &tex);
        p_glGetIntegerv(0x0BA2 /*VIEWPORT*/, vp);
        p_glGetIntegerv(0x0C11 /*SCISSOR_TEST*/, &sc);
        u8 px[4] = {0};
        p_glReadPixels(640, 360, 1, 1, 0x1908, 0x1401, px);
        const u16 *i16 = (const u16 *)ix;
        glog("[gl] draw #%d err=%x prog=%d tex=%d vp=%d,%d,%d,%d scissor=%d idx=%u,%u,%u center=%d,%d,%d,%d\n", cnt, p_glGetError(), prog, tex,
             vp[0], vp[1], vp[2], vp[3], sc, i16 ? i16[0] : 0, i16 ? i16[1] : 0, i16 ? i16[2] : 0, px[0], px[1], px[2], px[3]);
    }
}
W1(void, glEnable, GLenum) W1(void, glEnableVertexAttribArray, GLuint) W1(void, glFrontFace, GLenum)
W2(void, glGenBuffers, GLsizei, GLuint *) W2(void, glGenTextures, GLsizei, GLuint *) W2(void, glGetIntegerv, GLenum, GLint *)
W3(void, glGetProgramiv, GLuint, GLenum, GLint *) W3(void, glGetShaderiv, GLuint, GLenum, GLint *)
W2(GLint, glGetUniformLocation, GLuint, const char *) W1(void, glLineWidth, GLfloat)
W4(void, glScissor, GLint, GLint, GLsizei, GLsizei) W4(void, glShaderSource, GLuint, GLsizei, const char *const *, const GLint *)
W3(void, glTexParameterf, GLenum, GLenum, GLfloat)
W2(void, glUniform1f, GLint, GLfloat) W3(void, glUniform1fv, GLint, GLsizei, const GLfloat *) W2(void, glUniform1i, GLint, GLint)
W3(void, glUniform2fv, GLint, GLsizei, const GLfloat *) W3(void, glUniform3fv, GLint, GLsizei, const GLfloat *)
W3(void, glUniform4fv, GLint, GLsizei, const GLfloat *) W4(void, glUniformMatrix4fv, GLint, GLsizei, GLboolean, const GLfloat *)
W1(void, glUseProgram, GLuint) W1(void, glValidateProgram, GLuint) W4(void, glViewport, GLint, GLint, GLsizei, GLsizei)
static void w_glTexImage2D(GLenum t, GLint l, GLint i, GLsizei w, GLsizei h, GLint b, GLenum f, GLenum ty, const void *p) { p_glTexImage2D(t, l, i, w, h, b, f, ty, p); }
static void w_glTexSubImage2D(GLenum t, GLint l, GLint x, GLint y, GLsizei w, GLsizei h, GLenum f, GLenum ty, const void *p) { p_glTexSubImage2D(t, l, x, y, w, h, f, ty, p); }
static void w_glVertexAttribPointer(GLuint i, GLint s, GLenum t, GLboolean n, GLsizei st, const void *p) { p_glVertexAttribPointer(i, s, t, n, st, p); }

void register_gles() {
#define R(name) elf_add_host_func(#name, HOSTW(&w_##name))
    R(glActiveTexture); R(glAttachShader); R(glBindAttribLocation); R(glBindBuffer); R(glBindTexture); R(glBlendFunc);
    R(glBufferData); R(glClear); R(glClearColor); R(glCompileShader); R(glCreateProgram); R(glCreateShader);
    R(glCullFace); R(glDeleteBuffers); R(glDeleteProgram); R(glDeleteShader); R(glDeleteTextures); R(glDisable);
    R(glDisableVertexAttribArray); R(glDrawArrays); R(glDrawElements); R(glEnable); R(glEnableVertexAttribArray);
    R(glFrontFace); R(glGenBuffers); R(glGenTextures); R(glGetIntegerv); R(glGetProgramiv); R(glGetShaderiv);
    R(glGetUniformLocation); R(glLineWidth); R(glLinkProgram); R(glMapBufferOES); R(glUnmapBufferOES); R(glScissor);
    R(glShaderSource); R(glTexImage2D); R(glTexParameterf); R(glTexSubImage2D); R(glUniform1f); R(glUniform1fv);
    R(glUniform1i); R(glUniform2fv); R(glUniform3fv); R(glUniform4fv); R(glUniformMatrix4fv); R(glUseProgram);
    R(glValidateProgram); R(glVertexAttribPointer); R(glViewport);
#undef R
}

// ---- window -----------------------------------------------------------------------------------
// The game always draws into an off-screen framebuffer of the chosen resolution (g_win_w x
// g_win_h); gl_swap() scales that picture into the window, with black bars when the shapes
// differ. So the window can be resized or go fullscreen without the game noticing, and the mouse
// is mapped back through the same rectangle (gl_window_to_game). The game never binds
// framebuffers itself, so binding ours once is enough; screenshots read it back.
// Hidden test windows draw only off-screen (WSLg leaves a hidden window's buffer empty anyway).
typedef void (*BindFbFn)(GLenum, GLuint);
typedef void (*BlitFn)(GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLbitfield, GLenum);
typedef GLboolean (*IsEnabledFn)(GLenum);
typedef void (*GetFloatvFn)(GLenum, GLfloat *);
static BindFbFn p_bindFb;
static BlitFn p_blit;
static IsEnabledFn p_isEnabled;
static GetFloatvFn p_getFloatv;
static GLuint g_fb, g_rb[2];
static bool g_hidden, g_fullscreen;

static GLuint offscreen_target(int w, int h) {
    typedef void (*GenFn)(GLsizei, GLuint *);
    typedef void (*StorageFn)(GLenum, GLenum, GLsizei, GLsizei);
    typedef void (*AttachFn)(GLenum, GLenum, GLenum, GLuint);
    typedef GLenum (*StatusFn)(GLenum);
    auto genF = (GenFn)SDL_GL_GetProcAddress("glGenFramebuffers");
    auto genR = (GenFn)SDL_GL_GetProcAddress("glGenRenderbuffers");
    auto bindR = (BindFbFn)SDL_GL_GetProcAddress("glBindRenderbuffer");
    auto storage = (StorageFn)SDL_GL_GetProcAddress("glRenderbufferStorage");
    auto attach = (AttachFn)SDL_GL_GetProcAddress("glFramebufferRenderbuffer");
    auto status = (StatusFn)SDL_GL_GetProcAddress("glCheckFramebufferStatus");
    if (!genF || !p_bindFb || !genR || !bindR || !storage || !attach || !status) return 0;
    GLuint fb, *rb = g_rb;
    genF(1, &fb);
    p_bindFb(0x8D40 /*FRAMEBUFFER*/, fb);
    genR(2, rb);
    bindR(0x8D41 /*RENDERBUFFER*/, rb[0]);
    storage(0x8D41, 0x8058 /*RGBA8_OES*/, w, h);
    attach(0x8D40, 0x8CE0 /*COLOR_ATTACHMENT0*/, 0x8D41, rb[0]);
    bindR(0x8D41, rb[1]);
    storage(0x8D41, 0x88F0 /*DEPTH24_STENCIL8_OES*/, w, h);
    attach(0x8D40, 0x8D00 /*DEPTH_ATTACHMENT*/, 0x8D41, rb[1]);
    attach(0x8D40, 0x8D20 /*STENCIL_ATTACHMENT*/, 0x8D41, rb[1]);
    GLenum st = status(0x8D40);
    glog("[gl] off-screen target %dx%d: %s\n", w, h, st == 0x8CD5 ? "ok" : "incomplete");
    if (st != 0x8CD5) { p_bindFb(0x8D40, 0); return 0; }
    return fb;
}

// where the game's picture goes in the window, in window pixels (GL: origin bottom left)
struct Rect { int x, y, w, h; };
static Rect picture_rect() {
    int dw = 0, dh = 0;
    SDL_GetWindowSizeInPixels(win, &dw, &dh);
    if (dw <= 0 || dh <= 0) return {0, 0, g_win_w, g_win_h};
    double s = std::min((double)dw / g_win_w, (double)dh / g_win_h);
    int w = (int)(g_win_w * s + 0.5), h = (int)(g_win_h * s + 0.5);
    return {(dw - w) / 2, (dh - h) / 2, w, h};
}

bool gl_desktop_size(int &w, int &h) {
    if (!SDL_InitSubSystem(SDL_INIT_VIDEO)) return false;
    const SDL_DisplayMode *m = SDL_GetDesktopDisplayMode(SDL_GetPrimaryDisplay());
    if (!m) return false;
    float d = m->pixel_density > 0 ? m->pixel_density : 1.0f;
    w = (int)(m->w * d + 0.5f);
    h = (int)(m->h * d + 0.5f);
    return w > 0 && h > 0;
}

// TSTO_PRESENT_TEST=1: hidden test runs also scale the picture into the (unseen) window, to
// check that path for GL errors; the window is then 1600x1000 and --tap gives window positions
static bool present_test() { static bool on = getenv("TSTO_PRESENT_TEST") != nullptr; return on; }
bool gl_window_open(int w, int h, bool fullscreen, bool hidden, int win_w, int win_h) {
    if (hidden) SDL_SetHint(SDL_HINT_AUDIO_DRIVER, "dummy");   // test runs stay silent
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS)) { glog("[gl] SDL_Init: %s\n", SDL_GetError()); return false; }
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 2);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);
    SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 24);
    SDL_GL_SetAttribute(SDL_GL_STENCIL_SIZE, 8);
    SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
    g_hidden = hidden;
    g_fullscreen = fullscreen && !hidden;
    SDL_WindowFlags fl = SDL_WINDOW_OPENGL | SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY;
    if (hidden) fl |= SDL_WINDOW_HIDDEN;
    // a window: the picture's size, made smaller if it does not fit on the screen (the
    // picture is scaled into it). Window sizes are in screen units, which can differ from
    // pixels with Windows display scaling.
    int ww = win_w > 0 ? win_w : w, wh = win_h > 0 ? win_h : h;   // the window: the size asked for
    SDL_DisplayID disp = SDL_GetPrimaryDisplay();
    SDL_Rect ub;
    float cs = SDL_GetDisplayContentScale(disp);
    if (cs > 0) { ww = (int)(ww / cs); wh = (int)(wh / cs); }
    if (!hidden && SDL_GetDisplayUsableBounds(disp, &ub)) {
        double f = std::min(1.0, std::min(ub.w * 0.95 / ww, ub.h * 0.90 / wh));
        ww = (int)(ww * f); wh = (int)(wh * f);
    }
    if (hidden) { ww = w; wh = h; }
    if (hidden && present_test()) { ww = 1600; wh = 1000; }
    win = SDL_CreateWindow("Snopsmis-Taplet-Tapfest", ww, wh, fl);
    if (!win) { glog("[gl] window: %s\n", SDL_GetError()); return false; }
    ctx = SDL_GL_CreateContext(win);
    if (!ctx) { glog("[gl] OpenGL ES 2 context: %s\n", SDL_GetError()); return false; }
    SDL_GL_MakeCurrent(win, ctx);
    SDL_GL_SetSwapInterval(1);
    if (!load_gl()) return false;
    glog("[gl] %s / %s / %s\n", p_glGetString(0x1F00), p_glGetString(0x1F01), p_glGetString(0x1F02));
    p_bindFb = (BindFbFn)SDL_GL_GetProcAddress("glBindFramebuffer");
    p_blit = (BlitFn)SDL_GL_GetProcAddress("glBlitFramebuffer");
    p_isEnabled = (IsEnabledFn)SDL_GL_GetProcAddress("glIsEnabled");
    p_getFloatv = (GetFloatvFn)SDL_GL_GetProcAddress("glGetFloatv");
    g_win_w = w;
    g_win_h = h;
    if (hidden || (p_blit && p_isEnabled && p_getFloatv)) g_fb = offscreen_target(w, h);
    if (!g_fb && !hidden) {   // no off-screen picture (no GL ES 3 blit): the game draws into the window itself
        glog("[gl] drawing straight into the window (the picture is not scaled)\n");
        SDL_SetWindowSize(win, w, h);
    }
    if (g_fullscreen) SDL_SetWindowFullscreen(win, true);   // no mode set: borderless, desktop size
    glog("[gl] picture %dx%d, %s\n", w, h, g_fullscreen ? "borderless fullscreen" : "window");
    return true;
}
// a new picture size while the game runs: a new off-screen target (the old one is deleted)
bool gl_set_picture_size(int w, int h) {
    if (!g_fb) return false;
    typedef void (*DelFn)(GLsizei, const GLuint *);
    auto delF = (DelFn)SDL_GL_GetProcAddress("glDeleteFramebuffers");
    auto delR = (DelFn)SDL_GL_GetProcAddress("glDeleteRenderbuffers");
    GLuint old = g_fb, oldr[2] = {g_rb[0], g_rb[1]};
    GLuint fb = offscreen_target(w, h);
    if (!fb) { p_bindFb(0x8D40, old); return false; }
    if (delF) delF(1, &old);
    if (delR) delR(2, oldr);
    g_fb = fb;
    g_win_w = w;
    g_win_h = h;
    return true;
}
bool gl_is_fullscreen() { return g_fullscreen; }
float gl_picture_scale() { Rect r = picture_rect(); return r.w > 0 ? (float)g_win_w / r.w : 1.0f; }
void gl_window_pixels(int &w, int &h) { w = h = 0; if (win) SDL_GetWindowSizeInPixels(win, &w, &h); }

void gl_toggle_fullscreen() {
    if (g_hidden || !g_fb) return;
    g_fullscreen = !g_fullscreen;
    SDL_SetWindowFullscreen(win, g_fullscreen);
}
bool gl_window_to_game(float x, float y, int &gx, int &gy) {
    if ((g_hidden && !present_test()) || !g_fb) { gx = (int)x; gy = (int)y; return true; }
    int lw = 0, lh = 0, dw = 0, dh = 0;
    SDL_GetWindowSize(win, &lw, &lh);
    SDL_GetWindowSizeInPixels(win, &dw, &dh);
    if (lw <= 0 || lh <= 0) return false;
    double px = x * dw / lw, py = y * dh / lh;   // screen units -> window pixels (top left origin)
    Rect r = picture_rect();
    double fx = (px - r.x) * g_win_w / r.w, fy = (py - r.y) * g_win_h / r.h;
    gx = (int)std::clamp(fx, 0.0, (double)g_win_w - 1);
    gy = (int)std::clamp(fy, 0.0, (double)g_win_h - 1);
    return fx >= 0 && fy >= 0 && fx < g_win_w && fy < g_win_h;   // false: on a black bar
}
void gl_swap() {
    if (g_fb && (!g_hidden || present_test())) {
        Rect r = picture_rect();
        int dw = 0, dh = 0;
        SDL_GetWindowSizeInPixels(win, &dw, &dh);
        bool scissor = p_isEnabled(0x0C11 /*SCISSOR_TEST*/);
        if (scissor) p_glDisable(0x0C11);
        p_bindFb(0x8CA8 /*READ_FRAMEBUFFER*/, g_fb);
        p_bindFb(0x8CA9 /*DRAW_FRAMEBUFFER*/, 0);
        if (r.w != dw || r.h != dh) {   // black bars
            GLfloat cc[4];
            p_getFloatv(0x0C22 /*COLOR_CLEAR_VALUE*/, cc);
            p_glClearColor(0, 0, 0, 1);
            p_glClear(0x4000);
            p_glClearColor(cc[0], cc[1], cc[2], cc[3]);
        }
        bool same = r.w == g_win_w && r.h == g_win_h;
        while (p_glGetError()) {}
        p_blit(0, 0, g_win_w, g_win_h, r.x, r.y, r.x + r.w, r.y + r.h, 0x4000 /*COLOR_BUFFER_BIT*/, same ? 0x2600 : 0x2601 /*NEAREST : LINEAR*/);
        GLenum err = p_glGetError();
        static int frames_ok = 0;
        if (err && !g_hidden) {
            // scaling does not work on this driver: let the game draw straight into the window
            glog("[gl] scaling the picture failed (GL error %x); drawing straight into the window\n", err);
            g_fb = 0;
            if (g_fullscreen) { g_fullscreen = false; SDL_SetWindowFullscreen(win, false); }
            SDL_SetWindowSize(win, g_win_w, g_win_h);
            if (scissor) p_glEnable(0x0C11);
            SDL_GL_SwapWindow(win);
            return;
        }
        if (err) glog("[gl] present test: GL error %x\n", err);
        else if (++frames_ok == 1 || frames_ok == 300) glog("[gl] picture scaled into %dx%d at %d,%d size %dx%d: ok (frame %d)\n", dw, dh, r.x, r.y, r.w, r.h, frames_ok);
        if (!g_hidden) SDL_GL_SwapWindow(win);
        p_bindFb(0x8D40, g_fb);
        if (scissor) p_glEnable(0x0C11);
        if (g_hidden) SDL_GL_SwapWindow(win);
        return;
    }
    SDL_GL_SwapWindow(win);
}
void gl_clear_black() { p_glClearColor(0, 0, 0, 1); p_glClear(0x4000); }

// A video frame over the game's picture (black around it, scaled to fit, centred), drawn into
// the picture before gl_swap. The frame (RGBA, top row first) goes into a texture attached to
// a framebuffer of its own, then glBlitFramebuffer scales it; the game's GL state is restored.
// rgba == nullptr: black only (before the first frame).
bool gl_draw_video(const u8 *rgba, int w, int h) {
    typedef void (*GenFn)(GLsizei, GLuint *);
    typedef void (*FbTexFn)(GLenum, GLenum, GLenum, GLuint, GLint);
    static GenFn genF;
    static FbTexFn fbTex;
    static GLuint tex, vfb;
    static int tw, th;
    if (!p_bindFb || !p_blit || !p_isEnabled || !p_getFloatv) return false;
    if (!genF) {
        genF = (GenFn)SDL_GL_GetProcAddress("glGenFramebuffers");
        fbTex = (FbTexFn)SDL_GL_GetProcAddress("glFramebufferTexture2D");
        if (!genF || !fbTex) return false;
    }
    GLint old_tex = 0, old_active = 0, old_unpack = 4;
    p_glGetIntegerv(0x84E0 /*ACTIVE_TEXTURE*/, &old_active);
    p_glActiveTexture(0x84C0 /*TEXTURE0*/);
    p_glGetIntegerv(0x8069 /*TEXTURE_BINDING_2D*/, &old_tex);
    p_glGetIntegerv(0x0CF5 /*UNPACK_ALIGNMENT*/, &old_unpack);
    bool scissor = p_isEnabled(0x0C11);
    if (scissor) p_glDisable(0x0C11);
    GLfloat cc[4];
    p_getFloatv(0x0C22, cc);

    p_bindFb(0x8CA9 /*DRAW*/, g_fb);
    p_glClearColor(0, 0, 0, 1);
    p_glClear(0x4000);
    if (rgba && w > 0 && h > 0) {
        if (!tex) {
            p_glGenTextures(1, &tex);
            genF(1, &vfb);
        }
        p_glBindTexture(0x0DE1, tex);
        p_glPixelStorei(0x0CF5, 1);
        if (w != tw || h != th) {
            p_glTexParameteri(0x0DE1, 0x2801 /*MIN_FILTER*/, 0x2601 /*LINEAR*/);
            p_glTexParameteri(0x0DE1, 0x2800 /*MAG_FILTER*/, 0x2601);
            p_glTexImage2D(0x0DE1, 0, 0x1908 /*RGBA*/, w, h, 0, 0x1908, 0x1401, rgba);
            tw = w; th = h;
        } else {
            p_glTexSubImage2D(0x0DE1, 0, 0, 0, w, h, 0x1908, 0x1401, rgba);
        }
        p_bindFb(0x8CA8 /*READ*/, vfb);
        fbTex(0x8CA8, 0x8CE0 /*COLOR_ATTACHMENT0*/, 0x0DE1, tex, 0);
        double f = std::min((double)g_win_w / w, (double)g_win_h / h);
        int dw = (int)(w * f), dh = (int)(h * f), dx = (g_win_w - dw) / 2, dy = (g_win_h - dh) / 2;
        // rows arrive top first, GL's are bottom first: flip while scaling
        p_blit(0, 0, w, h, dx, dy + dh, dx + dw, dy, 0x4000, 0x2601);
    }
    p_bindFb(0x8D40, g_fb);
    p_glClearColor(cc[0], cc[1], cc[2], cc[3]);
    p_glPixelStorei(0x0CF5, old_unpack);
    p_glBindTexture(0x0DE1, (GLuint)old_tex);
    p_glActiveTexture((GLenum)old_active);
    if (scissor) p_glEnable(0x0C11);
    return p_glGetError() == 0;
}
SDL_Window *gl_sdl_window() { return win; }
bool gl_read_rgb(int w, int h, std::vector<u8> &out) {
    out.assign((size_t)w * h * 4, 0);
    p_glPixelStorei(0x0D05 /*PACK_ALIGNMENT*/, 1);
    p_glReadPixels(0, 0, w, h, 0x1908 /*RGBA*/, 0x1401, out.data());
    return true;
}
