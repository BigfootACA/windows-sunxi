/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * g1-gl46-test.c — OpenGL 4.x capabilities & real GPU verification test (#65)
 * Verifies:
 *   G0: Extension & limit probe (ARB_compute_shader, ARB_ES3_1_compatibility,
 *       NV_texture_barrier, ARB_conditional_render_inverted,
 *       ARB_shader_texture_image_samples, ARB_polygon_offset_clamp,
 *       ARB_derivative_control, ARB_shader_group_vote, ARB_gl_spirv,
 *       ARB_shader_precision, MAX_COMPUTE_WORK_GROUP_INVOCATIONS >= 1024,
 *       MAX_COMPUTE_SHARED_MEMORY_SIZE >= 32768)
 *   G1: GL Compute Shader (local_size_x = 64) -> SSBO readback
 *   G2: GL Compute Shader (local_size_x = 512 + shared[512] + barrier()) -> coarsening check
 *   G3: GL Compute Shader (local_size_x = 1024 + shared[1024] + barrier()) -> 1024-thread check
 *   G4: GL Compute Shader imageStore (RGBA8 image2D) -> glGetTexImage readback
 *   G5: GL_NV_texture_barrier feedback draw (pass 1 -> glTextureBarrier -> pass 2 reads pass 1)
 *   G6: GL_ARB_shader_texture_image_samples (textureSamples) +
 *       GL_ARB_derivative_control (dFdxFine/dFdyFine) +
 *       GL_ARB_shader_group_vote (anyInvocationARB/allInvocationsARB) -> pixel readback
 *   G7: GL_ARB_conditional_render_inverted (GL_QUERY_WAIT_INVERTED) +
 *       GL_ARB_polygon_offset_clamp (glPolygonOffsetClamp) -> pixel readback
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <GL/gl.h>
#include <GL/glext.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>

#define LOAD_GL(type, name) \
    static type p_##name = NULL; \
    if (!p_##name) p_##name = (type)wglGetProcAddress(#name)

typedef const GLubyte *(APIENTRY *PFN_glGetStringi)(GLenum, GLuint);
typedef void (APIENTRY *PFN_glGetIntegeri_v)(GLenum, GLuint, GLint *);

static int g_pass = 0, g_fail = 0;

static int has_ext(PFN_glGetStringi pGetStringi, const char *target) {
    GLint n = 0;
    glGetIntegerv(GL_NUM_EXTENSIONS, &n);
    if (pGetStringi && n > 0) {
        for (GLint i = 0; i < n; i++) {
            const char *s = (const char *)pGetStringi(GL_EXTENSIONS, (GLuint)i);
            if (s && strcmp(s, target) == 0)
                return 1;
        }
        return 0;
    }
    const char *all = (const char *)glGetString(GL_EXTENSIONS);
    return all && strstr(all, target) != NULL;
}

static GLuint compile_shader(GLenum stage, const char *src, const char *tag) {
    LOAD_GL(PFNGLCREATESHADERPROC, glCreateShader);
    LOAD_GL(PFNGLSHADERSOURCEPROC, glShaderSource);
    LOAD_GL(PFNGLCOMPILESHADERPROC, glCompileShader);
    LOAD_GL(PFNGLGETSHADERIVPROC, glGetShaderiv);
    LOAD_GL(PFNGLGETSHADERINFOLOGPROC, glGetShaderInfoLog);

    GLuint sh = p_glCreateShader(stage);
    p_glShaderSource(sh, 1, &src, NULL);
    p_glCompileShader(sh);
    GLint ok = 0;
    p_glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[1024] = {0};
        p_glGetShaderInfoLog(sh, sizeof(log) - 1, NULL, log);
        printf("  [%s] shader compile failed: %s\n", tag, log);
        return 0;
    }
    return sh;
}

static GLuint link_program(GLuint s1, GLuint s2, const char *tag) {
    LOAD_GL(PFNGLCREATEPROGRAMPROC, glCreateProgram);
    LOAD_GL(PFNGLATTACHSHADERPROC, glAttachShader);
    LOAD_GL(PFNGLLINKPROGRAMPROC, glLinkProgram);
    LOAD_GL(PFNGLGETPROGRAMIVPROC, glGetProgramiv);
    LOAD_GL(PFNGLGETPROGRAMINFOLOGPROC, glGetProgramInfoLog);
    LOAD_GL(PFNGLDELETESHADERPROC, glDeleteShader);

    GLuint prog = p_glCreateProgram();
    if (s1) p_glAttachShader(prog, s1);
    if (s2) p_glAttachShader(prog, s2);
    p_glLinkProgram(prog);
    if (s1) p_glDeleteShader(s1);
    if (s2) p_glDeleteShader(s2);
    GLint ok = 0;
    p_glGetProgramiv(prog, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[1024] = {0};
        p_glGetProgramInfoLog(prog, sizeof(log) - 1, NULL, log);
        printf("  [%s] program link failed: %s\n", tag, log);
        return 0;
    }
    return prog;
}

static int run_compute_shared_test(const char *tag, unsigned wg_size, unsigned groups) {
    LOAD_GL(PFNGLUSEPROGRAMPROC, glUseProgram);
    LOAD_GL(PFNGLDELETEPROGRAMPROC, glDeleteProgram);
    LOAD_GL(PFNGLGENBUFFERSPROC, glGenBuffers);
    LOAD_GL(PFNGLDELETEBUFFERSPROC, glDeleteBuffers);
    LOAD_GL(PFNGLBINDBUFFERPROC, glBindBuffer);
    LOAD_GL(PFNGLBUFFERDATAPROC, glBufferData);
    LOAD_GL(PFNGLBINDBUFFERBASEPROC, glBindBufferBase);
    LOAD_GL(PFNGLDISPATCHCOMPUTEPROC, glDispatchCompute);
    LOAD_GL(PFNGLMEMORYBARRIERPROC, glMemoryBarrier);
    LOAD_GL(PFNGLGETBUFFERSUBDATAPROC, glGetBufferSubData);

    char src[1024];
    snprintf(src, sizeof(src),
        "#version 400\n"
        "#extension GL_ARB_compute_shader : require\n"
        "#extension GL_ARB_shader_storage_buffer_object : require\n"
        "layout(local_size_x = %u, local_size_y = 1, local_size_z = 1) in;\n"
        "layout(std430, binding = 0) buffer OutBuf { uint out_data[]; };\n"
        "shared uint sdata[%u];\n"
        "void main() {\n"
        "    uint lid = gl_LocalInvocationID.x;\n"
        "    uint gid = gl_WorkGroupID.x;\n"
        "    sdata[lid] = gid * 10000u + lid * 3u + 11u;\n"
        "    barrier();\n"
        "    uint rev = (%uu - 1u) - lid;\n"
        "    out_data[gid * %uu + lid] = sdata[rev] ^ 0x5Au;\n"
        "}\n", wg_size, wg_size, wg_size, wg_size);

    GLuint sh = compile_shader(GL_COMPUTE_SHADER, src, tag);
    if (!sh) return 0;
    GLuint prog = link_program(sh, 0, tag);
    if (!prog) return 0;

    unsigned total = wg_size * groups;
    uint32_t *buf = (uint32_t *)calloc(total, sizeof(uint32_t));
    GLuint ssbo = 0;
    p_glGenBuffers(1, &ssbo);
    p_glBindBuffer(GL_SHADER_STORAGE_BUFFER, ssbo);
    p_glBufferData(GL_SHADER_STORAGE_BUFFER, total * sizeof(uint32_t), buf, GL_DYNAMIC_READ);
    p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, ssbo);

    p_glUseProgram(prog);
    p_glDispatchCompute(groups, 1, 1);
    p_glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT | GL_BUFFER_UPDATE_BARRIER_BIT);
    glFinish();

    p_glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, total * sizeof(uint32_t), buf);
    unsigned mismatches = 0;
    for (unsigned g = 0; g < groups; g++) {
        for (unsigned l = 0; l < wg_size; l++) {
            unsigned rev = (wg_size - 1u) - l;
            uint32_t want = (g * 10000u + rev * 3u + 11u) ^ 0x5Au;
            uint32_t got = buf[g * wg_size + l];
            if (got != want) {
                if (mismatches < 4)
                    printf("  [%s] mismatch idx=%u: got=0x%x want=0x%x\n", tag, g * wg_size + l, got, want);
                mismatches++;
            }
        }
    }
    p_glDeleteBuffers(1, &ssbo);
    p_glDeleteProgram(prog);
    free(buf);
    printf("  [%s] wg=%u groups=%u total=%u mismatches=%u\n", tag, wg_size, groups, total, mismatches);
    return mismatches == 0;
}

