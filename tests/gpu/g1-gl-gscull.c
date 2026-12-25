/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * g1-gl-gscull.c - geometry shaders that emit only some of their primitives.
 * The same triangles are drawn with a geometry shader and with a vertex shader
 * alone; the images have to be equal. Every image has other positions and
 * colors, so that what a former draw left in the vertex store does not pass.
 *
 * Usage: g1-gl-gscull [CONDITION...], GLSL about n (the input) and t (the primitive)
 *
 *   aarch64-w64-mingw32-clang -O2 -o g1-gl-gscull.exe g1-gl-gscull.c -lopengl32 -lgdi32 -luser32
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <GL/gl.h>
#include <GL/glext.h>
#include <stdio.h>
#include <string.h>

#define FUNCS(F) F(PFNGLGENFRAMEBUFFERSPROC, glGenFramebuffers) F(PFNGLBINDFRAMEBUFFERPROC, glBindFramebuffer) \
   F(PFNGLFRAMEBUFFERTEXTURE2DPROC, glFramebufferTexture2D) F(PFNGLCREATESHADERPROC, glCreateShader) \
   F(PFNGLSHADERSOURCEPROC, glShaderSource) F(PFNGLCOMPILESHADERPROC, glCompileShader) \
   F(PFNGLGETSHADERIVPROC, glGetShaderiv) F(PFNGLGETSHADERINFOLOGPROC, glGetShaderInfoLog) \
   F(PFNGLCREATEPROGRAMPROC, glCreateProgram) F(PFNGLATTACHSHADERPROC, glAttachShader) \
   F(PFNGLLINKPROGRAMPROC, glLinkProgram) F(PFNGLGETPROGRAMIVPROC, glGetProgramiv) F(PFNGLUSEPROGRAMPROC, glUseProgram) \
   F(PFNGLGETUNIFORMLOCATIONPROC, glGetUniformLocation) F(PFNGLUNIFORM1IPROC, glUniform1i) \
   F(PFNGLGENQUERIESPROC, glGenQueries) F(PFNGLBEGINQUERYPROC, glBeginQuery) F(PFNGLENDQUERYPROC, glEndQuery) \
   F(PFNGLGETQUERYOBJECTUIVPROC, glGetQueryObjectuiv) F(PFNGLGENBUFFERSPROC, glGenBuffers) \
   F(PFNGLBINDBUFFERBASEPROC, glBindBufferBase) F(PFNGLBUFFERDATAPROC, glBufferData) F(PFNGLGETBUFFERSUBDATAPROC, glGetBufferSubData) \
   F(PFNGLBEGINTRANSFORMFEEDBACKPROC, glBeginTransformFeedback) F(PFNGLENDTRANSFORMFEEDBACKPROC, glEndTransformFeedback) \
   F(PFNGLTRANSFORMFEEDBACKVARYINGSPROC, glTransformFeedbackVaryings) \
   F(PFNGLGENVERTEXARRAYSPROC, glGenVertexArrays) F(PFNGLBINDVERTEXARRAYPROC, glBindVertexArray)
#define DECLARE(type, name) static type name##_;
FUNCS(DECLARE)

enum { SIDE = 64, FRAMES = 24 };

static GLuint shader(GLenum type, const char *source)
{
   GLuint s = glCreateShader_(type);
   GLint ok = 0;
   char log[1024] = "";
   glShaderSource_(s, 1, &source, NULL);
   glCompileShader_(s);
   glGetShaderiv_(s, GL_COMPILE_STATUS, &ok);
   if (!ok) { glGetShaderInfoLog_(s, sizeof(log), NULL, log); printf("shader: %s\n%s\n", log, source); }
   return s;
}

static GLuint program(const char *vs, const char *gs, const char *fs)
{
   GLuint p = glCreateProgram_();
   GLint ok = 0;
   glAttachShader_(p, shader(GL_VERTEX_SHADER, vs));
   if (gs) glAttachShader_(p, shader(GL_GEOMETRY_SHADER, gs));
   glAttachShader_(p, shader(GL_FRAGMENT_SHADER, fs));
   if (gs) glTransformFeedbackVaryings_(p, 1, (const char *const[]){"gl_Position"}, GL_INTERLEAVED_ATTRIBS);
   glLinkProgram_(p);
   glGetProgramiv_(p, GL_LINK_STATUS, &ok);
   if (!ok) printf("link failed\n");
   return p;
}

