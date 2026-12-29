// overlay.cpp -- the port's own drawing on top of the game's picture (the PC options panel).
//
// Draws rectangles and text (DejaVu Sans from fonts/ beside the program, stb_truetype) with its
// own small GL ES 2 program into the game's off-screen picture, after the game's frame and before
// it is shown. Every piece of GL state it changes is read first and put back afterwards, so the
// game's next frame starts exactly as the game left it.
#include "overlay.h"
#include "host.h"

#include <SDL3/SDL.h>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#define STB_TRUETYPE_IMPLEMENTATION
#define STBTT_STATIC
#include "../third_party/stb/stb_truetype.h"

typedef unsigned int GLenum;
typedef unsigned int GLuint;
typedef int GLint;
typedef int GLsizei;
typedef float GLfloat;
typedef unsigned char GLboolean;
#define GLAPI_FN(ret, name, args) typedef ret (*name##_t) args; static name##_t name;
GLAPI_FN(void, oGetIntegerv, (GLenum, GLint *))
GLAPI_FN(GLboolean, oIsEnabled, (GLenum))
GLAPI_FN(void, oEnable, (GLenum))
GLAPI_FN(void, oDisable, (GLenum))
GLAPI_FN(void, oUseProgram, (GLuint))
GLAPI_FN(void, oActiveTexture, (GLenum))
GLAPI_FN(void, oBindTexture, (GLenum, GLuint))
GLAPI_FN(void, oBindBuffer, (GLenum, GLuint))
GLAPI_FN(void, oViewport, (GLint, GLint, GLsizei, GLsizei))
GLAPI_FN(void, oBlendFuncSeparate, (GLenum, GLenum, GLenum, GLenum))
GLAPI_FN(void, oBlendEquationSeparate, (GLenum, GLenum))
GLAPI_FN(void, oColorMask, (GLboolean, GLboolean, GLboolean, GLboolean))
GLAPI_FN(void, oGetBooleanv, (GLenum, GLboolean *))
GLAPI_FN(void, oDepthMask, (GLboolean))
GLAPI_FN(void, oGetVertexAttribiv, (GLuint, GLenum, GLint *))
GLAPI_FN(void, oGetVertexAttribPointerv, (GLuint, GLenum, void **))
GLAPI_FN(void, oVertexAttribPointer, (GLuint, GLint, GLenum, GLboolean, GLsizei, const void *))
GLAPI_FN(void, oEnableVertexAttribArray, (GLuint))
GLAPI_FN(void, oDisableVertexAttribArray, (GLuint))
GLAPI_FN(void, oDrawArrays, (GLenum, GLint, GLsizei))
GLAPI_FN(GLuint, oCreateShader, (GLenum))
GLAPI_FN(void, oShaderSource, (GLuint, GLsizei, const char *const *, const GLint *))
GLAPI_FN(void, oCompileShader, (GLuint))
GLAPI_FN(void, oGetShaderiv, (GLuint, GLenum, GLint *))
GLAPI_FN(GLuint, oCreateProgram, ())
GLAPI_FN(void, oAttachShader, (GLuint, GLuint))
GLAPI_FN(void, oBindAttribLocation, (GLuint, GLuint, const char *))
GLAPI_FN(void, oLinkProgram, (GLuint))
GLAPI_FN(void, oGetProgramiv, (GLuint, GLenum, GLint *))
GLAPI_FN(GLint, oGetUniformLocation, (GLuint, const char *))
GLAPI_FN(void, oUniform2f, (GLint, GLfloat, GLfloat))
GLAPI_FN(void, oUniform1f, (GLint, GLfloat))
GLAPI_FN(void, oGenTextures, (GLsizei, GLuint *))
GLAPI_FN(void, oTexImage2D, (GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const void *))
GLAPI_FN(void, oTexParameteri, (GLenum, GLenum, GLint))
GLAPI_FN(void, oPixelStorei, (GLenum, GLint))
GLAPI_FN(void, oGetFloatv, (GLenum, GLfloat *))