static int run_image_store_test(void) {
    LOAD_GL(PFNGLUSEPROGRAMPROC, glUseProgram);
    LOAD_GL(PFNGLDELETEPROGRAMPROC, glDeleteProgram);
    LOAD_GL(PFNGLTEXSTORAGE2DPROC, glTexStorage2D);
    LOAD_GL(PFNGLBINDIMAGETEXTUREPROC, glBindImageTexture);
    LOAD_GL(PFNGLDISPATCHCOMPUTEPROC, glDispatchCompute);
    LOAD_GL(PFNGLMEMORYBARRIERPROC, glMemoryBarrier);

    const char *src =
        "#version 400\n"
        "#extension GL_ARB_compute_shader : require\n"
        "#extension GL_ARB_shader_image_load_store : require\n"
        "#extension GL_ARB_shading_language_420pack : require\n"
        "layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;\n"
        "layout(rgba8, binding = 0) writeonly uniform image2D dstImg;\n"
        "void main() {\n"
        "    ivec2 p = ivec2(gl_GlobalInvocationID.xy);\n"
        "    vec4 c = vec4(float(p.x) / 31.0, float(p.y) / 31.0, 0.5, 1.0);\n"
        "    imageStore(dstImg, p, c);\n"
        "}\n";
    GLuint sh = compile_shader(GL_COMPUTE_SHADER, src, "G4");
    if (!sh) return 0;
    GLuint prog = link_program(sh, 0, "G4");
    if (!prog) return 0;

    GLuint tex = 0;
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    p_glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, 32, 32);
    p_glBindImageTexture(0, tex, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_RGBA8);

    p_glUseProgram(prog);
    p_glDispatchCompute(4, 4, 1);
    p_glMemoryBarrier(GL_SHADER_IMAGE_ACCESS_BARRIER_BIT | GL_TEXTURE_UPDATE_BARRIER_BIT);
    glFinish();

    uint8_t px[32 * 32 * 4] = {0};
    glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, px);
    uint8_t *corner = &px[(31 * 32 + 31) * 4];
    uint8_t *origin = &px[0];
    int ok = (origin[0] <= 2 && origin[1] <= 2 && origin[2] >= 125 && origin[2] <= 130 && origin[3] == 255) &&
             (corner[0] >= 253 && corner[1] >= 253 && corner[2] >= 125 && corner[2] <= 130 && corner[3] == 255);
    printf("  [G4] origin=(%u,%u,%u,%u) corner=(%u,%u,%u,%u)\n",
           origin[0], origin[1], origin[2], origin[3],
           corner[0], corner[1], corner[2], corner[3]);
    glDeleteTextures(1, &tex);
    p_glDeleteProgram(prog);
    return ok;
}