#define COMMON "#version 150\nuniform int frame;\n" \
   "vec4 corner(int n, int t, int k) { int c = (n * 3 + frame * 7) %% 16; vec2 p = vec2(c %% 4, c / 4) * 16.0 + vec2(k == 1, k == 2) * 14.5 + float(t) * 0.5;\n" \
   "  return vec4(p / 32.0 - 1.0, 0.5, 1.0); }\nint number(int n, int t) { return (n + t + frame * 5) %% 31; }\n"

static const char vs_input[] = "#version 150\nout int id;\nvoid main() { id = gl_VertexID; gl_Position = vec4(0); }\n";
static const char fs[] = "#version 150\nflat in int color;\nout vec4 o;\n"
   "void main() { o = vec4(float(color + 1) / 32.0, float(color & 1), float((color >> 1) & 1), 1.0); }\n";

static int inputs_drawn = 16;
static GLuint query;

static int test(const char *name, const char *condition)
{
   static unsigned char image[2][SIDE * SIDE * 4];
   char gs[2048], reference[2048];
   snprintf(gs, sizeof(gs), COMMON "layout(points) in;\nlayout(triangle_strip, max_vertices = 9) out;\nin int id[];\nflat out int color;\n"
      "void main() { int n = id[0]; for (int t = 0; t < 3; ++t) if (%s) { for (int k = 0; k < 3; ++k) { gl_Position = corner(n, t, k); color = number(n, t); EmitVertex(); } EndPrimitive(); } }\n", condition);
   snprintf(reference, sizeof(reference), COMMON "flat out int color;\n"
      "void main() { int n = gl_VertexID / 9, t = gl_VertexID / 3 %% 3; color = number(n, t); gl_Position = (%s) ? corner(n, t, gl_VertexID %% 3) : vec4(0); }\n", condition);
   const GLuint programs[2] = {program(vs_input, gs, fs), program(reference, NULL, fs)};
   int total = 0, frames = 0, strange = 0, inputs[16] = {0};
   for (int f = 0; f < FRAMES; ++f) {
      for (int i = 0; i < 2; ++i) {
         glClear(GL_COLOR_BUFFER_BIT);
         glUseProgram_(programs[i]);
         glUniform1i_(glGetUniformLocation_(programs[i], "frame"), f);
         glDrawArrays(i ? GL_TRIANGLES : GL_POINTS, 0, i ? inputs_drawn * 9 : inputs_drawn);
         glReadPixels(0, 0, SIDE, SIDE, GL_RGBA, GL_UNSIGNED_BYTE, image[i]);
      }
      /* What the shader puts out, seen or not: every captured vertex has the depth 0.5 and w 1. */
      static float captured[16 * 9 * 4 + 64][4];
      GLuint written = 0;
      memset(captured, 0, sizeof(captured));
      glBufferData_(GL_TRANSFORM_FEEDBACK_BUFFER, sizeof(captured), captured, GL_DYNAMIC_READ);
      glUseProgram_(programs[0]);
      glBeginQuery_(GL_TRANSFORM_FEEDBACK_PRIMITIVES_WRITTEN, query);
      glBeginTransformFeedback_(GL_TRIANGLES);
      glDrawArrays(GL_POINTS, 0, inputs_drawn);
      glEndTransformFeedback_();
      glEndQuery_(GL_TRANSFORM_FEEDBACK_PRIMITIVES_WRITTEN);
      glGetQueryObjectuiv_(query, GL_QUERY_RESULT, &written);
      glGetBufferSubData_(GL_TRANSFORM_FEEDBACK_BUFFER, 0, sizeof(captured), captured);
      for (GLuint k = 0; k < written * 3 && k < sizeof(captured) / sizeof(captured[0]); ++k)
         strange += captured[k][2] != 0.5f || captured[k][3] != 1.0f;
      int bad = 0, drawn = 0;
      for (int k = 0; k < (int)sizeof(image[0]); k += 4) {
         const int wrong = memcmp(image[0] + k, image[1] + k, 4) != 0, cell = k / 4 % SIDE / 16 + k / 4 / SIDE / 16 * 4;
         bad += wrong;
         inputs[((cell - f * 7) & 15) * 11 % 16] += wrong;   /* 3 * 11 = 1 modulo 16 */
         drawn += image[1][k] != 0;
      }
      if (!drawn) { printf("nothing drawn by the reference\n"); bad += 1; }
      total += bad;
      frames += bad != 0;
   }
   printf("%s %-34s %d pixels in %d of %d images differ, %d strange vertices\n", total || strange ? "FAIL" : "ok  ", name, total, frames, FRAMES, strange);
   for (int i = 0; total && i < 16; ++i)
      printf("%d%s", inputs[i], i < 15 ? " " : "   (pixels for each input)\n");
   return total || strange;
}