enum { ATLAS = 1024, FIRST = 32, COUNT = 224 };
static const float FONT_PX = 40.0f;
static bool g_ready = false, g_failed = false;
static GLuint g_prog, g_tex;
static GLint u_screen, u_usetex;
static stbtt_packedchar g_glyph[2][COUNT];
static float g_ascent[2];

// the frame's state
static std::vector<float> g_v;   // x, y, u, v, r, g, b, a per vertex; drawn in batches
static float g_cur_tex = -1;
static int g_pw, g_ph;

static bool load_fns() {
#define L(name, gl) name = (name##_t)SDL_GL_GetProcAddress(gl); if (!name) { glog("[overlay] no %s\n", gl); return false; }
    L(oGetIntegerv, "glGetIntegerv") L(oIsEnabled, "glIsEnabled") L(oEnable, "glEnable") L(oDisable, "glDisable")
    L(oUseProgram, "glUseProgram") L(oActiveTexture, "glActiveTexture") L(oBindTexture, "glBindTexture")
    L(oBindBuffer, "glBindBuffer") L(oViewport, "glViewport") L(oBlendFuncSeparate, "glBlendFuncSeparate")
    L(oBlendEquationSeparate, "glBlendEquationSeparate") L(oColorMask, "glColorMask") L(oGetBooleanv, "glGetBooleanv")
    L(oDepthMask, "glDepthMask") L(oGetVertexAttribiv, "glGetVertexAttribiv") L(oGetVertexAttribPointerv, "glGetVertexAttribPointerv")
    L(oVertexAttribPointer, "glVertexAttribPointer") L(oEnableVertexAttribArray, "glEnableVertexAttribArray")
    L(oDisableVertexAttribArray, "glDisableVertexAttribArray") L(oDrawArrays, "glDrawArrays") L(oCreateShader, "glCreateShader")
    L(oShaderSource, "glShaderSource") L(oCompileShader, "glCompileShader") L(oGetShaderiv, "glGetShaderiv")
    L(oCreateProgram, "glCreateProgram") L(oAttachShader, "glAttachShader") L(oBindAttribLocation, "glBindAttribLocation")
    L(oLinkProgram, "glLinkProgram") L(oGetProgramiv, "glGetProgramiv") L(oGetUniformLocation, "glGetUniformLocation")
    L(oUniform2f, "glUniform2f") L(oUniform1f, "glUniform1f") L(oGenTextures, "glGenTextures") L(oTexImage2D, "glTexImage2D")
    L(oTexParameteri, "glTexParameteri") L(oPixelStorei, "glPixelStorei") L(oGetFloatv, "glGetFloatv")
#undef L
    return true;
}

static GLuint shader(GLenum type, const char *src) {
    GLuint s = oCreateShader(type);
    oShaderSource(s, 1, &src, nullptr);
    oCompileShader(s);
    GLint ok = 0;
    oGetShaderiv(s, 0x8B81 /*COMPILE_STATUS*/, &ok);
    return ok ? s : 0;
}

static bool read_file(const std::string &p, std::vector<unsigned char> &out) {
    std::ifstream f(p, std::ios::binary);
    if (!f) return false;
    out.assign(std::istreambuf_iterator<char>(f), {});
    return !out.empty();
}