static int run_texture_barrier_test(void) {
    LOAD_GL(PFNGLUSEPROGRAMPROC, glUseProgram);
    LOAD_GL(PFNGLDELETEPROGRAMPROC, glDeleteProgram);
    LOAD_GL(PFNGLGENFRAMEBUFFERSPROC, glGenFramebuffers);
    LOAD_GL(PFNGLDELETEFRAMEBUFFERSPROC, glDeleteFramebuffers);
    LOAD_GL(PFNGLBINDFRAMEBUFFERPROC, glBindFramebuffer);
    LOAD_GL(PFNGLFRAMEBUFFERTEXTURE2DPROC, glFramebufferTexture2D);
    LOAD_GL(PFNGLTEXTUREBARRIERPROC, glTextureBarrier);
    LOAD_GL(PFNGLUNIFORM1IPROC, glUniform1i);
    LOAD_GL(PFNGLGETUNIFORMLOCATIONPROC, glGetUniformLocation);

    if (!p_glTextureBarrier) {
        p_glTextureBarrier = (PFNGLTEXTUREBARRIERPROC)wglGetProcAddress("glTextureBarrierNV");
    }
    if (!p_glTextureBarrier) {
        printf("  [G5] glTextureBarrier/NV missing\n");
        return 0;
    }

    const char *vs_src =
        "#version 400\n"
        "void main() {\n"
        "    vec2 p[3] = vec2[3](vec2(-1.0, -1.0), vec2(3.0, -1.0), vec2(-1.0, 3.0));\n"
        "    gl_Position = vec4(p[gl_VertexID], 0.0, 1.0);\n"
        "}\n";
    const char *fs_src =
        "#version 400\n"
        "uniform sampler2D uTex;\n"
        "uniform int uPass;\n"
        "out vec4 oColor;\n"
        "void main() {\n"
        "    if (uPass == 0) oColor = vec4(0.25, 0.50, 0.125, 1.0);\n"
        "    else {\n"
        "        vec4 prev = texelFetch(uTex, ivec2(gl_FragCoord.xy), 0);\n"
        "        oColor = vec4(prev.r + 0.50, prev.g - 0.25, prev.b + 0.50, 1.0);\n"
        "    }\n"
        "}\n";
    GLuint vs = compile_shader(GL_VERTEX_SHADER, vs_src, "G5-vs");
    GLuint fs = compile_shader(GL_FRAGMENT_SHADER, fs_src, "G5-fs");
    if (!vs || !fs) return 0;
    GLuint prog = link_program(vs, fs, "G5");
    if (!prog) return 0;

    GLuint tex = 0, fbo = 0;
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 32, 32, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);

    p_glGenFramebuffers(1, &fbo);
    p_glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
    glViewport(0, 0, 32, 32);

    p_glUseProgram(prog);
    p_glUniform1i(p_glGetUniformLocation(prog, "uTex"), 0);
    p_glUniform1i(p_glGetUniformLocation(prog, "uPass"), 0);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    p_glTextureBarrier();
    p_glUniform1i(p_glGetUniformLocation(prog, "uPass"), 1);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    glFinish();

    uint8_t px[4] = {0};
    glReadPixels(16, 16, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
    int ok = (px[0] >= 188 && px[0] <= 194) &&
             (px[1] >= 61 && px[1] <= 67) &&
             (px[2] >= 156 && px[2] <= 163) &&
             (px[3] == 255);
    printf("  [G5] feedback px=(%u,%u,%u,%u) expected~(191,64,159,255)\n",
           px[0], px[1], px[2], px[3]);

    p_glBindFramebuffer(GL_FRAMEBUFFER, 0);
    p_glDeleteFramebuffers(1, &fbo);
    glDeleteTextures(1, &tex);
    p_glDeleteProgram(prog);
    return ok;
}

