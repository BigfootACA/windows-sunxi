/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * g1-gl4-smoke.c — Hardware verification for OpenGL 4.0 Core/Compat + GL 4.2-4.4 ARB extensions
 * on Radxa CM-A7 (PowerVR BXM-4-64 / sunxi_gpu_wgl.dll).
 *
 * Build (ARM64 mingw):
 *   aarch64-w64-mingw32-clang -O2 -Wall -o g1-gl4-smoke.exe g1-gl4-smoke.c -lopengl32 -lgdi32 -luser32
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <GL/gl.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef WGL_CONTEXT_MAJOR_VERSION_ARB
#define WGL_CONTEXT_MAJOR_VERSION_ARB             0x2091
#define WGL_CONTEXT_MINOR_VERSION_ARB             0x2092
#define WGL_CONTEXT_PROFILE_MASK_ARB              0x9126
#define WGL_CONTEXT_CORE_PROFILE_BIT_ARB          0x00000001
#define WGL_CONTEXT_COMPATIBILITY_PROFILE_BIT_ARB 0x00000002
#endif

#ifndef GL_MAJOR_VERSION
#define GL_MAJOR_VERSION                  0x821B
#define GL_MINOR_VERSION                  0x821C
#define GL_NUM_EXTENSIONS                 0x821D
#define GL_SHADING_LANGUAGE_VERSION       0x8B8C
#endif

#define GL_ARRAY_BUFFER                   0x8892
#define GL_DRAW_INDIRECT_BUFFER           0x8F3F
#define GL_TEXTURE_BUFFER                 0x8C2A
#define GL_SHADER_STORAGE_BUFFER          0x90D2
#define GL_ATOMIC_COUNTER_BUFFER          0x92C0
#define GL_STATIC_DRAW                    0x88E4
#define GL_DYNAMIC_DRAW                   0x88E8
#define GL_READ_WRITE                     0x88BA
#define GL_WRITE_ONLY                     0x88B9
#define GL_READ_ONLY                      0x88B8
#define GL_FRAMEBUFFER                    0x8D40
#define GL_COLOR_ATTACHMENT0              0x8CE0
#define GL_FRAMEBUFFER_COMPLETE           0x8CD5
#define GL_TEXTURE0                       0x84C0
#define GL_VERTEX_SHADER                  0x8B31
#define GL_FRAGMENT_SHADER                0x8B30
#define GL_TESS_CONTROL_SHADER            0x8E88
#define GL_TESS_EVALUATION_SHADER         0x8E87
#define GL_COMPILE_STATUS                 0x8B81
#define GL_LINK_STATUS                    0x8B82
#define GL_PATCHES                        0x000E
#define GL_PATCH_VERTICES                 0x8E72
#define GL_RGB32F                         0x8815
#define GL_RGBA8                          0x8058
#define GL_CLAMP_TO_EDGE                  0x812F
#define GL_MIRROR_CLAMP_TO_EDGE           0x8743
#define GL_ALL_BARRIER_BITS               0xFFFFFFFFu

typedef ptrdiff_t GLintptr;
typedef ptrdiff_t GLsizeiptr;
typedef char GLchar;

