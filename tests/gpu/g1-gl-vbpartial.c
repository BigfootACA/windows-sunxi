/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * g1-gl-vbpartial.c - partial writes to vertex and index buffers the GPU still
 * reads. Every vertex is one pixel. Each frame changes random ranges, draws the
 * first half, changes more, draws the second half; 32 frames go to 32 targets
 * without a wait, then every pixel is compared with a model kept by the CPU.
 * Sizes from 48 KiB to 2 MiB; glMapBuffer, glMapBufferRange, glBufferSubData.
 *
 * Usage: g1-gl-vbpartial [rounds [KiB...]], KiB a multiple of 4
 *
 *   aarch64-w64-mingw32-clang -O2 -o g1-gl-vbpartial.exe g1-gl-vbpartial.c -lopengl32 -lgdi32 -luser32
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <GL/gl.h>
#include <GL/glext.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define GLF(type, name) static type name##_
GLF(PFNGLGENBUFFERSPROC, glGenBuffers);
GLF(PFNGLDELETEBUFFERSPROC, glDeleteBuffers);
GLF(PFNGLBINDBUFFERPROC, glBindBuffer);
GLF(PFNGLBUFFERDATAPROC, glBufferData);
GLF(PFNGLBUFFERSUBDATAPROC, glBufferSubData);
GLF(PFNGLMAPBUFFERPROC, glMapBuffer);
GLF(PFNGLMAPBUFFERRANGEPROC, glMapBufferRange);
GLF(PFNGLUNMAPBUFFERPROC, glUnmapBuffer);
GLF(PFNGLGENFRAMEBUFFERSPROC, glGenFramebuffers);
GLF(PFNGLBINDFRAMEBUFFERPROC, glBindFramebuffer);
GLF(PFNGLFRAMEBUFFERTEXTURE2DPROC, glFramebufferTexture2D);
GLF(PFNGLCHECKFRAMEBUFFERSTATUSPROC, glCheckFramebufferStatus);
GLF(PFNGLCREATESHADERPROC, glCreateShader);
GLF(PFNGLSHADERSOURCEPROC, glShaderSource);
GLF(PFNGLCOMPILESHADERPROC, glCompileShader);
GLF(PFNGLCREATEPROGRAMPROC, glCreateProgram);
GLF(PFNGLATTACHSHADERPROC, glAttachShader);
GLF(PFNGLBINDATTRIBLOCATIONPROC, glBindAttribLocation);
GLF(PFNGLLINKPROGRAMPROC, glLinkProgram);
GLF(PFNGLGETPROGRAMIVPROC, glGetProgramiv);
GLF(PFNGLUSEPROGRAMPROC, glUseProgram);
GLF(PFNGLVERTEXATTRIBPOINTERPROC, glVertexAttribPointer);
GLF(PFNGLENABLEVERTEXATTRIBARRAYPROC, glEnableVertexAttribArray);

enum { WIDTH = 256, TARGETS = 32, METHODS = 3 };
struct vertex { float x, y; uint32_t color, pad; };

static uint32_t seed = 0x2545f491;
static uint32_t rnd(void)
{
   seed ^= seed << 13; seed ^= seed >> 17; seed ^= seed << 5;
   return seed;
}

static int load(void)
{
#define L(name) if (!(name##_ = (void *)wglGetProcAddress(#name))) { printf("missing %s\n", #name); return 0; }
   L(glGenBuffers) L(glDeleteBuffers) L(glBindBuffer) L(glBufferData) L(glBufferSubData) L(glMapBuffer)
   L(glMapBufferRange) L(glUnmapBuffer) L(glGenFramebuffers) L(glBindFramebuffer) L(glFramebufferTexture2D)
   L(glCheckFramebufferStatus) L(glCreateShader) L(glShaderSource) L(glCompileShader) L(glCreateProgram)
   L(glAttachShader) L(glBindAttribLocation) L(glLinkProgram) L(glGetProgramiv) L(glUseProgram)
   L(glVertexAttribPointer) L(glEnableVertexAttribArray)
#undef L
   return 1;
}

/* Change [first, first + count) elements of `size` bytes from the model. */
static int upload(GLenum target, int method, const uint8_t *model, size_t total, size_t offset, size_t bytes)
{
   if (method == 2) {
      glBufferSubData_(target, (GLintptr)offset, (GLsizeiptr)bytes, model + offset);
      return 1;
   }
   uint8_t *map = method ? glMapBufferRange_(target, (GLintptr)offset, (GLsizeiptr)bytes, GL_MAP_WRITE_BIT) :
                           glMapBuffer_(target, GL_WRITE_ONLY);
   if (!map)
      return 0;
   memcpy(method ? map : map + offset, model + offset, bytes);
   (void)total;
   return glUnmapBuffer_(target);
}