// first use: the program and the font atlas (needs the game's GL context current; it is)
static bool init() {
    if (g_ready || g_failed) return g_ready;
    g_failed = true;
    if (!load_fns()) return false;
    const char *base = SDL_GetBasePath();
    std::string dir = std::string(base ? base : "") + "fonts/";
    std::vector<unsigned char> reg, bold;
    if (!read_file(dir + "DejaVuSans.ttf", reg) || !read_file(dir + "DejaVuSans-Bold.ttf", bold)) {
        glog("[overlay] fonts not found in %s\n", dir.c_str());
        return false;
    }
    std::vector<unsigned char> pix(ATLAS * ATLAS);
    stbtt_pack_context pc;
    if (!stbtt_PackBegin(&pc, pix.data(), ATLAS, ATLAS, 0, 1, nullptr)) return false;
    for (int f = 0; f < 2; f++) {
        const unsigned char *d = f ? bold.data() : reg.data();
        if (!stbtt_PackFontRange(&pc, d, 0, FONT_PX, FIRST, COUNT, g_glyph[f])) { glog("[overlay] font packing failed\n"); return false; }
        stbtt_fontinfo fi;
        stbtt_InitFont(&fi, d, 0);
        int asc, desc, gap;
        stbtt_GetFontVMetrics(&fi, &asc, &desc, &gap);
        g_ascent[f] = asc * stbtt_ScaleForPixelHeight(&fi, FONT_PX);
    }
    stbtt_PackEnd(&pc);

    const char *vs =
        "attribute vec2 a_pos; attribute vec2 a_uv; attribute vec4 a_col;\n"
        "uniform vec2 u_screen; varying vec2 v_uv; varying vec4 v_col;\n"
        "void main() { v_uv = a_uv; v_col = a_col;\n"
        "  gl_Position = vec4(a_pos.x / u_screen.x * 2.0 - 1.0, 1.0 - a_pos.y / u_screen.y * 2.0, 0.0, 1.0); }\n";
    const char *fs =
        "precision mediump float; uniform sampler2D u_tex; uniform float u_usetex;\n"
        "varying vec2 v_uv; varying vec4 v_col;\n"
        "void main() { float a = u_usetex > 0.5 ? texture2D(u_tex, v_uv).a : 1.0; gl_FragColor = vec4(v_col.rgb, v_col.a * a); }\n";
    GLuint v = shader(0x8B31 /*VERTEX*/, vs), f = shader(0x8B30 /*FRAGMENT*/, fs);
    if (!v || !f) { glog("[overlay] shader compile failed\n"); return false; }
    g_prog = oCreateProgram();
    oAttachShader(g_prog, v);
    oAttachShader(g_prog, f);
    oBindAttribLocation(g_prog, 0, "a_pos");
    oBindAttribLocation(g_prog, 1, "a_uv");
    oBindAttribLocation(g_prog, 2, "a_col");
    oLinkProgram(g_prog);
    GLint ok = 0;
    oGetProgramiv(g_prog, 0x8B82 /*LINK_STATUS*/, &ok);
    if (!ok) { glog("[overlay] program link failed\n"); return false; }
    u_screen = oGetUniformLocation(g_prog, "u_screen");
    u_usetex = oGetUniformLocation(g_prog, "u_usetex");

    GLint old_tex = 0, old_active = 0, old_align = 4;
    oGetIntegerv(0x84E0 /*ACTIVE_TEXTURE*/, &old_active);
    oActiveTexture(0x84C0 /*TEXTURE0*/);
    oGetIntegerv(0x8069 /*TEXTURE_BINDING_2D*/, &old_tex);
    oGetIntegerv(0x0CF5 /*UNPACK_ALIGNMENT*/, &old_align);
    oGenTextures(1, &g_tex);
    oBindTexture(0x0DE1, g_tex);
    oPixelStorei(0x0CF5, 1);
    oTexImage2D(0x0DE1, 0, 0x1906 /*ALPHA*/, ATLAS, ATLAS, 0, 0x1906, 0x1401, pix.data());
    oTexParameteri(0x0DE1, 0x2801 /*MIN_FILTER*/, 0x2601 /*LINEAR*/);
    oTexParameteri(0x0DE1, 0x2800 /*MAG_FILTER*/, 0x2601);
    oTexParameteri(0x0DE1, 0x2802 /*WRAP_S*/, 0x812F /*CLAMP_TO_EDGE*/);
    oTexParameteri(0x0DE1, 0x2803 /*WRAP_T*/, 0x812F);
    oPixelStorei(0x0CF5, old_align);
    oBindTexture(0x0DE1, (GLuint)old_tex);
    oActiveTexture((GLenum)old_active);
    g_ready = true;
    g_failed = false;
    glog("[overlay] ready\n");
    return true;
}