typedef HGLRC (WINAPI *PFNWGLCREATECONTEXTATTRIBSARBPROC)(HDC, HGLRC, const int *);
typedef const GLubyte *(APIENTRY *PFNGLGETSTRINGIPROC)(GLenum, GLuint);
typedef void (APIENTRY *PFNGLGENVERTEXARRAYSPROC)(GLsizei, GLuint *);
typedef void (APIENTRY *PFNGLBINDVERTEXARRAYPROC)(GLuint);
typedef void (APIENTRY *PFNGLDELETEVERTEXARRAYSPROC)(GLsizei, const GLuint *);
typedef void (APIENTRY *PFNGLGENBUFFERSPROC)(GLsizei, GLuint *);
typedef void (APIENTRY *PFNGLBINDBUFFERPROC)(GLenum, GLuint);
typedef void (APIENTRY *PFNGLBINDBUFFERBASEPROC)(GLenum, GLuint, GLuint);
typedef void (APIENTRY *PFNGLBUFFERDATAPROC)(GLenum, GLsizeiptr, const void *, GLenum);
typedef void (APIENTRY *PFNGLGETBUFFERSUBDATAPROC)(GLenum, GLintptr, GLsizeiptr, void *);
typedef void (APIENTRY *PFNGLDELETEBUFFERSPROC)(GLsizei, const GLuint *);
typedef void (APIENTRY *PFNGLENABLEVERTEXATTRIBARRAYPROC)(GLuint);
typedef void (APIENTRY *PFNGLVERTEXATTRIBPOINTERPROC)(GLuint, GLint, GLenum, GLboolean, GLsizei, const void *);
typedef void (APIENTRY *PFNGLVERTEXATTRIBDIVISORPROC)(GLuint, GLuint);
typedef void (APIENTRY *PFNGLGENFRAMEBUFFERSPROC)(GLsizei, GLuint *);
typedef void (APIENTRY *PFNGLBINDFRAMEBUFFERPROC)(GLenum, GLuint);
typedef void (APIENTRY *PFNGLFRAMEBUFFERTEXTURE2DPROC)(GLenum, GLenum, GLenum, GLuint, GLint);
typedef GLenum (APIENTRY *PFNGLCHECKFRAMEBUFFERSTATUSPROC)(GLenum);
typedef void (APIENTRY *PFNGLDELETEFRAMEBUFFERSPROC)(GLsizei, const GLuint *);
typedef GLuint (APIENTRY *PFNGLCREATESHADERPROC)(GLenum);
typedef void (APIENTRY *PFNGLSHADERSOURCEPROC)(GLuint, GLsizei, const GLchar *const *, const GLint *);
typedef void (APIENTRY *PFNGLCOMPILESHADERPROC)(GLuint);
typedef void (APIENTRY *PFNGLGETSHADERIVPROC)(GLuint, GLenum, GLint *);
typedef void (APIENTRY *PFNGLGETSHADERINFOLOGPROC)(GLuint, GLsizei, GLsizei *, GLchar *);
typedef void (APIENTRY *PFNGLDELETESHADERPROC)(GLuint);
typedef GLuint (APIENTRY *PFNGLCREATEPROGRAMPROC)(void);
typedef void (APIENTRY *PFNGLATTACHSHADERPROC)(GLuint, GLuint);
typedef void (APIENTRY *PFNGLLINKPROGRAMPROC)(GLuint);
typedef void (APIENTRY *PFNGLGETPROGRAMIVPROC)(GLuint, GLenum, GLint *);
typedef void (APIENTRY *PFNGLGETPROGRAMINFOLOGPROC)(GLuint, GLsizei, GLsizei *, GLchar *);
typedef void (APIENTRY *PFNGLUSEPROGRAMPROC)(GLuint);
typedef void (APIENTRY *PFNGLDELETEPROGRAMPROC)(GLuint);
typedef GLint (APIENTRY *PFNGLGETUNIFORMLOCATIONPROC)(GLuint, const GLchar *);
typedef void (APIENTRY *PFNGLUNIFORM1IPROC)(GLint, GLint);
typedef void (APIENTRY *PFNGLUNIFORM1DPROC)(GLint, GLdouble);
typedef void (APIENTRY *PFNGLACTIVETEXTUREPROC)(GLenum);
typedef void (APIENTRY *PFNGLTEXBUFFERPROC)(GLenum, GLenum, GLuint);
typedef void (APIENTRY *PFNGLPATCHPARAMETERIPROC)(GLenum, GLint);
typedef void (APIENTRY *PFNGLDRAWARRAYSINDIRECTPROC)(GLenum, const void *);
typedef void (APIENTRY *PFNGLBINDIMAGETEXTUREPROC)(GLuint, GLuint, GLint, GLboolean, GLint, GLenum, GLenum);
typedef void (APIENTRY *PFNGLMEMORYBARRIERPROC)(GLbitfield);
typedef void (APIENTRY *PFNGLCOPYIMAGESUBDATAPROC)(GLuint, GLenum, GLint, GLint, GLint, GLint,
                                                    GLuint, GLenum, GLint, GLint, GLint, GLint,
                                                    GLsizei, GLsizei, GLsizei);

static PFNWGLCREATECONTEXTATTRIBSARBPROC p_wglCreateContextAttribsARB;
static PFNGLGETSTRINGIPROC p_glGetStringi;
static PFNGLGENVERTEXARRAYSPROC p_glGenVertexArrays;
static PFNGLBINDVERTEXARRAYPROC p_glBindVertexArray;
static PFNGLDELETEVERTEXARRAYSPROC p_glDeleteVertexArrays;
static PFNGLGENBUFFERSPROC p_glGenBuffers;
static PFNGLBINDBUFFERPROC p_glBindBuffer;
static PFNGLBINDBUFFERBASEPROC p_glBindBufferBase;
static PFNGLBUFFERDATAPROC p_glBufferData;
static PFNGLGETBUFFERSUBDATAPROC p_glGetBufferSubData;
static PFNGLDELETEBUFFERSPROC p_glDeleteBuffers;
static PFNGLENABLEVERTEXATTRIBARRAYPROC p_glEnableVertexAttribArray;
static PFNGLVERTEXATTRIBPOINTERPROC p_glVertexAttribPointer;
static PFNGLVERTEXATTRIBDIVISORPROC p_glVertexAttribDivisor;
static PFNGLGENFRAMEBUFFERSPROC p_glGenFramebuffers;
static PFNGLBINDFRAMEBUFFERPROC p_glBindFramebuffer;
static PFNGLFRAMEBUFFERTEXTURE2DPROC p_glFramebufferTexture2D;
static PFNGLDELETEFRAMEBUFFERSPROC p_glDeleteFramebuffers;
static PFNGLCREATESHADERPROC p_glCreateShader;
static PFNGLSHADERSOURCEPROC p_glShaderSource;
static PFNGLCOMPILESHADERPROC p_glCompileShader;
static PFNGLGETSHADERIVPROC p_glGetShaderiv;
static PFNGLGETSHADERINFOLOGPROC p_glGetShaderInfoLog;
static PFNGLDELETESHADERPROC p_glDeleteShader;
static PFNGLCREATEPROGRAMPROC p_glCreateProgram;
static PFNGLATTACHSHADERPROC p_glAttachShader;
static PFNGLLINKPROGRAMPROC p_glLinkProgram;
static PFNGLGETPROGRAMIVPROC p_glGetProgramiv;
static PFNGLGETPROGRAMINFOLOGPROC p_glGetProgramInfoLog;
static PFNGLUSEPROGRAMPROC p_glUseProgram;
static PFNGLDELETEPROGRAMPROC p_glDeleteProgram;
static PFNGLGETUNIFORMLOCATIONPROC p_glGetUniformLocation;
static PFNGLUNIFORM1IPROC p_glUniform1i;
static PFNGLUNIFORM1DPROC p_glUniform1d;
static PFNGLACTIVETEXTUREPROC p_glActiveTexture;
static PFNGLTEXBUFFERPROC p_glTexBuffer;
static PFNGLPATCHPARAMETERIPROC p_glPatchParameteri;
static PFNGLDRAWARRAYSINDIRECTPROC p_glDrawArraysIndirect;
static PFNGLBINDIMAGETEXTUREPROC p_glBindImageTexture;
static PFNGLMEMORYBARRIERPROC p_glMemoryBarrier;
static PFNGLCOPYIMAGESUBDATAPROC p_glCopyImageSubData;