static int run_samples_deriv_vote_test(void) {
    LOAD_GL(PFNGLUSEPROGRAMPROC, glUseProgram);
    LOAD_GL(PFNGLDELETEPROGRAMPROC, glDeleteProgram);
    LOAD_GL(PFNGLGENFRAMEBUFFERSPROC, glGenFramebuffers);
    LOAD_GL(PFNGLDELETEFRAMEBUFFERSPROC, glDeleteFramebuffers);
    LOAD_GL(PFNGLBINDFRAMEBUFFERPROC, glBindFramebuffer);
    LOAD_GL(PFNGLFRAMEBUFFERTEXTURE2DPROC, glFramebufferTexture2D);
    LOAD_GL(PFNGLTEXIMAGE2DMULTISAMPLEPROC, glTexImage2DMultisample);
    LOAD_GL(PFNGLUNIFORM1IPROC, glUniform1i);
    LOAD_GL(PFNGLGETUNIFORMLOCATIONPROC, glGetUniformLocation);

    const char *vs_src =
        "#version 400\n"
        "void main() {\n"
        "    vec2 p[3] = vec2[3](vec2(-1.0, -1.0), vec2(3.0, -1.0), vec2(-1.0, 3.0));\n"
        "    gl_Position = vec4(p[gl_VertexID], 0.0, 1.0);\n"
        "}\n";
    const char *fs_src =
        "#version 400\n"
        "#extension GL_ARB_shader_texture_image_samples : require\n"
        "#extension GL_ARB_derivative_control : require\n"
        "#extension GL_ARB_shader_group_vote : require\n"
        "uniform sampler2DMS uMsTex;\n"
        "out vec4 oColor;\n"
        "void main() {\n"
        "    int s = textureSamples(uMsTex);\n"
        "    float dx = dFdxFine(gl_FragCoord.x);\n"
        "    float dy = dFdyFine(gl_FragCoord.y);\n"
        "    bool v = anyInvocationARB(s == 4) && allInvocationsARB(dx > 0.5 && dy > 0.5);\n"
        "    oColor = vec4(float(s) / 4.0, clamp(dx, 0.0, 1.0), v ? 1.0 : 0.0, 1.0);\n"
        "}\n";
    GLuint vs = compile_shader(GL_VERTEX_SHADER, vs_src, "G6-vs");
    GLuint fs = compile_shader(GL_FRAGMENT_SHADER, fs_src, "G6-fs");
    if (!vs || !fs) return 0;
    GLuint prog = link_program(vs, fs, "G6");
    if (!prog) return 0;

    GLuint msTex = 0, outTex = 0, fbo = 0;
    glGenTextures(1, &msTex);
    glBindTexture(GL_TEXTURE_2D_MULTISAMPLE, msTex);
    p_glTexImage2DMultisample(GL_TEXTURE_2D_MULTISAMPLE, 4, GL_RGBA8, 16, 16, GL_TRUE);

    glGenTextures(1, &outTex);
    glBindTexture(GL_TEXTURE_2D, outTex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 32, 32, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);

    p_glGenFramebuffers(1, &fbo);
    p_glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, outTex, 0);
    glViewport(0, 0, 32, 32);

    p_glUseProgram(prog);
    p_glUniform1i(p_glGetUniformLocation(prog, "uMsTex"), 0);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    glFinish();

    uint8_t px[4] = {0};
    glReadPixels(16, 16, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
    int ok = (px[0] == 255 && px[1] == 255 && px[2] == 255 && px[3] == 255);
    printf("  [G6] samples+dFdxFine+vote px=(%u,%u,%u,%u) expected=(255,255,255,255)\n",
           px[0], px[1], px[2], px[3]);

    p_glBindFramebuffer(GL_FRAMEBUFFER, 0);
    p_glDeleteFramebuffers(1, &fbo);
    glDeleteTextures(1, &outTex);
    glDeleteTextures(1, &msTex);
    p_glDeleteProgram(prog);
    return ok;
}