// ---- the saved GL state -------------------------------------------------------------------------
struct Attrib { GLint enabled, size, stride, type, norm, buffer; void *ptr; };
struct Saved {
    GLint program, active, tex, array_buf, viewport[4], blend_src_rgb, blend_dst_rgb, blend_src_a, blend_dst_a, eq_rgb, eq_a;
    GLboolean blend, depth, cull, stencil, scissor, color_mask[4], depth_mask;
    Attrib at[3];
};
static Saved g_s;

static void save_state() {
    Saved &s = g_s;
    oGetIntegerv(0x8B8D /*CURRENT_PROGRAM*/, &s.program);
    oGetIntegerv(0x84E0, &s.active);
    oActiveTexture(0x84C0);
    oGetIntegerv(0x8069, &s.tex);
    oGetIntegerv(0x8894 /*ARRAY_BUFFER_BINDING*/, &s.array_buf);
    oGetIntegerv(0x0BA2 /*VIEWPORT*/, s.viewport);
    oGetIntegerv(0x80C9, &s.blend_src_rgb);
    oGetIntegerv(0x80C8, &s.blend_dst_rgb);
    oGetIntegerv(0x80CB, &s.blend_src_a);
    oGetIntegerv(0x80CA, &s.blend_dst_a);
    oGetIntegerv(0x8009, &s.eq_rgb);
    oGetIntegerv(0x883D, &s.eq_a);
    s.blend = oIsEnabled(0x0BE2);
    s.depth = oIsEnabled(0x0B71);
    s.cull = oIsEnabled(0x0B44);
    s.stencil = oIsEnabled(0x0B90);
    s.scissor = oIsEnabled(0x0C11);
    oGetBooleanv(0x0C23 /*COLOR_WRITEMASK*/, s.color_mask);
    oGetBooleanv(0x0B72 /*DEPTH_WRITEMASK*/, &s.depth_mask);
    for (int i = 0; i < 3; i++) {
        Attrib &a = s.at[i];
        oGetVertexAttribiv(i, 0x8622, &a.enabled);
        oGetVertexAttribiv(i, 0x8623, &a.size);
        oGetVertexAttribiv(i, 0x8624, &a.stride);
        oGetVertexAttribiv(i, 0x8625, &a.type);
        oGetVertexAttribiv(i, 0x886A, &a.norm);
        oGetVertexAttribiv(i, 0x889F, &a.buffer);
        a.ptr = nullptr;
        oGetVertexAttribPointerv(i, 0x8645, &a.ptr);
    }
}

static void restore_state() {
    Saved &s = g_s;
    for (int i = 0; i < 3; i++) {
        Attrib &a = s.at[i];
        oBindBuffer(0x8892 /*ARRAY_BUFFER*/, (GLuint)a.buffer);
        oVertexAttribPointer(i, a.size, (GLenum)a.type, (GLboolean)a.norm, a.stride, a.ptr);
        if (a.enabled) oEnableVertexAttribArray(i); else oDisableVertexAttribArray(i);
    }
    oBindBuffer(0x8892, (GLuint)s.array_buf);
    oUseProgram((GLuint)s.program);
    oBindTexture(0x0DE1, (GLuint)s.tex);
    oActiveTexture((GLenum)s.active);
    oViewport(s.viewport[0], s.viewport[1], s.viewport[2], s.viewport[3]);
    oBlendFuncSeparate(s.blend_src_rgb, s.blend_dst_rgb, s.blend_src_a, s.blend_dst_a);
    oBlendEquationSeparate(s.eq_rgb, s.eq_a);
    auto en = [](GLenum c, GLboolean on) { if (on) oEnable(c); else oDisable(c); };
    en(0x0BE2, s.blend);
    en(0x0B71, s.depth);
    en(0x0B44, s.cull);
    en(0x0B90, s.stencil);
    en(0x0C11, s.scissor);
    oColorMask(s.color_mask[0], s.color_mask[1], s.color_mask[2], s.color_mask[3]);
    oDepthMask(s.depth_mask);
}