static int g_pass = 0, g_fail = 0;
#define REPORT(name, ok, fmt, ...) do { \
    if (ok) { g_pass++; printf("[PASS] %-38s " fmt "\n", name, ##__VA_ARGS__); } \
    else    { g_fail++; printf("[FAIL] %-38s " fmt "\n", name, ##__VA_ARGS__); } \
    fflush(stdout); \
} while (0)

static void load_gl_procs(void) {
#define LOAD(fn) p_##fn = (void *)wglGetProcAddress(#fn)
    LOAD(glGetStringi);
    LOAD(glGenVertexArrays); LOAD(glBindVertexArray); LOAD(glDeleteVertexArrays);
    LOAD(glGenBuffers); LOAD(glBindBuffer); LOAD(glBindBufferBase);
    LOAD(glBufferData); LOAD(glGetBufferSubData); LOAD(glDeleteBuffers);
    LOAD(glEnableVertexAttribArray); LOAD(glVertexAttribPointer); LOAD(glVertexAttribDivisor);
    LOAD(glGenFramebuffers); LOAD(glBindFramebuffer); LOAD(glFramebufferTexture2D);
    LOAD(glDeleteFramebuffers);
    LOAD(glCreateShader); LOAD(glShaderSource); LOAD(glCompileShader);
    LOAD(glGetShaderiv); LOAD(glGetShaderInfoLog); LOAD(glDeleteShader);
    LOAD(glCreateProgram); LOAD(glAttachShader); LOAD(glLinkProgram);
    LOAD(glGetProgramiv); LOAD(glGetProgramInfoLog); LOAD(glUseProgram); LOAD(glDeleteProgram);
    LOAD(glGetUniformLocation); LOAD(glUniform1i); LOAD(glUniform1d);
    LOAD(glActiveTexture); LOAD(glTexBuffer); LOAD(glPatchParameteri);
    LOAD(glDrawArraysIndirect); LOAD(glBindImageTexture);
    LOAD(glMemoryBarrier); LOAD(glCopyImageSubData);
#undef LOAD
}

static int has_ext(const char *target) {
    GLint n = 0;
    glGetIntegerv(GL_NUM_EXTENSIONS, &n);
    for (GLint i = 0; i < n; i++) {
        const char *e = (const char *)p_glGetStringi(GL_EXTENSIONS, (GLuint)i);
        if (e && strcmp(e, target) == 0) return 1;
    }
    return 0;
}

static GLuint compile_shader(GLenum type, const char *src, const char *label) {
    GLuint s = p_glCreateShader(type);
    p_glShaderSource(s, 1, &src, NULL);
    p_glCompileShader(s);
    GLint ok = 0;
    p_glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[1024] = {0};
        p_glGetShaderInfoLog(s, sizeof(log) - 1, NULL, log);
        printf("  shader compile error (%s): %s\n", label, log);
        p_glDeleteShader(s);
        return 0;
    }
    return s;
}

static GLuint link_program(const char *vs, const char *tcs, const char *tes, const char *fs, const char *label) {
    GLuint s_vs = compile_shader(GL_VERTEX_SHADER, vs, label);
    GLuint s_tcs = tcs ? compile_shader(GL_TESS_CONTROL_SHADER, tcs, label) : 0;
    GLuint s_tes = tes ? compile_shader(GL_TESS_EVALUATION_SHADER, tes, label) : 0;
    GLuint s_fs = compile_shader(GL_FRAGMENT_SHADER, fs, label);
    if (!s_vs || !s_fs || (tcs && !s_tcs) || (tes && !s_tes)) {
        if (s_vs) p_glDeleteShader(s_vs);
        if (s_tcs) p_glDeleteShader(s_tcs);
        if (s_tes) p_glDeleteShader(s_tes);
        if (s_fs) p_glDeleteShader(s_fs);
        return 0;
    }
    GLuint p = p_glCreateProgram();
    p_glAttachShader(p, s_vs);
    if (s_tcs) p_glAttachShader(p, s_tcs);
    if (s_tes) p_glAttachShader(p, s_tes);
    p_glAttachShader(p, s_fs);
    p_glLinkProgram(p);
    p_glDeleteShader(s_vs);
    if (s_tcs) p_glDeleteShader(s_tcs);
    if (s_tes) p_glDeleteShader(s_tes);
    p_glDeleteShader(s_fs);
    GLint ok = 0;
    p_glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[1024] = {0};
        p_glGetProgramInfoLog(p, sizeof(log) - 1, NULL, log);
        printf("  program link error (%s): %s\n", label, log);
        p_glDeleteProgram(p);
        return 0;
    }
    return p;
}

static void make_fbo(int w, int h, GLuint *fbo, GLuint *tex) {
    glGenTextures(1, tex);
    glBindTexture(GL_TEXTURE_2D, *tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    p_glGenFramebuffers(1, fbo);
    p_glBindFramebuffer(GL_FRAMEBUFFER, *fbo);
    p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, *tex, 0);
    glViewport(0, 0, w, h);
}

static void destroy_fbo(GLuint fbo, GLuint tex) {
    p_glBindFramebuffer(GL_FRAMEBUFFER, 0);
    p_glDeleteFramebuffers(1, &fbo);
    glDeleteTextures(1, &tex);
}

static const char *kFullTriVS =
    "#version 400 core\n"
    "out vec2 v_uv;\n"
    "void main() {\n"
    "  vec2 p = vec2((gl_VertexID & 1) * 4 - 1, (gl_VertexID & 2) * 2 - 1);\n"
    "  v_uv = p * 0.5 + 0.5;\n"
    "  gl_Position = vec4(p, 0.0, 1.0);\n"
    "}\n";

int main(int argc, char **argv) {
    int skip_fp64 = (argc > 1 && strcmp(argv[1], "--skip-fp64") == 0);
    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);
    WNDCLASSA wc = {0};
    wc.lpfnWndProc = DefWindowProcA;
    wc.hInstance = GetModuleHandleA(NULL);
    wc.lpszClassName = "G1GL4SmokeWnd";
    RegisterClassA(&wc);
    HWND hwnd = CreateWindowA(wc.lpszClassName, "g1-gl4-smoke", WS_OVERLAPPEDWINDOW,
                              0, 0, 128, 128, NULL, NULL, wc.hInstance, NULL);
    HDC hdc = GetDC(hwnd);

    PIXELFORMATDESCRIPTOR pfd = { sizeof(pfd), 1,
        PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER,
        PFD_TYPE_RGBA, 32, 0,0,0,0,0,0,0,0,0,0,0,0,0, 24, 8, 0, PFD_MAIN_PLANE, 0,0,0,0 };
    int pf = ChoosePixelFormat(hdc, &pfd);
    SetPixelFormat(hdc, pf, &pfd);

    HGLRC tmp = wglCreateContext(hdc);
    wglMakeCurrent(hdc, tmp);
    p_wglCreateContextAttribsARB = (PFNWGLCREATECONTEXTATTRIBSARBPROC)wglGetProcAddress("wglCreateContextAttribsARB");
    if (!p_wglCreateContextAttribsARB) {
        REPORT("wglCreateContextAttribsARB", 0, "missing");
        return 1;
    }

    const int core_attribs[] = {
        WGL_CONTEXT_MAJOR_VERSION_ARB, 4,
        WGL_CONTEXT_MINOR_VERSION_ARB, 0,
        WGL_CONTEXT_PROFILE_MASK_ARB, WGL_CONTEXT_CORE_PROFILE_BIT_ARB,
        0
    };
    HGLRC core_ctx = p_wglCreateContextAttribsARB(hdc, NULL, core_attribs);
    wglMakeCurrent(NULL, NULL);
    wglDeleteContext(tmp);
    if (!core_ctx || !wglMakeCurrent(hdc, core_ctx)) {
        REPORT("GL 4.0 Core context", 0, "wglCreateContextAttribsARB(4.0 Core) failed err=%lu", GetLastError());
        return 1;
    }
    load_gl_procs();

    GLint maj = 0, min = 0;
    glGetIntegerv(GL_MAJOR_VERSION, &maj);
    glGetIntegerv(GL_MINOR_VERSION, &min);
    const char *ver = (const char *)glGetString(GL_VERSION);
    const char *ren = (const char *)glGetString(GL_RENDERER);
    const char *glsl = (const char *)glGetString(GL_SHADING_LANGUAGE_VERSION);
    printf("Renderer: %s\nVersion:  %s\nGLSL:     %s\n", ren ? ren : "?", ver ? ver : "?", glsl ? glsl : "?");
    REPORT("GL 4.0 Core context", maj == 4 && min >= 0, "major=%d minor=%d glsl=%s", maj, min, glsl ? glsl : "?");

    const char *exts[] = {
        "GL_ARB_gpu_shader_fp64", "GL_ARB_gpu_shader5", "GL_ARB_tessellation_shader",
        "GL_ARB_draw_indirect", "GL_ARB_texture_query_lod", "GL_ARB_texture_buffer_object_rgb32",
        "GL_ARB_base_instance", "GL_ARB_shader_storage_buffer_object",
        "GL_ARB_shader_image_load_store", "GL_ARB_shader_atomic_counters",
        "GL_ARB_copy_image", "GL_ARB_stencil_texturing",
        "GL_ARB_framebuffer_no_attachments", "GL_ARB_texture_mirror_clamp_to_edge"
    };
    int ext_ok = 1;
    printf("Extensions:\n");
    for (size_t i = 0; i < sizeof(exts)/sizeof(exts[0]); i++) {
        int h = has_ext(exts[i]);
        printf("  %-40s %s\n", exts[i], h ? "YES" : "NO");
        if (!h) ext_ok = 0;
    }
    REPORT("GL 4.0 + GL 4.2-4.4 ARB extensions", ext_ok, "14/14 checked");

    /* Test 2: GL 4.0 Compatibility profile */
    {
        const int compat_attribs[] = {
            WGL_CONTEXT_MAJOR_VERSION_ARB, 4,
            WGL_CONTEXT_MINOR_VERSION_ARB, 0,
            WGL_CONTEXT_PROFILE_MASK_ARB, WGL_CONTEXT_COMPATIBILITY_PROFILE_BIT_ARB,
            0
        };
        HGLRC compat = p_wglCreateContextAttribsARB(hdc, NULL, compat_attribs);
        int ok = 0;
        GLint cmaj = 0, cmin = 0;
        if (compat && wglMakeCurrent(hdc, compat)) {
            glGetIntegerv(GL_MAJOR_VERSION, &cmaj);
            glGetIntegerv(GL_MINOR_VERSION, &cmin);
            ok = (cmaj == 4 && cmin >= 0);
        }
        wglMakeCurrent(hdc, core_ctx);
        if (compat) wglDeleteContext(compat);
        REPORT("GL 4.0 Compatibility context", ok, "major=%d minor=%d", cmaj, cmin);
    }

    GLuint vao = 0;
    p_glGenVertexArrays(1, &vao);
    p_glBindVertexArray(vao);

    /* Test 3: GLSL 400 FP64 arithmetic + uniform double */
    if (!skip_fp64) {
        const char *fs =
            "#version 400 core\n"
            "uniform double u_a;\n"
            "uniform double u_b;\n"
            "out vec4 o_col;\n"
            "void main() {\n"
            "  double diff = u_a - u_b;\n" /* 1e8 + 0.25 - 1e8 == 0.25 (fp32 would give 0.0!) */
            "  double q = sqrt(9.0lf) / 6.0lf;\n" /* 0.5 */
            "  double p = fma(0.25lf, 3.0lf, 0.0lf);\n" /* 0.75 */
            "  o_col = vec4(float(diff), float(q), float(p), 1.0);\n"
            "}\n";
        GLuint prog = link_program(kFullTriVS, NULL, NULL, fs, "fp64");
        GLuint fbo = 0, tex = 0;
        make_fbo(16, 16, &fbo, &tex);
        uint8_t px[4] = {0};
        int ok = 0;
        if (prog) {
            p_glUseProgram(prog);
            p_glUniform1d(p_glGetUniformLocation(prog, "u_a"), 100000000.25);
            p_glUniform1d(p_glGetUniformLocation(prog, "u_b"), 100000000.0);
            glDrawArrays(GL_TRIANGLES, 0, 3);
            glReadPixels(8, 8, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
            ok = abs((int)px[0] - 64) <= 2 && abs((int)px[1] - 128) <= 2 &&
                 abs((int)px[2] - 191) <= 2 && px[3] == 255;
            p_glDeleteProgram(prog);
        }
        destroy_fbo(fbo, tex);
        REPORT("GLSL 400 soft FP64 (uniform+sqrt/div/fma)", ok,
               "rgba=(%u,%u,%u,%u) expect~(64,128,191,255)", px[0], px[1], px[2], px[3]);
    }

    /* Test 4: ARB_tessellation_shader (TCS + TES quad patch) */
    {
        const char *vs =
            "#version 400 core\n"
            "void main() {\n"
            "  const vec2 p[4] = vec2[4](vec2(-1,-1), vec2(1,-1), vec2(1,1), vec2(-1,1));\n"
            "  gl_Position = vec4(p[gl_VertexID], 0.0, 1.0);\n"
            "}\n";
        const char *tcs =
            "#version 400 core\n"
            "layout(vertices = 4) out;\n"
            "void main() {\n"
            "  gl_out[gl_InvocationID].gl_Position = gl_in[gl_InvocationID].gl_Position;\n"
            "  if (gl_InvocationID == 0) {\n"
            "    gl_TessLevelOuter[0] = 4.0; gl_TessLevelOuter[1] = 4.0;\n"
            "    gl_TessLevelOuter[2] = 4.0; gl_TessLevelOuter[3] = 4.0;\n"
            "    gl_TessLevelInner[0] = 4.0; gl_TessLevelInner[1] = 4.0;\n"
            "  }\n"
            "}\n";
        const char *tes =
            "#version 400 core\n"
            "layout(quads, equal_spacing, ccw) in;\n"
            "out vec2 v_tc;\n"
            "void main() {\n"
            "  vec4 a = mix(gl_in[0].gl_Position, gl_in[1].gl_Position, gl_TessCoord.x);\n"
            "  vec4 b = mix(gl_in[3].gl_Position, gl_in[2].gl_Position, gl_TessCoord.x);\n"
            "  gl_Position = mix(a, b, gl_TessCoord.y);\n"
            "  v_tc = gl_TessCoord.xy;\n"
            "}\n";
        const char *fs =
            "#version 400 core\n"
            "in vec2 v_tc;\n"
            "out vec4 o_col;\n"
            "void main() { o_col = vec4(v_tc, 0.5, 1.0); }\n";
        GLuint prog = link_program(vs, tcs, tes, fs, "tess");
        GLuint fbo = 0, tex = 0;
        make_fbo(32, 32, &fbo, &tex);
        uint8_t center[4] = {0};
        int ok = 0;
        if (prog) {
            glClearColor(0, 0, 0, 0);
            glClear(GL_COLOR_BUFFER_BIT);
            p_glUseProgram(prog);
            p_glPatchParameteri(GL_PATCH_VERTICES, 4);
            glDrawArrays(GL_PATCHES, 0, 4);
            glReadPixels(16, 16, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, center);
            ok = abs((int)center[0] - 131) <= 10 && abs((int)center[1] - 131) <= 10 &&
                 abs((int)center[2] - 128) <= 2 && center[3] == 255;
            p_glDeleteProgram(prog);
        }
        destroy_fbo(fbo, tex);
        REPORT("ARB_tessellation_shader (TCS+TES quad)", ok,
               "center=(%u,%u,%u,%u) expect~(131,131,128,255)", center[0], center[1], center[2], center[3]);
    }

    /* Test 5: ARB_draw_indirect + ARB_base_instance */
    {
        const char *vs =
            "#version 400 core\n"
            "layout(location=0) in vec2 a_pos;\n"
            "layout(location=1) in vec4 a_col;\n"
            "out vec4 v_col;\n"
            "void main() { gl_Position = vec4(a_pos, 0.0, 1.0); v_col = a_col; }\n";
        const char *fs =
            "#version 400 core\n"
            "in vec4 v_col;\n"
            "out vec4 o_col;\n"
            "void main() { o_col = v_col; }\n";
        GLuint prog = link_program(vs, NULL, NULL, fs, "indirect_baseinst");
        GLuint fbo = 0, tex = 0;
        make_fbo(16, 16, &fbo, &tex);
        GLuint ivao = 0, vbo_pos = 0, vbo_col = 0, ibuf = 0;
        p_glGenVertexArrays(1, &ivao);
        p_glBindVertexArray(ivao);
        const float pos[6] = { -1,-1, 3,-1, -1,3 };
        const float cols[16] = {
            1,0,0,1,  /* inst 0: red */
            0,1,0,1,  /* inst 1: green */
            0,0,1,1,  /* inst 2: blue  <-- baseInstance=2 must pick this! */
            1,1,0,1   /* inst 3: yellow */
        };
        const uint32_t cmd[4] = { 3, 1, 0, 2 }; /* count=3, primCount=1, first=0, baseInstance=2 */
        p_glGenBuffers(1, &vbo_pos);
        p_glBindBuffer(GL_ARRAY_BUFFER, vbo_pos);
        p_glBufferData(GL_ARRAY_BUFFER, sizeof(pos), pos, GL_STATIC_DRAW);
        p_glEnableVertexAttribArray(0);
        p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, 0);

        p_glGenBuffers(1, &vbo_col);
        p_glBindBuffer(GL_ARRAY_BUFFER, vbo_col);
        p_glBufferData(GL_ARRAY_BUFFER, sizeof(cols), cols, GL_STATIC_DRAW);
        p_glEnableVertexAttribArray(1);
        p_glVertexAttribPointer(1, 4, GL_FLOAT, GL_FALSE, 0, 0);
        p_glVertexAttribDivisor(1, 1);

        p_glGenBuffers(1, &ibuf);
        p_glBindBuffer(GL_DRAW_INDIRECT_BUFFER, ibuf);
        p_glBufferData(GL_DRAW_INDIRECT_BUFFER, sizeof(cmd), cmd, GL_STATIC_DRAW);

        uint8_t px[4] = {0};
        int ok = 0;
        if (prog) {
            glClearColor(0,0,0,0);
            glClear(GL_COLOR_BUFFER_BIT);
            p_glUseProgram(prog);
            p_glDrawArraysIndirect(GL_TRIANGLES, 0);
            glReadPixels(8, 8, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
            ok = (px[0] == 0 && px[1] == 0 && px[2] == 255 && px[3] == 255);
            p_glDeleteProgram(prog);
        }
        p_glBindBuffer(GL_DRAW_INDIRECT_BUFFER, 0);
        p_glDeleteBuffers(1, &ibuf);
        p_glDeleteBuffers(1, &vbo_col);
        p_glDeleteBuffers(1, &vbo_pos);
        p_glBindVertexArray(vao);
        p_glDeleteVertexArrays(1, &ivao);
        destroy_fbo(fbo, tex);
        REPORT("ARB_draw_indirect + ARB_base_instance", ok,
               "rgba=(%u,%u,%u,%u) expect=(0,0,255,255)", px[0], px[1], px[2], px[3]);
    }

    /* Test 6: ARB_texture_query_lod */
    {
        const char *fs =
            "#version 400 core\n"
            "#extension GL_ARB_texture_query_lod : require\n"
            "in vec2 v_uv;\n"
            "uniform sampler2D u_tex;\n"
            "out vec4 o_col;\n"
            "void main() {\n"
            "  vec2 lod = textureQueryLOD(u_tex, v_uv);\n"
            "  o_col = vec4(clamp(lod.x / 4.0, 0.0, 1.0), clamp(lod.y / 4.0, 0.0, 1.0), 0.0, 1.0);\n"
            "}\n";
        GLuint prog = link_program(kFullTriVS, NULL, NULL, fs, "query_lod");
        GLuint stex = 0;
        glGenTextures(1, &stex);
        glBindTexture(GL_TEXTURE_2D, stex);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        for (int lvl = 0; lvl <= 6; lvl++) {
            int sz = 64 >> lvl;
            uint8_t *buf = calloc((size_t)sz * sz * 4, 1);
            glTexImage2D(GL_TEXTURE_2D, lvl, GL_RGBA8, sz, sz, 0, GL_RGBA, GL_UNSIGNED_BYTE, buf);
            free(buf);
        }
        GLuint fbo = 0, tex = 0;
        make_fbo(16, 16, &fbo, &tex); /* 64x64 mapped onto 16x16 -> 4x minification -> LOD = 2.0 */
        uint8_t px[4] = {0};
        float lod0 = -1.f, lod1 = -1.f;
        int ok = 0;
        if (prog) {
            p_glUseProgram(prog);
            p_glActiveTexture(GL_TEXTURE0);
            glBindTexture(GL_TEXTURE_2D, stex);
            p_glUniform1i(p_glGetUniformLocation(prog, "u_tex"), 0);
            glDrawArrays(GL_TRIANGLES, 0, 3);
            glReadPixels(8, 8, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
            lod0 = (px[0] / 255.0f) * 4.0f;
            lod1 = (px[1] / 255.0f) * 4.0f;
            ok = fabsf(lod0 - 2.0f) <= 0.25f && fabsf(lod1 - 2.0f) <= 0.25f;
            p_glDeleteProgram(prog);
        }
        glDeleteTextures(1, &stex);
        destroy_fbo(fbo, tex);
        REPORT("ARB_texture_query_lod (64->16 = LOD 2)", ok,
               "lod=(%.2f, %.2f) expect~2.00", lod0, lod1);
    }

    /* Test 7: ARB_texture_buffer_object_rgb32 */
    {
        const char *fs =
            "#version 400 core\n"
            "uniform samplerBuffer u_tbo;\n"
            "out vec4 o_col;\n"
            "void main() { o_col = vec4(texelFetch(u_tbo, 2).rgb, 1.0); }\n";
        GLuint prog = link_program(kFullTriVS, NULL, NULL, fs, "tbo_rgb32");
        const float data[12] = {
            1.0f, 0.0f, 0.0f,
            0.0f, 1.0f, 0.0f,
            0.25f, 0.5f, 0.75f, /* index 2 */
            1.0f, 1.0f, 1.0f
        };
        GLuint buf = 0, ttex = 0;
        p_glGenBuffers(1, &buf);
        p_glBindBuffer(GL_TEXTURE_BUFFER, buf);
        p_glBufferData(GL_TEXTURE_BUFFER, sizeof(data), data, GL_STATIC_DRAW);
        glGenTextures(1, &ttex);
        glBindTexture(GL_TEXTURE_BUFFER, ttex);
        p_glTexBuffer(GL_TEXTURE_BUFFER, GL_RGB32F, buf);

        GLuint fbo = 0, tex = 0;
        make_fbo(16, 16, &fbo, &tex);
        uint8_t px[4] = {0};
        int ok = 0;
        if (prog) {
            p_glUseProgram(prog);
            p_glActiveTexture(GL_TEXTURE0);
            glBindTexture(GL_TEXTURE_BUFFER, ttex);
            p_glUniform1i(p_glGetUniformLocation(prog, "u_tbo"), 0);
            glDrawArrays(GL_TRIANGLES, 0, 3);
            glReadPixels(8, 8, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
            ok = abs((int)px[0] - 64) <= 2 && abs((int)px[1] - 128) <= 2 &&
                 abs((int)px[2] - 191) <= 2 && px[3] == 255;
            p_glDeleteProgram(prog);
        }
        glDeleteTextures(1, &ttex);
        p_glDeleteBuffers(1, &buf);
        destroy_fbo(fbo, tex);
        REPORT("ARB_texture_buffer_object_rgb32", ok,
               "rgba=(%u,%u,%u,%u) expect~(64,128,191,255)", px[0], px[1], px[2], px[3]);
    }

    /* Test 8: SSBO + Image Load/Store + Atomic Counter in GL 4.0 Core */
    {
        const char *fs =
            "#version 400 core\n"
            "#extension GL_ARB_shading_language_420pack : require\n"
            "#extension GL_ARB_shader_storage_buffer_object : require\n"
            "#extension GL_ARB_shader_image_load_store : require\n"
            "#extension GL_ARB_shader_atomic_counters : require\n"
            "layout(std430, binding = 0) buffer OutBuf { uint vals[16]; };\n"
            "layout(rgba8, binding = 0) uniform writeonly image2D u_img;\n"
            "layout(binding = 0, offset = 0) uniform atomic_uint u_ctr;\n"
            "out vec4 o_col;\n"
            "void main() {\n"
            "  ivec2 p = ivec2(gl_FragCoord.xy);\n"
            "  uint idx = uint(p.y * 4 + p.x);\n"
            "  uint c = atomicCounterIncrement(u_ctr);\n"
            "  vals[idx] = 0x1000u + idx;\n"
            "  imageStore(u_img, p, vec4(float(p.x)/3.0, float(p.y)/3.0, 0.5, 1.0));\n"
            "  o_col = vec4(0.0, float(c)/16.0, 0.0, 1.0);\n"
            "}\n";
        GLuint prog = link_program(kFullTriVS, NULL, NULL, fs, "ssbo_img_atomic");
        GLuint ssbo = 0, acbo = 0, img = 0;
        uint32_t zero16[16] = {0}, zero1 = 0;
        p_glGenBuffers(1, &ssbo);
        p_glBindBuffer(GL_SHADER_STORAGE_BUFFER, ssbo);
        p_glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof(zero16), zero16, GL_DYNAMIC_DRAW);
        p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, ssbo);

        p_glGenBuffers(1, &acbo);
        p_glBindBuffer(GL_ATOMIC_COUNTER_BUFFER, acbo);
        p_glBufferData(GL_ATOMIC_COUNTER_BUFFER, sizeof(zero1), &zero1, GL_DYNAMIC_DRAW);
        p_glBindBufferBase(GL_ATOMIC_COUNTER_BUFFER, 0, acbo);

        glGenTextures(1, &img);
        glBindTexture(GL_TEXTURE_2D, img);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 4, 4, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        p_glBindImageTexture(0, img, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_RGBA8);

        GLuint fbo = 0, tex = 0;
        make_fbo(4, 4, &fbo, &tex);
        uint32_t out_ssbo[16] = {0}, out_ctr = 0;
        uint8_t out_img[4 * 4 * 4] = {0};
        int ssbo_ok = 0, img_ok = 0, ctr_ok = 0;
        if (prog) {
            p_glUseProgram(prog);
            glDrawArrays(GL_TRIANGLES, 0, 3);
            p_glMemoryBarrier(GL_ALL_BARRIER_BITS);
            glFinish();
            p_glBindBuffer(GL_SHADER_STORAGE_BUFFER, ssbo);
            p_glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, sizeof(out_ssbo), out_ssbo);
            p_glBindBuffer(GL_ATOMIC_COUNTER_BUFFER, acbo);
            p_glGetBufferSubData(GL_ATOMIC_COUNTER_BUFFER, 0, sizeof(out_ctr), &out_ctr);
            glBindTexture(GL_TEXTURE_2D, img);
            glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, out_img);
            ssbo_ok = 1;
            for (uint32_t i = 0; i < 16; i++)
                if (out_ssbo[i] != 0x1000u + i) ssbo_ok = 0;
            ctr_ok = (out_ctr == 16);
            /* Check pixel (3,3) -> (255, 255, ~128, 255) and pixel (0,0) -> (0, 0, ~128, 255) */
            img_ok = (out_img[0] == 0 && out_img[1] == 0 && abs((int)out_img[2] - 128) <= 2 && out_img[3] == 255 &&
                      out_img[15*4+0] == 255 && out_img[15*4+1] == 255 && abs((int)out_img[15*4+2] - 128) <= 2);
            p_glDeleteProgram(prog);
        }
        glDeleteTextures(1, &img);
        p_glDeleteBuffers(1, &acbo);
        p_glDeleteBuffers(1, &ssbo);
        destroy_fbo(fbo, tex);
        REPORT("GL4 SSBO + ImageStore + AtomicCounter", ssbo_ok && img_ok && ctr_ok,
               "ssbo=%d img=%d atomic=%u/16", ssbo_ok, img_ok, out_ctr);
    }

    /* Test 9: ARB_copy_image + ARB_texture_mirror_clamp_to_edge */
    {
        uint8_t src_px[4 * 4 * 4];
        for (int i = 0; i < 16; i++) {
            src_px[i*4+0] = (uint8_t)(10 + i * 15);
            src_px[i*4+1] = (uint8_t)(240 - i * 10);
            src_px[i*4+2] = 0x5A;
            src_px[i*4+3] = 0xFF;
        }
        GLuint ta = 0, tb = 0;
        glGenTextures(1, &ta);
        glBindTexture(GL_TEXTURE_2D, ta);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 4, 4, 0, GL_RGBA, GL_UNSIGNED_BYTE, src_px);

        glGenTextures(1, &tb);
        glBindTexture(GL_TEXTURE_2D, tb);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 4, 4, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);

        p_glCopyImageSubData(ta, GL_TEXTURE_2D, 0, 0, 0, 0,
                             tb, GL_TEXTURE_2D, 0, 0, 0, 0, 4, 4, 1);
        uint8_t dst_px[4 * 4 * 4] = {0};
        glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, dst_px);
        int copy_ok = (memcmp(src_px, dst_px, sizeof(src_px)) == 0);
        glDeleteTextures(1, &ta);
        glDeleteTextures(1, &tb);

        /* Test GL_MIRROR_CLAMP_TO_EDGE on 2x1 texture: [red, green] */
        const char *fs =
            "#version 400 core\n"
            "uniform sampler2D u_tex;\n"
            "out vec4 o_col;\n"
            "void main() {\n"
            "  vec3 a = texture(u_tex, vec2(-0.25, 0.5)).rgb;\n" /* mirrors to +0.25 -> red */
            "  vec3 b = texture(u_tex, vec2(-1.5, 0.5)).rgb;\n"  /* clamps at -1.0 -> edge 1.0 -> green */
            "  o_col = vec4(a.r, b.g, 0.0, 1.0);\n"
            "}\n";
        GLuint prog = link_program(kFullTriVS, NULL, NULL, fs, "mirror_clamp");
        uint8_t two[8] = { 255,0,0,255, 0,255,0,255 };
        GLuint mtex = 0;
        glGenTextures(1, &mtex);
        glBindTexture(GL_TEXTURE_2D, mtex);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_MIRROR_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 2, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, two);

        GLuint fbo = 0, tex = 0;
        make_fbo(8, 8, &fbo, &tex);
        uint8_t mpx[4] = {0};
        int mc_ok = 0;
        if (prog) {
            p_glUseProgram(prog);
            p_glActiveTexture(GL_TEXTURE0);
            glBindTexture(GL_TEXTURE_2D, mtex);
            p_glUniform1i(p_glGetUniformLocation(prog, "u_tex"), 0);
            glDrawArrays(GL_TRIANGLES, 0, 3);
            glReadPixels(4, 4, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, mpx);
            mc_ok = (mpx[0] == 255 && mpx[1] == 255 && mpx[2] == 0 && mpx[3] == 255);
            p_glDeleteProgram(prog);
        }
        glDeleteTextures(1, &mtex);
        destroy_fbo(fbo, tex);
        REPORT("ARB_copy_image + mirror_clamp_to_edge", copy_ok && mc_ok,
               "copy=%d mirror_clamp=(%u,%u,%u,%u) expect=(255,255,0,255)",
               copy_ok, mpx[0], mpx[1], mpx[2], mpx[3]);
    }

    p_glDeleteVertexArrays(1, &vao);
    wglMakeCurrent(NULL, NULL);
    wglDeleteContext(core_ctx);
    ReleaseDC(hwnd, hdc);
    DestroyWindow(hwnd);

    printf("\nSUMMARY: %d PASS, %d FAIL\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
