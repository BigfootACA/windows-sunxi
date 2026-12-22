/* SPDX-License-Identifier: MIT */
/*
 * glGenerateMipmap timing and content check (issue 13). Each iteration draws
 * a pattern into level 0 of a render-target texture through an FBO, then
 * generates its mipmaps and waits (glFinish). After the timed loop the
 * levels of the last iteration are read back and hashed per level; with -o
 * they are also written out, for a byte-wise comparison between drivers or
 * settings (C:\ProgramData\sunxi\nobatch).
 *
 *   g1-gl-genmips.exe [-n ITER] [-s SIZE] [-o FILE]
 *
 * Run it in the interactive session (the OpenGL ICD needs the desktop).
 */
#include <windows.h>
#include <GL/gl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#define GL_FRAMEBUFFER 0x8D40
#define GL_COLOR_ATTACHMENT0 0x8CE0
#define GL_FRAMEBUFFER_COMPLETE 0x8CD5
#define GL_TEXTURE_MAX_LEVEL 0x813D
typedef void (APIENTRY *PFNGENFB)(GLsizei, GLuint *);
typedef void (APIENTRY *PFNBINDFB)(GLenum, GLuint);
typedef void (APIENTRY *PFNFBTEX)(GLenum, GLenum, GLenum, GLuint, GLint);
typedef GLenum (APIENTRY *PFNCHECKFB)(GLenum);
typedef void (APIENTRY *PFNGENMIP)(GLenum);

static double NowUs(void)
{
    static LARGE_INTEGER f;
    LARGE_INTEGER t;
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t);
    return (double)t.QuadPart * 1e6 / (double)f.QuadPart;
}

static int CmpD(const void *a, const void *b)
{
    const double x = *(const double *)a, y = *(const double *)b;
    return x < y ? -1 : x > y;
}

static uint64_t Fnv(const unsigned char *p, size_t n)
{
    uint64_t h = 1469598103934665603ULL;
    for (size_t i = 0; i < n; ++i) { h ^= p[i]; h *= 1099511628211ULL; }
    return h;
}

int main(int argc, char **argv)
{
    int iters = 200, size = 1024;
    const char *out = NULL;
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "-n") && i + 1 < argc) iters = atoi(argv[++i]);
        else if (!strcmp(argv[i], "-s") && i + 1 < argc) size = atoi(argv[++i]);
        else if (!strcmp(argv[i], "-o") && i + 1 < argc) out = argv[++i];
    }
    WNDCLASSA wc = {0};
    wc.lpfnWndProc = DefWindowProcA;
    wc.hInstance = GetModuleHandleA(NULL);
    wc.lpszClassName = "genmips";
    RegisterClassA(&wc);
    HWND wnd = CreateWindowA("genmips", "genmips", WS_OVERLAPPEDWINDOW, 0, 0, 64, 64, NULL, NULL, wc.hInstance, NULL);
    HDC dc = GetDC(wnd);
    PIXELFORMATDESCRIPTOR pfd = {sizeof(pfd), 1, PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER, PFD_TYPE_RGBA, 32};
    SetPixelFormat(dc, ChoosePixelFormat(dc, &pfd), &pfd);
    HGLRC rc = wglCreateContext(dc);
    if (!rc || !wglMakeCurrent(dc, rc)) { printf("FAIL no GL context\n"); return 1; }
    printf("GL_RENDERER %s\nGL_VERSION %s\n", glGetString(GL_RENDERER), glGetString(GL_VERSION));
    PFNGENFB genFb = (PFNGENFB)wglGetProcAddress("glGenFramebuffers");
    PFNBINDFB bindFb = (PFNBINDFB)wglGetProcAddress("glBindFramebuffer");
    PFNFBTEX fbTex = (PFNFBTEX)wglGetProcAddress("glFramebufferTexture2D");
    PFNCHECKFB checkFb = (PFNCHECKFB)wglGetProcAddress("glCheckFramebufferStatus");
    PFNGENMIP genMip = (PFNGENMIP)wglGetProcAddress("glGenerateMipmap");
    if (!genFb || !bindFb || !fbTex || !checkFb || !genMip) { printf("FAIL no FBO entry points\n"); return 1; }

    int levels = 1;
    while ((size >> levels) > 0) ++levels;
    GLuint tex, fb;
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    for (int l = 0; l < levels; ++l) {
        const int s = size >> l;
        glTexImage2D(GL_TEXTURE_2D, l, GL_RGBA8, s, s, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    }
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, levels - 1);
    genFb(1, &fb);
    bindFb(GL_FRAMEBUFFER, fb);
    fbTex(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
    if (checkFb(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) { printf("FAIL FBO incomplete\n"); return 1; }

    double *t = calloc((size_t)iters, sizeof(double));
    for (int i = -5; i < iters; ++i) {
        const int k = i < 0 ? 0 : i;
        bindFb(GL_FRAMEBUFFER, fb);
        glViewport(0, 0, size, size);
        glDisable(GL_TEXTURE_2D);
        glClearColor(0.1f, 0.2f, 0.3f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        glBegin(GL_TRIANGLES);
        for (int q = 0; q < 64; ++q) {
            const float x = -1.0f + (float)((q * 37 + k * 11) % 64) / 32.0f;
            const float y = -1.0f + (float)((q * 53 + k * 7) % 64) / 32.0f;
            glColor3f((float)(q % 7) / 6.0f, (float)(q % 5) / 4.0f, (float)((q + k) % 3) / 2.0f);
            glVertex2f(x, y);
            glVertex2f(x + 0.37f, y + 0.05f);
            glVertex2f(x + 0.11f, y + 0.41f);
        }
        glEnd();
        glFinish();
        const double t0 = NowUs();
        glBindTexture(GL_TEXTURE_2D, tex);
        genMip(GL_TEXTURE_2D);
        glFinish();
        if (i >= 0) t[i] = NowUs() - t0;
    }
    qsort(t, (size_t)iters, sizeof(double), CmpD);
    printf("genmips %dx%d levels=%d iters=%d: median %.1f us p90 %.1f p99 %.1f max %.1f min %.1f\n", size, size,
           levels, iters, t[iters / 2], t[iters * 9 / 10], t[iters * 99 / 100], t[iters - 1], t[0]);

    FILE *f = out ? fopen(out, "wb") : NULL;
    unsigned char *buf = malloc((size_t)size * size * 4);
    glBindTexture(GL_TEXTURE_2D, tex);
    for (int l = 1; l < levels; ++l) {
        const int s = size >> l;
        glGetTexImage(GL_TEXTURE_2D, l, GL_RGBA, GL_UNSIGNED_BYTE, buf);
        printf("level %2d %4dx%-4d hash %016llx\n", l, s, s, (unsigned long long)Fnv(buf, (size_t)s * s * 4));
        if (f) fwrite(buf, 1, (size_t)s * s * 4, f);
    }
    if (f) fclose(f);
    free(buf);
    free(t);
    wglMakeCurrent(NULL, NULL);
    wglDeleteContext(rc);
    return 0;
}