static int change(struct vertex *v, uint32_t *idx, unsigned n, int method)
{
   for (int k = 0; k < 3; k++) {
      unsigned count = 1 + rnd() % (k ? n / 8 : 64), first = rnd() % (n - count + 1);
      for (unsigned i = first; i < first + count; i++)
         v[i].color = rnd() | 0xff000000;
      if (!upload(GL_ARRAY_BUFFER, method, (uint8_t *)v, n * sizeof(*v), first * sizeof(*v), count * sizeof(*v)))
         return 0;
      if (!idx)
         continue;
      count = 1 + rnd() % (n / 8), first = rnd() % (n - count + 1);
      for (unsigned i = first; i < first + count; i++)
         idx[i] = rnd() & 1 ? i : n; /* n: a vertex outside the view */
      if (!upload(GL_ELEMENT_ARRAY_BUFFER, method, (uint8_t *)idx, n * 4, first * 4, count * 4))
         return 0;
   }
   return 1;
}

static void draw(const uint32_t *idx, unsigned first, unsigned count)
{
   if (idx)
      glDrawElements(GL_POINTS, (GLsizei)count, GL_UNSIGNED_INT, (void *)(uintptr_t)(first * 4));
   else
      glDrawArrays(GL_POINTS, (GLint)first, (GLsizei)count);
}

static void expect(uint32_t *want, const struct vertex *v, const uint32_t *idx, unsigned first, unsigned end)
{
   for (unsigned i = first; i < end; i++)
      want[i] = !idx || idx[i] == i ? v[i].color : 0;
}