// ---- drawing ------------------------------------------------------------------------------------
static void flush() {
    if (g_v.empty()) return;
    oUniform1f(u_usetex, g_cur_tex);
    const float *p = g_v.data();
    oVertexAttribPointer(0, 2, 0x1406 /*FLOAT*/, 0, 32, p);
    oVertexAttribPointer(1, 2, 0x1406, 0, 32, p + 2);
    oVertexAttribPointer(2, 4, 0x1406, 0, 32, p + 4);
    oDrawArrays(0x0004 /*TRIANGLES*/, 0, (GLsizei)(g_v.size() / 8));
    g_v.clear();
}
static void quad(float x0, float y0, float x1, float y1, float u0, float v0, float u1, float v1, Color c, float tex) {
    if (tex != g_cur_tex) { flush(); g_cur_tex = tex; }
    float r = c.r / 255.f, g = c.g / 255.f, b = c.b / 255.f, a = c.a / 255.f;
    float q[6][4] = {{x0, y0, u0, v0}, {x1, y0, u1, v0}, {x1, y1, u1, v1}, {x0, y0, u0, v0}, {x1, y1, u1, v1}, {x0, y1, u0, v1}};
    for (auto &k : q) { g_v.insert(g_v.end(), {k[0], k[1], k[2], k[3], r, g, b, a}); }
}

bool overlay_begin(int pw, int ph) {
    if (!init()) return false;
    g_pw = pw;
    g_ph = ph;
    save_state();
    oUseProgram(g_prog);
    oBindTexture(0x0DE1, g_tex);
    oBindBuffer(0x8892, 0);
    oViewport(0, 0, pw, ph);
    oUniform2f(u_screen, (float)pw, (float)ph);
    oEnable(0x0BE2);
    oBlendFuncSeparate(0x0302 /*SRC_ALPHA*/, 0x0303 /*ONE_MINUS_SRC_ALPHA*/, 1 /*ONE*/, 0x0303);
    oBlendEquationSeparate(0x8006 /*FUNC_ADD*/, 0x8006);
    oDisable(0x0B71);
    oDisable(0x0B44);
    oDisable(0x0B90);
    oDisable(0x0C11);
    oColorMask(1, 1, 1, 1);
    oDepthMask(0);
    for (int i = 0; i < 3; i++) oEnableVertexAttribArray(i);
    g_cur_tex = -1;
    return true;
}

void overlay_end() {
    flush();
    restore_state();
}

void overlay_rect(float x, float y, float w, float h, Color c) { quad(x, y, x + w, y + h, 0, 0, 0, 0, c, 0); }

float overlay_text_width(const std::string &s, float px, bool bold) {
    float x = 0, y = 0, k = px / FONT_PX;
    for (unsigned char ch : s) {
        if (ch < FIRST) continue;
        stbtt_aligned_quad q;
        stbtt_GetPackedQuad(g_glyph[bold], ATLAS, ATLAS, ch - FIRST, &x, &y, &q, 0);
    }
    return x * k;
}

// x, y: the top left of the line; px: the font's pixel height
void overlay_text(float x, float y, const std::string &s, float px, Color c, bool bold) {
    if (!g_ready) return;
    float k = px / FONT_PX, cx = 0, cy = 0;
    float base = y + g_ascent[bold] * k;
    for (unsigned char ch : s) {
        if (ch < FIRST) continue;
        stbtt_aligned_quad q;
        stbtt_GetPackedQuad(g_glyph[bold], ATLAS, ATLAS, ch - FIRST, &cx, &cy, &q, 0);
        quad(x + q.x0 * k, base + q.y0 * k, x + q.x1 * k, base + q.y1 * k, q.s0, q.t0, q.s1, q.t1, c, 1);
    }
}