int main(int argc, char **argv)
{
   WNDCLASSA wc = {.style = CS_OWNDC, .lpfnWndProc = DefWindowProcA, .lpszClassName = "gscull"};
   RegisterClassA(&wc);
   HWND window = CreateWindowA("gscull", "g1-gl-gscull", WS_OVERLAPPEDWINDOW, 0, 0, 64, 64, NULL, NULL, NULL, NULL);
   HDC dc = GetDC(window);
   PIXELFORMATDESCRIPTOR pfd = {sizeof(pfd), 1, PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER, PFD_TYPE_RGBA, 32};
   HGLRC context;
   if (!SetPixelFormat(dc, ChoosePixelFormat(dc, &pfd), &pfd) || !(context = wglCreateContext(dc)) || !wglMakeCurrent(dc, context)) {
      printf("no OpenGL context (%lu)\n", GetLastError());
      return 2;
   }
#define LOAD(type, name) if (!(name##_ = (type)(void *)wglGetProcAddress(#name))) { printf("missing %s\n", #name); return 2; }
   FUNCS(LOAD)
   printf("%s, %s\n", glGetString(GL_RENDERER), glGetString(GL_VERSION));
   GLuint texture, target, array, buffer;
   glGenTextures(1, &texture);
   glBindTexture(GL_TEXTURE_2D, texture);
   glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, SIDE, SIDE, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
   glGenFramebuffers_(1, &target);
   glBindFramebuffer_(GL_FRAMEBUFFER, target);
   glFramebufferTexture2D_(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture, 0);
   glGenVertexArrays_(1, &array);
   glBindVertexArray_(array);
   glViewport(0, 0, SIDE, SIDE);
   glGenQueries_(1, &query);
   glGenBuffers_(1, &buffer);
   glBindBufferBase_(GL_TRANSFORM_FEEDBACK_BUFFER, 0, buffer);
   int failed = 0;
   for (int i = 1; i < argc; ++i)
      failed += test(argv[i], argv[i]);
   if (argc > 1)
      return failed != 0;
   failed += test("all", "n < 99");
   failed += test("odd inputs", "(n & 1) == 1");
   failed += test("even inputs", "(n & 1) == 0");
   failed += test("all but input 7", "n != 7");
   failed += test("all but input 6", "n != 6");
   failed += test("as many as the input says", "t <= n % 3");
   failed += test("one input", "n == 4");
   failed += test("every other primitive", "((n + t) & 1) == 0");
   failed += test("even first, then odd", "t == (n & 1)");
   failed += test("odd first, then even", "t == 1 - (n & 1)");
   failed += test("all but one primitive of each", "t != n % 3");
   failed += test("an irregular choice", "((n * 7 + t * 5 + frame) % 11 & 2) == 0");
   failed += test("a choice of each image", "(n + frame) % 3 == 0 || t == 1 && n % 5 != frame % 5");
   inputs_drawn = 15;
   failed += test("15 inputs, all", "n < 99");
   failed += test("15 inputs, even", "(n & 1) == 0");
   failed += test("15 inputs, every other primitive", "((n + t) & 1) == 0");
   inputs_drawn = 1;
   failed += test("1 input, all", "n < 99");
   failed += test("1 input, last primitive", "t == 2");
   printf("%s: %d failed\n", failed ? "FAIL" : "PASS", failed);
   return failed != 0;
}