static unsigned run(unsigned n, int method, int indexed, int rounds)
{
   const unsigned h = n / WIDTH;
   struct vertex *v = calloc(n + 1, sizeof(*v));
   uint32_t *idx = indexed ? malloc(n * 4) : NULL;
   uint32_t *want = malloc((size_t)n * 4 * TARGETS), *got = malloc((size_t)n * 4);
   GLuint tex[TARGETS], fbo[TARGETS], buf[2];
   unsigned bad = 0;
   for (unsigned i = 0; i < n; i++) {
      v[i] = (struct vertex){ (2 * (i % WIDTH) + 1) / (float)WIDTH - 1, (2 * (i / WIDTH) + 1) / (float)h - 1,
                              rnd() | 0xff000000, 0 };
      if (idx)
         idx[i] = i;
   }
   v[n] = (struct vertex){ 5, 5, 0, 0 };
   glGenTextures(TARGETS, tex);
   glGenFramebuffers_(TARGETS, fbo);
   for (int t = 0; t < TARGETS; t++) {
      glBindTexture(GL_TEXTURE_2D, tex[t]);
      glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, WIDTH, (GLsizei)h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
      glBindFramebuffer_(GL_FRAMEBUFFER, fbo[t]);
      glFramebufferTexture2D_(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex[t], 0);
      if (glCheckFramebufferStatus_(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
         bad++;
   }
   glGenBuffers_(2, buf);
   glBindBuffer_(GL_ARRAY_BUFFER, buf[0]);
   glBufferData_(GL_ARRAY_BUFFER, (GLsizeiptr)((n + 1) * sizeof(*v)), v, GL_STATIC_DRAW);
   glVertexAttribPointer_(0, 2, GL_FLOAT, GL_FALSE, sizeof(*v), (void *)0);
   glVertexAttribPointer_(1, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(*v), (void *)8);
   if (idx) {
      glBindBuffer_(GL_ELEMENT_ARRAY_BUFFER, buf[1]);
      glBufferData_(GL_ELEMENT_ARRAY_BUFFER, (GLsizeiptr)(n * 4), idx, GL_STATIC_DRAW);
   }
   glViewport(0, 0, WIDTH, (GLsizei)h);
   LARGE_INTEGER f, a, b;
   double ms = 0;
   QueryPerformanceFrequency(&f);
   for (int r = 0; r < rounds && !bad; r++) {
      QueryPerformanceCounter(&a);
      for (int t = 0; t < TARGETS; t++) {
         glBindFramebuffer_(GL_FRAMEBUFFER, fbo[t]);
         glClear(GL_COLOR_BUFFER_BIT);
         if (!change(v, idx, n, method)) { bad++; break; }
         draw(idx, 0, n / 2);
         expect(want + (size_t)n * t, v, idx, 0, n / 2);
         if (!change(v, idx, n, method)) { bad++; break; }
         draw(idx, n / 2, n / 2);
         expect(want + (size_t)n * t, v, idx, n / 2, n);
      }
      glFinish();
      QueryPerformanceCounter(&b);
      ms += (b.QuadPart - a.QuadPart) * 1000.0 / f.QuadPart;
      for (int t = 0; t < TARGETS; t++) {
         glBindFramebuffer_(GL_FRAMEBUFFER, fbo[t]);
         glReadPixels(0, 0, WIDTH, (GLsizei)h, GL_RGBA, GL_UNSIGNED_BYTE, got);
         for (unsigned i = 0; i < n; i++) {
            if (got[i] == want[(size_t)n * t + i])
               continue;
            if (!bad++)
               printf("  round %d target %d vertex %u: 0x%08x, not 0x%08x\n", r, t, i, got[i], want[(size_t)n * t + i]);
         }
      }
   }
   GLenum err = glGetError();
   static const char *const names[METHODS] = { "map", "maprange", "subdata" };
   printf("%s %5u KiB %-8s %-7s %.3f ms per target, wrong pixels %u, GL error 0x%x\n", bad || err ? "FAIL" : "PASS",
          (unsigned)(n * sizeof(*v) / 1024), names[method], indexed ? "indexed" : "arrays",
          ms / rounds / TARGETS, bad, err);
   fflush(stdout);
   glBindFramebuffer_(GL_FRAMEBUFFER, 0);
   glBindBuffer_(GL_ELEMENT_ARRAY_BUFFER, 0);
   glDeleteBuffers_(2, buf);
   glDeleteTextures(TARGETS, tex);
   free(v); free(idx); free(want); free(got);
   return bad + (err != 0);
}

int main(int argc, char **argv)
{
   const int rounds = argc > 1 ? atoi(argv[1]) : 6;
   WNDCLASSA wc = { .style = CS_OWNDC, .lpfnWndProc = DefWindowProcA, .lpszClassName = "vbpartial" };
   RegisterClassA(&wc);
   HWND w = CreateWindowA("vbpartial", "vbpartial", WS_OVERLAPPEDWINDOW, 0, 0, 320, 240, NULL, NULL, NULL, NULL);
   HDC dc = GetDC(w);
   PIXELFORMATDESCRIPTOR pfd = { .nSize = sizeof(pfd), .nVersion = 1, .iPixelType = PFD_TYPE_RGBA, .cColorBits = 32,
      .dwFlags = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER };
   SetPixelFormat(dc, ChoosePixelFormat(dc, &pfd), &pfd);
   HGLRC rc = wglCreateContext(dc);
   if (!rc || !wglMakeCurrent(dc, rc) || !load())
      return 2;
   printf("%s, %s\n", glGetString(GL_RENDERER), glGetString(GL_VERSION));
   static const char *vs = "#version 120\nattribute vec2 p; attribute vec4 c; varying vec4 o;\n"
                           "void main() { gl_Position = vec4(p, 0.0, 1.0); gl_PointSize = 1.0; o = c; }";
   static const char *fs = "#version 120\nvarying vec4 o; void main() { gl_FragColor = o; }";
   GLuint prog = glCreateProgram_(), sh[2] = { glCreateShader_(GL_VERTEX_SHADER), glCreateShader_(GL_FRAGMENT_SHADER) };
   glShaderSource_(sh[0], 1, &vs, NULL);
   glShaderSource_(sh[1], 1, &fs, NULL);
   for (int i = 0; i < 2; i++) {
      glCompileShader_(sh[i]);
      glAttachShader_(prog, sh[i]);
   }
   glBindAttribLocation_(prog, 0, "p");
   glBindAttribLocation_(prog, 1, "c");
   glLinkProgram_(prog);
   GLint ok = 0;
   glGetProgramiv_(prog, GL_LINK_STATUS, &ok);
   if (!ok)
      return 3;
   glUseProgram_(prog);
   glEnableVertexAttribArray_(0);
   glEnableVertexAttribArray_(1);
   glDisable(GL_BLEND);
   glDisable(GL_DITHER);
   unsigned sizes[16] = { 3072, 8192, 32768, 65280, 131072 }, size_count = 5; /* 48 KiB to 2 MiB */
   if (argc > 2) {
      for (size_count = 0; size_count < 16 && (int)size_count + 2 < argc; size_count++)
         sizes[size_count] = (unsigned)atoi(argv[size_count + 2]) * 64 / WIDTH * WIDTH;
   }
   unsigned fail = 0, count = 0;
   for (unsigned s = 0; s < size_count; s++) {
      for (int m = 0; m < METHODS; m++) {
         for (int i = 0; i < 2; i++, count++)
            fail += run(sizes[s], m, i, rounds) != 0;
      }
   }
   printf("%u of %u passed\n", count - fail, count);
   return fail != 0;
}