static int run_cond_inv_and_clamp_test(void) {
    LOAD_GL(PFNGLUSEPROGRAMPROC, glUseProgram);
    LOAD_GL(PFNGLDELETEPROGRAMPROC, glDeleteProgram);
    LOAD_GL(PFNGLGENFRAMEBUFFERSPROC, glGenFramebuffers);
    LOAD_GL(PFNGLDELETEFRAMEBUFFERSPROC, glDeleteFramebuffers);
    LOAD_GL(PFNGLBINDFRAMEBUFFERPROC, glBindFramebuffer);
    LOAD_GL(PFNGLFRAMEBUFFERTEXTURE2DPROC, glFramebufferTexture2D);
    LOAD_GL(PFNGLGENQUERIESPROC, glGenQueries);
    LOAD_GL(PFNGLDELETEQUERIESPROC, glDeleteQueries);
    LOAD_GL(PFNGLBEGINQUERYPROC, glBeginQuery);
    LOAD_GL(PFNGLENDQUERYPROC, glEndQuery);
    LOAD_GL(PFNGLBEGINCONDITIONALRENDERPROC, glBeginConditionalRender);
    LOAD_GL(PFNGLENDCONDITIONALRENDERPROC, glEndConditionalRender);
    LOAD_GL(PFNGLPOLYGONOFFSETCLAMPPROC, glPolygonOffsetClamp);
    LOAD_GL(PFNGLUNIFORM4FPROC, glUniform4f);
    LOAD_GL(PFNGLGETUNIFORMLOCATIONPROC, glGetUniformLocation);

    if (!p_glPolygonOffsetClamp)
        p_glPolygonOffsetClamp = (PFNGLPOLYGONOFFSETCLAMPPROC)wglGetProcAddress("glPolygonOffsetClampEXT");
    if (!p_glBeginConditionalRender || !p_glPolygonOffsetClamp) {
        printf("  [G7] entry points missing\n");
        return 0;
    }

    const char *vs_src =
        "#version 400\n"
        "void main() {\n"
        "    vec2 p[3] = vec2[3](vec2(-1.0, -1.0), vec2(3.0, -1.0), vec2(-1.0, 3.0));\n"
        "    gl_Position = vec4(p[gl_VertexID], 0.0, 1.0);\n"
        "}\n";
    const char *fs_src =
        "#version 400\n"
        "uniform vec4 uColor;\n"
        "out vec4 oColor;\n"
        "void main() { oColor = uColor; }\n";
    GLuint vs = compile_shader(GL_VERTEX_SHADER, vs_src, "G7-vs");
    GLuint fs = compile_shader(GL_FRAGMENT_SHADER, fs_src, "G7-fs");
    if (!vs || !fs) return 0;
    GLuint prog = link_program(vs, fs, "G7");
    if (!prog) return 0;

    GLuint tex = 0, fbo = 0, q0 = 0, q1 = 0;
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 32, 32, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);

    p_glGenFramebuffers(1, &fbo);
    p_glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
    glViewport(0, 0, 32, 32);

    p_glGenQueries(1, &q0);
    p_glGenQueries(1, &q1);

    /* q0: empty draw -> 0 samples passed */
    p_glBeginQuery(GL_SAMPLES_PASSED, q0);
    p_glEndQuery(GL_SAMPLES_PASSED);

    /* q1: fullscreen draw -> >0 samples passed */
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    p_glUseProgram(prog);
    GLint uCol = p_glGetUniformLocation(prog, "uColor");
    p_glBeginQuery(GL_SAMPLES_PASSED, q1);
    p_glUniform4f(uCol, 0.1f, 0.1f, 0.1f, 1.0f);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    p_glEndQuery(GL_SAMPLES_PASSED);

    /* Test polygonOffsetClamp call + inverted conditional render:
     * q0 == 0 -> GL_QUERY_WAIT_INVERTED MUST EXECUTE (draws green)
     * q1 >  0 -> GL_QUERY_WAIT_INVERTED MUST SKIP (must NOT overwrite with red) */
    glEnable(GL_POLYGON_OFFSET_FILL);
    p_glPolygonOffsetClamp(1.0f, 2.0f, 0.01f);
    GLenum errClamp = glGetError();

    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);

    p_glBeginConditionalRender(q0, GL_QUERY_WAIT_INVERTED);
    p_glUniform4f(uCol, 0.0f, 1.0f, 0.0f, 1.0f);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    p_glEndConditionalRender();

    p_glBeginConditionalRender(q1, GL_QUERY_WAIT_INVERTED);
    p_glUniform4f(uCol, 1.0f, 0.0f, 0.0f, 1.0f);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    p_glEndConditionalRender();

    glDisable(GL_POLYGON_OFFSET_FILL);
    glFinish();

    uint8_t px[4] = {0};
    glReadPixels(16, 16, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
    int ok = (errClamp == GL_NO_ERROR && px[0] == 0 && px[1] == 255 && px[2] == 0 && px[3] == 255);
    printf("  [G7] clampErr=0x%x invCond px=(%u,%u,%u,%u) expected=(0,255,0,255)\n",
           errClamp, px[0], px[1], px[2], px[3]);

    p_glDeleteQueries(1, &q0);
    p_glDeleteQueries(1, &q1);
    p_glBindFramebuffer(GL_FRAMEBUFFER, 0);
    p_glDeleteFramebuffers(1, &fbo);
    glDeleteTextures(1, &tex);
    p_glDeleteProgram(prog);
    return ok;
}

int main(void) {
    WNDCLASSA wc = {0};
    wc.lpfnWndProc = DefWindowProcA;
    wc.hInstance = GetModuleHandleA(NULL);
    wc.lpszClassName = "SunxiGL46Test";
    RegisterClassA(&wc);
    HWND hwnd = CreateWindowA(wc.lpszClassName, "GL46", WS_OVERLAPPEDWINDOW,
                              0, 0, 64, 64, NULL, NULL, wc.hInstance, NULL);
    HDC hdc = GetDC(hwnd);
    PIXELFORMATDESCRIPTOR pfd = { sizeof(pfd), 1,
        PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER,
        PFD_TYPE_RGBA, 32, 0,0,0,0,0,0, 8,0, 0,0,0,0,0, 24, 8, 0,
        PFD_MAIN_PLANE, 0, 0, 0, 0 };
    int pf = ChoosePixelFormat(hdc, &pfd);
    SetPixelFormat(hdc, pf, &pfd);
    HGLRC rc = wglCreateContext(hdc);
    if (!rc || !wglMakeCurrent(hdc, rc)) {
        printf("FAIL: wglCreateContext/wglMakeCurrent failed\n");
        return 1;
    }

    printf("ARCH: %u-bit  VENDOR: %s\n", (unsigned)(sizeof(void *) * 8), (const char *)glGetString(GL_VENDOR));
    printf("RENDERER: %s\n", (const char *)glGetString(GL_RENDERER));
    printf("VERSION: %s  GLSL: %s\n", (const char *)glGetString(GL_VERSION),
           (const char *)glGetString(GL_SHADING_LANGUAGE_VERSION));

    PFN_glGetStringi pGetStringi = (PFN_glGetStringi)wglGetProcAddress("glGetStringi");
    const char *req_exts[] = {
        "GL_ARB_compute_shader",
        "GL_ARB_ES3_1_compatibility",
        "GL_NV_texture_barrier",
        "GL_ARB_conditional_render_inverted",
        "GL_ARB_shader_texture_image_samples",
        "GL_ARB_polygon_offset_clamp",
        "GL_ARB_derivative_control",
        "GL_ARB_shader_group_vote",
        "GL_ARB_gl_spirv",
        "GL_ARB_shader_precision",
    };
    int g0 = 1;
    for (size_t i = 0; i < sizeof(req_exts) / sizeof(req_exts[0]); i++) {
        int ok = has_ext(pGetStringi, req_exts[i]);
        printf("  ext %-38s = %s\n", req_exts[i], ok ? "YES" : "NO");
        if (!ok) g0 = 0;
    }
    GLint maxInv = 0, maxShmem = 0;
    glGetIntegerv(GL_MAX_COMPUTE_WORK_GROUP_INVOCATIONS, &maxInv);
    glGetIntegerv(GL_MAX_COMPUTE_SHARED_MEMORY_SIZE, &maxShmem);
    printf("  MAX_COMPUTE_WORK_GROUP_INVOCATIONS=%d  MAX_COMPUTE_SHARED_MEMORY_SIZE=%d\n",
           maxInv, maxShmem);
    if (maxInv < 1024 || maxShmem < 32768) g0 = 0;
    printf("%s: G0_Extensions_And_Limits\n", g0 ? "PASS" : "FAIL");
    if (g0) g_pass++; else g_fail++;

    int g1 = run_compute_shared_test("G1", 64, 4);
    printf("%s: G1_Compute_64_Shared_Barrier\n", g1 ? "PASS" : "FAIL");
    if (g1) g_pass++; else g_fail++;

    int g2 = run_compute_shared_test("G2", 512, 2);
    printf("%s: G2_Compute_512_Coarsened_Shared_Barrier\n", g2 ? "PASS" : "FAIL");
    if (g2) g_pass++; else g_fail++;

    int g3 = run_compute_shared_test("G3", 1024, 2);
    printf("%s: G3_Compute_1024_Coarsened_Shared_Barrier\n", g3 ? "PASS" : "FAIL");
    if (g3) g_pass++; else g_fail++;

    int g4 = run_image_store_test();
    printf("%s: G4_Compute_ImageStore_Readback\n", g4 ? "PASS" : "FAIL");
    if (g4) g_pass++; else g_fail++;

    int g5 = run_texture_barrier_test();
    printf("%s: G5_NV_Texture_Barrier_Feedback\n", g5 ? "PASS" : "FAIL");
    if (g5) g_pass++; else g_fail++;

    int g6 = run_samples_deriv_vote_test();
    printf("%s: G6_TextureSamples_FineDeriv_GroupVote\n", g6 ? "PASS" : "FAIL");
    if (g6) g_pass++; else g_fail++;

    int g7 = run_cond_inv_and_clamp_test();
    printf("%s: G7_CondRenderInverted_PolygonOffsetClamp\n", g7 ? "PASS" : "FAIL");
    if (g7) g_pass++; else g_fail++;

    printf("\nSUMMARY: %d PASS, %d FAIL\n", g_pass, g_fail);
    wglMakeCurrent(NULL, NULL);
    wglDeleteContext(rc);
    ReleaseDC(hwnd, hdc);
    DestroyWindow(hwnd);
    return g_fail ? 1 : 0;
}
