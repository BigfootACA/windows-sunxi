/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * g1-vk-draw.c - Vulkan graphics pipeline test, off-screen, exact pixels.
 *
 * Draws 256x256 with dynamic rendering: indexed quads, a vertex buffer, push
 * constants, a sampled 4x4 texture, depth test, back face culling, blending
 * and a triangle; reads the picture back and compares every pixel with the
 * value computed here. A second picture has 256 draws by turns with two
 * fragment shaders that index arrays of 32 and 200 words, which the driver
 * keeps in per-instance scratch memory. Then times the CPU side of many draws
 * per submission (first argument, 20000 by default). A second argument is the
 * path of a driver library to test instead of the installed one.
 *
 * Shaders (GLSL, compiled with glslc -O --target-env=vulkan1.3):
 *   #version 450
 *   layout(location=0) in vec3 pos; layout(location=1) in vec2 uv;
 *   layout(push_constant) uniform P { vec4 tint; vec2 off; float tex; } p;
 *   layout(location=0) out vec2 vuv;
 *   void main() { vuv = uv; gl_Position = vec4(pos.xy + p.off, pos.z, 1.0); }
 *   #version 450
 *   layout(location=0) in vec2 vuv; layout(location=0) out vec4 color;
 *   layout(set=0, binding=0) uniform sampler2D t;
 *   layout(push_constant) uniform P { vec4 tint; vec2 off; float tex; } p;
 *   void main() { color = p.tex > 0.5 ? texture(t, vuv) * p.tint : p.tint; }
 *   #version 450
 *   layout(constant_id=0) const int N = 32;
 *   layout(location=0) out vec4 color;
 *   layout(push_constant) uniform P { vec4 tint; vec2 off; float tex; } p;
 *   void main() {
 *     uint x = uint(gl_FragCoord.x), y = uint(gl_FragCoord.y), id = uint(p.tint.x), a[N];
 *     for (uint i = 0u; i < N; i++) a[i] = i * 7u + x * 3u + y * 5u + id;
 *     uint k = x + y * 16u + id;
 *     for (uint i = 0u; i < N; i++) { uint j = (k * 13u + i * 5u) % N; a[j] = a[j] * 3u + a[(j + 1u) % N]; }
 *     uint s = a[k % N];
 *     color = vec4(uvec3(s, s >> 8, s >> 16) & 255u, 255u) / 255.0;
 *   }
 */
#define WIN32_LEAN_AND_MEAN
#define VK_NO_PROTOTYPES
#include <windows.h>
#include <vulkan/vulkan.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SIZE 256
static int draw_count = 20000;

static const uint32_t vert_spv[] = {
   0x07230203, 0x00010600, 0x000d000b, 0x0000002d, 0x00000000, 0x00020011, 0x00000001, 0x0006000b,
   0x00000001, 0x4c534c47, 0x6474732e, 0x3035342e, 0x00000000, 0x0003000e, 0x00000000, 0x00000001,
   0x000a000f, 0x00000000, 0x00000004, 0x6e69616d, 0x00000000, 0x00000009, 0x0000000b, 0x00000013,
   0x00000018, 0x0000001d, 0x00040047, 0x00000009, 0x0000001e, 0x00000000, 0x00040047, 0x0000000b,
   0x0000001e, 0x00000001, 0x00030047, 0x00000011, 0x00000002, 0x00050048, 0x00000011, 0x00000000,
   0x0000000b, 0x00000000, 0x00050048, 0x00000011, 0x00000001, 0x0000000b, 0x00000001, 0x00050048,
   0x00000011, 0x00000002, 0x0000000b, 0x00000003, 0x00050048, 0x00000011, 0x00000003, 0x0000000b,
   0x00000004, 0x00040047, 0x00000018, 0x0000001e, 0x00000000, 0x00030047, 0x0000001b, 0x00000002,
   0x00050048, 0x0000001b, 0x00000000, 0x00000023, 0x00000000, 0x00050048, 0x0000001b, 0x00000001,
   0x00000023, 0x00000010, 0x00050048, 0x0000001b, 0x00000002, 0x00000023, 0x00000018, 0x00020013,
   0x00000002, 0x00030021, 0x00000003, 0x00000002, 0x00030016, 0x00000006, 0x00000020, 0x00040017,
   0x00000007, 0x00000006, 0x00000002, 0x00040020, 0x00000008, 0x00000003, 0x00000007, 0x0004003b,
   0x00000008, 0x00000009, 0x00000003, 0x00040020, 0x0000000a, 0x00000001, 0x00000007, 0x0004003b,
   0x0000000a, 0x0000000b, 0x00000001, 0x00040017, 0x0000000d, 0x00000006, 0x00000004, 0x00040015,
   0x0000000e, 0x00000020, 0x00000000, 0x0004002b, 0x0000000e, 0x0000000f, 0x00000001, 0x0004001c,
   0x00000010, 0x00000006, 0x0000000f, 0x0006001e, 0x00000011, 0x0000000d, 0x00000006, 0x00000010,
   0x00000010, 0x00040020, 0x00000012, 0x00000003, 0x00000011, 0x0004003b, 0x00000012, 0x00000013,
   0x00000003, 0x00040015, 0x00000014, 0x00000020, 0x00000001, 0x0004002b, 0x00000014, 0x00000015,
   0x00000000, 0x00040017, 0x00000016, 0x00000006, 0x00000003, 0x00040020, 0x00000017, 0x00000001,
   0x00000016, 0x0004003b, 0x00000017, 0x00000018, 0x00000001, 0x0005001e, 0x0000001b, 0x0000000d,
   0x00000007, 0x00000006, 0x00040020, 0x0000001c, 0x00000009, 0x0000001b, 0x0004003b, 0x0000001c,
   0x0000001d, 0x00000009, 0x0004002b, 0x00000014, 0x0000001e, 0x00000001, 0x00040020, 0x0000001f,
   0x00000009, 0x00000007, 0x0004002b, 0x0000000e, 0x00000023, 0x00000002, 0x00040020, 0x00000024,
   0x00000001, 0x00000006, 0x0004002b, 0x00000006, 0x00000027, 0x3f800000, 0x00040020, 0x0000002b,
   0x00000003, 0x0000000d, 0x00050036, 0x00000002, 0x00000004, 0x00000000, 0x00000003, 0x000200f8,
   0x00000005, 0x0004003d, 0x00000007, 0x0000000c, 0x0000000b, 0x0003003e, 0x00000009, 0x0000000c,
   0x0004003d, 0x00000016, 0x00000019, 0x00000018, 0x0007004f, 0x00000007, 0x0000001a, 0x00000019,
   0x00000019, 0x00000000, 0x00000001, 0x00050041, 0x0000001f, 0x00000020, 0x0000001d, 0x0000001e,
   0x0004003d, 0x00000007, 0x00000021, 0x00000020, 0x00050081, 0x00000007, 0x00000022, 0x0000001a,
   0x00000021, 0x00050041, 0x00000024, 0x00000025, 0x00000018, 0x00000023, 0x0004003d, 0x00000006,
   0x00000026, 0x00000025, 0x00050051, 0x00000006, 0x00000028, 0x00000022, 0x00000000, 0x00050051,
   0x00000006, 0x00000029, 0x00000022, 0x00000001, 0x00070050, 0x0000000d, 0x0000002a, 0x00000028,
   0x00000029, 0x00000026, 0x00000027, 0x00050041, 0x0000002b, 0x0000002c, 0x00000013, 0x00000015,
   0x0003003e, 0x0000002c, 0x0000002a, 0x000100fd, 0x00010038,
};

static const uint32_t frag_spv[] = {
   0x07230203, 0x00010600, 0x000d000b, 0x0000002d, 0x00000000, 0x00020011, 0x00000001, 0x0006000b,
   0x00000001, 0x4c534c47, 0x6474732e, 0x3035342e, 0x00000000, 0x0003000e, 0x00000000, 0x00000001,
   0x0009000f, 0x00000004, 0x00000004, 0x6e69616d, 0x00000000, 0x00000009, 0x0000000d, 0x0000001d,
   0x00000020, 0x00030010, 0x00000004, 0x00000007, 0x00040047, 0x00000009, 0x0000001e, 0x00000000,
   0x00030047, 0x0000000b, 0x00000002, 0x00050048, 0x0000000b, 0x00000000, 0x00000023, 0x00000000,
   0x00050048, 0x0000000b, 0x00000001, 0x00000023, 0x00000010, 0x00050048, 0x0000000b, 0x00000002,
   0x00000023, 0x00000018, 0x00040047, 0x0000001d, 0x00000021, 0x00000000, 0x00040047, 0x0000001d,
   0x00000022, 0x00000000, 0x00040047, 0x00000020, 0x0000001e, 0x00000000, 0x00020013, 0x00000002,
   0x00030021, 0x00000003, 0x00000002, 0x00030016, 0x00000006, 0x00000020, 0x00040017, 0x00000007,
   0x00000006, 0x00000004, 0x00040020, 0x00000008, 0x00000003, 0x00000007, 0x0004003b, 0x00000008,
   0x00000009, 0x00000003, 0x00040017, 0x0000000a, 0x00000006, 0x00000002, 0x0005001e, 0x0000000b,
   0x00000007, 0x0000000a, 0x00000006, 0x00040020, 0x0000000c, 0x00000009, 0x0000000b, 0x0004003b,
   0x0000000c, 0x0000000d, 0x00000009, 0x00040015, 0x0000000e, 0x00000020, 0x00000001, 0x0004002b,
   0x0000000e, 0x0000000f, 0x00000002, 0x00040020, 0x00000010, 0x00000009, 0x00000006, 0x0004002b,
   0x00000006, 0x00000013, 0x3f000000, 0x00020014, 0x00000014, 0x00090019, 0x0000001a, 0x00000006,
   0x00000001, 0x00000000, 0x00000000, 0x00000000, 0x00000001, 0x00000000, 0x0003001b, 0x0000001b,
   0x0000001a, 0x00040020, 0x0000001c, 0x00000000, 0x0000001b, 0x0004003b, 0x0000001c, 0x0000001d,
   0x00000000, 0x00040020, 0x0000001f, 0x00000001, 0x0000000a, 0x0004003b, 0x0000001f, 0x00000020,
   0x00000001, 0x0004002b, 0x0000000e, 0x00000023, 0x00000000, 0x00040020, 0x00000024, 0x00000009,
   0x00000007, 0x00050036, 0x00000002, 0x00000004, 0x00000000, 0x00000003, 0x000200f8, 0x00000005,
   0x00050041, 0x00000010, 0x00000011, 0x0000000d, 0x0000000f, 0x0004003d, 0x00000006, 0x00000012,
   0x00000011, 0x000500ba, 0x00000014, 0x00000015, 0x00000012, 0x00000013, 0x000300f7, 0x00000019,
   0x00000000, 0x000400fa, 0x00000015, 0x00000018, 0x00000028, 0x000200f8, 0x00000018, 0x0004003d,
   0x0000001b, 0x0000001e, 0x0000001d, 0x0004003d, 0x0000000a, 0x00000021, 0x00000020, 0x00050057,
   0x00000007, 0x00000022, 0x0000001e, 0x00000021, 0x00050041, 0x00000024, 0x00000025, 0x0000000d,
   0x00000023, 0x0004003d, 0x00000007, 0x00000026, 0x00000025, 0x00050085, 0x00000007, 0x00000027,
   0x00000022, 0x00000026, 0x000200f9, 0x00000019, 0x000200f8, 0x00000028, 0x00050041, 0x00000024,
   0x00000029, 0x0000000d, 0x00000023, 0x0004003d, 0x00000007, 0x0000002a, 0x00000029, 0x000200f9,
   0x00000019, 0x000200f8, 0x00000019, 0x000700f5, 0x00000007, 0x0000002c, 0x00000027, 0x00000018,
   0x0000002a, 0x00000028, 0x0003003e, 0x00000009, 0x0000002c, 0x000100fd, 0x00010038,
};

static const uint32_t scratch_spv[] = {
   0x07230203, 0x00010600, 0x000d000b, 0x0000008e, 0x00000000, 0x00020011, 0x00000001, 0x0006000b,
   0x00000001, 0x4c534c47, 0x6474732e, 0x3035342e, 0x00000000, 0x0003000e, 0x00000000, 0x00000001,
   0x0008000f, 0x00000004, 0x00000004, 0x6e69616d, 0x00000000, 0x0000000c, 0x0000001b, 0x00000072,
   0x00030010, 0x00000004, 0x00000007, 0x00040047, 0x0000000c, 0x0000000b, 0x0000000f, 0x00030047,
   0x00000019, 0x00000002, 0x00050048, 0x00000019, 0x00000000, 0x00000023, 0x00000000, 0x00050048,
   0x00000019, 0x00000001, 0x00000023, 0x00000010, 0x00050048, 0x00000019, 0x00000002, 0x00000023,
   0x00000018, 0x00040047, 0x00000029, 0x00000001, 0x00000000, 0x00040047, 0x00000072, 0x0000001e,
   0x00000000, 0x00020013, 0x00000002, 0x00030021, 0x00000003, 0x00000002, 0x00040015, 0x00000006,
   0x00000020, 0x00000000, 0x00040020, 0x00000007, 0x00000007, 0x00000006, 0x00030016, 0x00000009,
   0x00000020, 0x00040017, 0x0000000a, 0x00000009, 0x00000004, 0x00040020, 0x0000000b, 0x00000001,
   0x0000000a, 0x0004003b, 0x0000000b, 0x0000000c, 0x00000001, 0x0004002b, 0x00000006, 0x0000000d,
   0x00000000, 0x00040020, 0x0000000e, 0x00000001, 0x00000009, 0x0004002b, 0x00000006, 0x00000013,
   0x00000001, 0x00040017, 0x00000018, 0x00000009, 0x00000002, 0x0005001e, 0x00000019, 0x0000000a,
   0x00000018, 0x00000009, 0x00040020, 0x0000001a, 0x00000009, 0x00000019, 0x0004003b, 0x0000001a,
   0x0000001b, 0x00000009, 0x00040015, 0x0000001c, 0x00000020, 0x00000001, 0x0004002b, 0x0000001c,
   0x0000001d, 0x00000000, 0x00040020, 0x0000001e, 0x00000009, 0x00000009, 0x00040032, 0x0000001c,
   0x00000029, 0x00000020, 0x00060034, 0x00000006, 0x0000002a, 0x00000080, 0x00000029, 0x0000000d,
   0x00020014, 0x0000002b, 0x0004001c, 0x0000002d, 0x00000006, 0x00000029, 0x00040020, 0x0000002e,
   0x00000007, 0x0000002d, 0x0004002b, 0x00000006, 0x00000032, 0x00000007, 0x0004002b, 0x00000006,
   0x00000035, 0x00000003, 0x0004002b, 0x00000006, 0x00000039, 0x00000005, 0x0004002b, 0x0000001c,
   0x00000040, 0x00000001, 0x0004002b, 0x00000006, 0x00000045, 0x00000010, 0x00060034, 0x00000006,
   0x00000051, 0x00000080, 0x00000029, 0x0000000d, 0x0004002b, 0x00000006, 0x00000055, 0x0000000d,
   0x00060034, 0x00000006, 0x0000005a, 0x00000080, 0x00000029, 0x0000000d, 0x00060034, 0x00000006,
   0x00000063, 0x00000080, 0x00000029, 0x0000000d, 0x00060034, 0x00000006, 0x0000006d, 0x00000080,
   0x00000029, 0x0000000d, 0x00040020, 0x00000071, 0x00000003, 0x0000000a, 0x0004003b, 0x00000071,
   0x00000072, 0x00000003, 0x0004002b, 0x0000001c, 0x00000075, 0x00000008, 0x0004002b, 0x0000001c,
   0x00000078, 0x00000010, 0x00040017, 0x0000007a, 0x00000006, 0x00000003, 0x0004002b, 0x00000006,
   0x0000007c, 0x000000ff, 0x00040017, 0x0000007f, 0x00000009, 0x00000003, 0x0004002b, 0x00000009,
   0x00000081, 0x437f0000, 0x0006002c, 0x0000007a, 0x0000008a, 0x0000007c, 0x0000007c, 0x0000007c,
   0x0004002b, 0x00000009, 0x0000008c, 0x3b808081, 0x0007002c, 0x0000000a, 0x0000008d, 0x0000008c,
   0x0000008c, 0x0000008c, 0x0000008c, 0x00050036, 0x00000002, 0x00000004, 0x00000000, 0x00000003,
   0x000200f8, 0x00000005, 0x0004003b, 0x0000002e, 0x0000002f, 0x00000007, 0x00050041, 0x0000000e,
   0x0000000f, 0x0000000c, 0x0000000d, 0x0004003d, 0x00000009, 0x00000010, 0x0000000f, 0x0004006d,
   0x00000006, 0x00000011, 0x00000010, 0x00050041, 0x0000000e, 0x00000014, 0x0000000c, 0x00000013,
   0x0004003d, 0x00000009, 0x00000015, 0x00000014, 0x0004006d, 0x00000006, 0x00000016, 0x00000015,
   0x00060041, 0x0000001e, 0x0000001f, 0x0000001b, 0x0000001d, 0x0000000d, 0x0004003d, 0x00000009,
   0x00000020, 0x0000001f, 0x0004006d, 0x00000006, 0x00000021, 0x00000020, 0x000200f9, 0x00000023,
   0x000200f8, 0x00000023, 0x000700f5, 0x00000006, 0x00000088, 0x0000000d, 0x00000005, 0x00000041,
   0x00000024, 0x000500b0, 0x0000002b, 0x0000002c, 0x00000088, 0x0000002a, 0x000400f6, 0x00000025,
   0x00000024, 0x00000000, 0x000400fa, 0x0000002c, 0x00000024, 0x00000025, 0x000200f8, 0x00000024,
   0x00050084, 0x00000006, 0x00000033, 0x00000088, 0x00000032, 0x00050084, 0x00000006, 0x00000036,
   0x00000011, 0x00000035, 0x00050080, 0x00000006, 0x00000037, 0x00000033, 0x00000036, 0x00050084,
   0x00000006, 0x0000003a, 0x00000016, 0x00000039, 0x00050080, 0x00000006, 0x0000003b, 0x00000037,
   0x0000003a, 0x00050080, 0x00000006, 0x0000003d, 0x0000003b, 0x00000021, 0x00050041, 0x00000007,
   0x0000003e, 0x0000002f, 0x00000088, 0x0003003e, 0x0000003e, 0x0000003d, 0x00050080, 0x00000006,
   0x00000041, 0x00000088, 0x00000040, 0x000200f9, 0x00000023, 0x000200f8, 0x00000025, 0x00050084,
   0x00000006, 0x00000046, 0x00000016, 0x00000045, 0x00050080, 0x00000006, 0x00000047, 0x00000011,
   0x00000046, 0x00050080, 0x00000006, 0x00000049, 0x00000047, 0x00000021, 0x000200f9, 0x0000004b,
   0x000200f8, 0x0000004b, 0x000700f5, 0x00000006, 0x00000089, 0x0000000d, 0x00000025, 0x0000006a,
   0x0000004c, 0x000500b0, 0x0000002b, 0x00000052, 0x00000089, 0x00000051, 0x000400f6, 0x0000004d,
   0x0000004c, 0x00000000, 0x000400fa, 0x00000052, 0x0000004c, 0x0000004d, 0x000200f8, 0x0000004c,
   0x00050084, 0x00000006, 0x00000056, 0x00000049, 0x00000055, 0x00050084, 0x00000006, 0x00000058,
   0x00000089, 0x00000039, 0x00050080, 0x00000006, 0x00000059, 0x00000056, 0x00000058, 0x00050089,
   0x00000006, 0x0000005b, 0x00000059, 0x0000005a, 0x00050041, 0x00000007, 0x0000005e, 0x0000002f,
   0x0000005b, 0x0004003d, 0x00000006, 0x0000005f, 0x0000005e, 0x00050084, 0x00000006, 0x00000060,
   0x0000005f, 0x00000035, 0x00050080, 0x00000006, 0x00000062, 0x0000005b, 0x00000013, 0x00050089,
   0x00000006, 0x00000064, 0x00000062, 0x00000063, 0x00050041, 0x00000007, 0x00000065, 0x0000002f,
   0x00000064, 0x0004003d, 0x00000006, 0x00000066, 0x00000065, 0x00050080, 0x00000006, 0x00000067,
   0x00000060, 0x00000066, 0x0003003e, 0x0000005e, 0x00000067, 0x00050080, 0x00000006, 0x0000006a,
   0x00000089, 0x00000040, 0x000200f9, 0x0000004b, 0x000200f8, 0x0000004d, 0x00050089, 0x00000006,
   0x0000006e, 0x00000049, 0x0000006d, 0x00050041, 0x00000007, 0x0000006f, 0x0000002f, 0x0000006e,
   0x0004003d, 0x00000006, 0x00000070, 0x0000006f, 0x000500c2, 0x00000006, 0x00000076, 0x00000070,
   0x00000075, 0x000500c2, 0x00000006, 0x00000079, 0x00000070, 0x00000078, 0x00060050, 0x0000007a,
   0x0000007b, 0x00000070, 0x00000076, 0x00000079, 0x000500c7, 0x0000007a, 0x0000007e, 0x0000007b,
   0x0000008a, 0x00040070, 0x0000007f, 0x00000080, 0x0000007e, 0x00050051, 0x00000009, 0x00000082,
   0x00000080, 0x00000000, 0x00050051, 0x00000009, 0x00000083, 0x00000080, 0x00000001, 0x00050051,
   0x00000009, 0x00000084, 0x00000080, 0x00000002, 0x00070050, 0x0000000a, 0x00000085, 0x00000082,
   0x00000083, 0x00000084, 0x00000081, 0x00050085, 0x0000000a, 0x00000087, 0x00000085, 0x0000008d,
   0x0003003e, 0x00000072, 0x00000087, 0x000100fd, 0x00010038,
};

#define FUNCS(X) \
   X(EnumeratePhysicalDevices) X(GetPhysicalDeviceProperties) X(GetPhysicalDeviceMemoryProperties) \
   X(CreateDevice) X(GetDeviceQueue) X(CreateImage) X(GetImageMemoryRequirements) X(AllocateMemory) \
   X(BindImageMemory) X(CreateImageView) X(CreateBuffer) X(GetBufferMemoryRequirements) X(BindBufferMemory) \
   X(MapMemory) X(CreateSampler) X(CreateDescriptorSetLayout) X(CreateDescriptorPool) \
   X(AllocateDescriptorSets) X(UpdateDescriptorSets) X(CreatePipelineLayout) X(CreateShaderModule) \
   X(CreateGraphicsPipelines) X(CreateCommandPool) X(AllocateCommandBuffers) X(BeginCommandBuffer) \
   X(EndCommandBuffer) X(CmdPipelineBarrier) X(CmdCopyBufferToImage) X(CmdCopyImageToBuffer) \
   X(CmdBeginRendering) X(CmdEndRendering) X(CmdBindPipeline) X(CmdBindVertexBuffers) \
   X(CmdBindIndexBuffer) X(CmdBindDescriptorSets) X(CmdPushConstants) X(CmdDrawIndexed) X(CmdDraw) \
   X(QueueSubmit) X(QueueWaitIdle) X(DeviceWaitIdle) X(DestroyDevice) X(DestroyInstance)
#define DECLARE(n) static PFN_vk##n vk##n;
FUNCS(DECLARE)

#define CHECK(call) do { VkResult r_ = (call); if (r_ != VK_SUCCESS) { \
   printf("FAIL: %s = %d (line %d)\n", #call, (int)r_, __LINE__); return 1; } } while (0)

struct vertex { float x, y, z, u, v; };
struct push { float tint[4]; float off[2]; float tex, pad; };

static VkDevice dev;
static VkPhysicalDeviceMemoryProperties mem_props;

static uint32_t mem_type(uint32_t bits, VkMemoryPropertyFlags want)
{
   for (uint32_t i = 0; i < mem_props.memoryTypeCount; i++)
      if ((bits & (1u << i)) && (mem_props.memoryTypes[i].propertyFlags & want) == want)
         return i;
   return UINT32_MAX;
}

static int make_image(VkFormat fmt, uint32_t size, VkImageUsageFlags usage, VkImageAspectFlags aspect,
                      VkImage *img, VkImageView *view)
{
   VkImageCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
      .format = fmt, .extent = { size, size, 1 }, .mipLevels = 1, .arrayLayers = 1,
      .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = usage };
   VkMemoryRequirements mr;
   VkDeviceMemory mem;
   CHECK(vkCreateImage(dev, &ci, NULL, img));
   vkGetImageMemoryRequirements(dev, *img, &mr);
   VkMemoryAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size,
      .memoryTypeIndex = mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) };
   CHECK(vkAllocateMemory(dev, &ai, NULL, &mem));
   CHECK(vkBindImageMemory(dev, *img, mem, 0));
   VkImageViewCreateInfo vi = { .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = *img,
      .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = fmt, .subresourceRange = { aspect, 0, 1, 0, 1 } };
   CHECK(vkCreateImageView(dev, &vi, NULL, view));
   return 0;
}

static int make_buffer(VkDeviceSize size, VkBufferUsageFlags usage, VkBuffer *buf, void **map)
{
   VkBufferCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size, .usage = usage };
   VkMemoryRequirements mr;
   VkDeviceMemory mem;
   CHECK(vkCreateBuffer(dev, &ci, NULL, buf));
   vkGetBufferMemoryRequirements(dev, *buf, &mr);
   VkMemoryAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size,
      .memoryTypeIndex = mem_type(mr.memoryTypeBits,
                                  VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) };
   CHECK(vkAllocateMemory(dev, &ai, NULL, &mem));
   CHECK(vkBindBufferMemory(dev, *buf, mem, 0));
   CHECK(vkMapMemory(dev, mem, 0, VK_WHOLE_SIZE, 0, map));
   return 0;
}

static void barrier(VkCommandBuffer cb, VkImage img, VkImageAspectFlags aspect, VkImageLayout from,
                    VkImageLayout to)
{
   VkImageMemoryBarrier b = { .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
      .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT, .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
      .oldLayout = from, .newLayout = to, .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = img, .subresourceRange = { aspect, 0, 1, 0, 1 } };
   vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0,
                        0, NULL, 0, NULL, 1, &b);
}

/* Quad in pixels; winding so that it faces the viewer (clockwise on screen). */
static void quad(struct vertex *v, int x0, int y0, int x1, int y1, float z)
{
   const int px[4] = { x0, x1, x1, x0 }, py[4] = { y0, y0, y1, y1 };
   for (int i = 0; i < 4; i++)
      v[i] = (struct vertex){ px[i] / 128.0f - 1.0f, py[i] / 128.0f - 1.0f, z,
                              (i == 1 || i == 2) ? 1.0f : 0.0f, i >= 2 ? 1.0f : 0.0f };
}

static void texel(int i, int j, int c[4])
{
   c[0] = i * 60 + 15; c[1] = j * 60 + 15; c[2] = ((i ^ j) & 1) * 255; c[3] = 255;
}

static int inside(int x, int y, int x0, int y0, int x1, int y1)
{
   return x >= x0 && x < x1 && y >= y0 && y < y1;
}

/* Returns 0 for the pixels on the triangle's diagonal, which no rule here fixes. */
static int expected(int x, int y, int c[4])
{
   c[0] = 10; c[1] = 20; c[2] = 30; c[3] = 255;
   if (inside(x, y, 32, 32, 224, 224))
      texel((x - 32) / 48, (y - 32) / 48, c);
   else if (inside(x, y, 0, 96, 256, 160)) {
      c[0] = 0; c[1] = 255; c[2] = 0;
   }
   if (inside(x, y, 112, 0, 144, 256)) {
      c[0] = 255; c[1] = 0; c[2] = 0;
   }
   if (inside(x, y, 64, 176, 192, 208)) {
      c[0] = c[0] / 2; c[1] = c[1] / 2; c[2] = (c[2] + 255) / 2;
   }
   if (x >= 200 && y < 56) {
      if (x - 200 == y)
         return 0;
      if (x - 200 > y) {
         c[0] = 255; c[1] = 255; c[2] = 0;
      }
   }
   return 1;
}

/* Array size of draw i of the second picture: grows once, then alternates. */
static uint32_t array_size(int i)
{
   return i >= 100 && (i & 1) ? 200 : 32;
}

/* Second picture: draw i covers cell i of a 16x16 grid. */
static int expected_scratch(int px, int py, int c[4])
{
   uint32_t x = px, y = py, id = y / 16 * 16 + x / 16, n = array_size(id), a[200];
   for (uint32_t i = 0; i < n; i++)
      a[i] = i * 7 + x * 3 + y * 5 + id;
   uint32_t k = x + y * 16 + id;
   for (uint32_t i = 0; i < n; i++) {
      uint32_t j = (k * 13 + i * 5) % n;
      a[j] = a[j] * 3 + a[(j + 1) % n];
   }
   uint32_t s = a[k % n];
   c[0] = s & 255; c[1] = (s >> 8) & 255; c[2] = (s >> 16) & 255; c[3] = 255;
   return 1;
}

static double now_ms(void)
{
   LARGE_INTEGER t, f;
   QueryPerformanceCounter(&t);
   QueryPerformanceFrequency(&f);
   return t.QuadPart * 1000.0 / f.QuadPart;
}

int main(int argc, char **argv)
{
   if (argc > 1)
      draw_count = atoi(argv[1]);
   /* A second argument names a driver library to test without installing it. */
   const char *path = argc > 2 ? argv[2] : "vulkan-1.dll";
   const char *entry = argc > 2 ? "vk_icdGetInstanceProcAddr" : "vkGetInstanceProcAddr";
   HMODULE lib = LoadLibraryA(path);
   PFN_vkGetInstanceProcAddr gipa = lib ? (PFN_vkGetInstanceProcAddr)(void *)GetProcAddress(lib, entry) : NULL;
   if (!gipa) {
      printf("FAIL: cannot use %s\n", path);
      return 1;
   }
   PFN_vkCreateInstance create = (PFN_vkCreateInstance)gipa(NULL, "vkCreateInstance");
   VkApplicationInfo app = { .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_3 };
   VkInstanceCreateInfo ici = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app };
   VkInstance inst;
   CHECK(create(&ici, NULL, &inst));
#define LOAD(n) if (!(vk##n = (PFN_vk##n)gipa(inst, "vk" #n))) { printf("FAIL: no vk" #n "\n"); return 1; }
   FUNCS(LOAD)

   uint32_t count = 1;
   VkPhysicalDevice phys;
   VkPhysicalDeviceProperties props;
   vkEnumeratePhysicalDevices(inst, &count, &phys);
   if (!count) {
      printf("FAIL: no Vulkan device\n");
      return 1;
   }
   vkGetPhysicalDeviceProperties(phys, &props);
   vkGetPhysicalDeviceMemoryProperties(phys, &mem_props);
   printf("%u-bit, %s, type %d\n", (unsigned)sizeof(void *) * 8, props.deviceName, props.deviceType);

   float prio = 1.0f;
   VkDeviceQueueCreateInfo qi = { .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1,
      .pQueuePriorities = &prio };
   VkPhysicalDeviceVulkan13Features f13 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES,
      .dynamicRendering = VK_TRUE };
   VkDeviceCreateInfo di = { .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &f13,
      .queueCreateInfoCount = 1, .pQueueCreateInfos = &qi };
   VkQueue queue;
   CHECK(vkCreateDevice(phys, &di, NULL, &dev));
   vkGetDeviceQueue(dev, 0, 0, &queue);

   VkImage color, depth, tex;
   VkImageView color_view, depth_view, tex_view;
   if (make_image(VK_FORMAT_R8G8B8A8_UNORM, SIZE, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                  VK_IMAGE_ASPECT_COLOR_BIT, &color, &color_view) ||
       make_image(VK_FORMAT_D32_SFLOAT, SIZE, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,
                  VK_IMAGE_ASPECT_DEPTH_BIT, &depth, &depth_view) ||
       make_image(VK_FORMAT_R8G8B8A8_UNORM, 4, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                  VK_IMAGE_ASPECT_COLOR_BIT, &tex, &tex_view))
      return 1;

   VkBuffer vbuf, ibuf, tbuf, rbuf;
   struct vertex *v;
   uint16_t *idx;
   uint8_t *tdata, *rdata;
   if (make_buffer(4096, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, &vbuf, (void **)&v) ||
       make_buffer(64, VK_BUFFER_USAGE_INDEX_BUFFER_BIT, &ibuf, (void **)&idx) ||
       make_buffer(64, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, &tbuf, (void **)&tdata) ||
       make_buffer(SIZE * SIZE * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, &rbuf, (void **)&rdata))
      return 1;
   for (int j = 0; j < 4; j++)
      for (int i = 0; i < 4; i++) {
         int c[4];
         texel(i, j, c);
         for (int k = 0; k < 4; k++)
            tdata[(j * 4 + i) * 4 + k] = (uint8_t)c[k];
      }
   memcpy(idx, (const uint16_t[]){ 0, 1, 2, 0, 2, 3 }, 12);
   quad(v + 0, 32, 32, 224, 224, 0.5f);   /* textured */
   quad(v + 4, 0, 96, 256, 160, 0.75f);   /* behind it */
   quad(v + 8, 112, 0, 144, 256, 0.25f);  /* in front */
   quad(v + 12, 64, 176, 192, 208, 0.1f); /* blended */
   quad(v + 16, 0, 0, 16, 16, 0.1f);      /* turned away: culled */
   struct vertex swap = v[17];
   v[17] = v[19];
   v[19] = swap;
   quad(v + 20, 200, 0, 256, 56, 0.2f);   /* first three vertices: triangle */
   quad(v + 24, 0, 0, 16, 16, 0.5f);      /* one cell of the second picture */

   VkSamplerCreateInfo si = { .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
   VkSampler sampler;
   CHECK(vkCreateSampler(dev, &si, NULL, &sampler));
   VkDescriptorSetLayoutBinding bind = { 0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL };
   VkDescriptorSetLayoutCreateInfo li = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
      .bindingCount = 1, .pBindings = &bind };
   VkDescriptorSetLayout set_layout;
   CHECK(vkCreateDescriptorSetLayout(dev, &li, NULL, &set_layout));
   VkDescriptorPoolSize ps = { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1 };
   VkDescriptorPoolCreateInfo pi = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1,
      .poolSizeCount = 1, .pPoolSizes = &ps };
   VkDescriptorPool pool;
   CHECK(vkCreateDescriptorPool(dev, &pi, NULL, &pool));
   VkDescriptorSetAllocateInfo sa = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = pool,
      .descriptorSetCount = 1, .pSetLayouts = &set_layout };
   VkDescriptorSet set;
   CHECK(vkAllocateDescriptorSets(dev, &sa, &set));
   VkDescriptorImageInfo ii = { sampler, tex_view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
   VkWriteDescriptorSet wr = { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .descriptorCount = 1,
      .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii };
   vkUpdateDescriptorSets(dev, 1, &wr, 0, NULL);

   VkPushConstantRange range = { VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(struct push) };
   VkPipelineLayoutCreateInfo pl = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
      .pSetLayouts = &set_layout, .pushConstantRangeCount = 1, .pPushConstantRanges = &range };
   VkPipelineLayout layout;
   CHECK(vkCreatePipelineLayout(dev, &pl, NULL, &layout));
   VkShaderModuleCreateInfo vm = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = sizeof(vert_spv), .pCode = vert_spv };
   VkShaderModuleCreateInfo fm = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = sizeof(frag_spv), .pCode = frag_spv };
   VkShaderModule vs, fs;
   CHECK(vkCreateShaderModule(dev, &vm, NULL, &vs));
   CHECK(vkCreateShaderModule(dev, &fm, NULL, &fs));
   VkPipelineShaderStageCreateInfo stages[2] = {
      { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vs, .pName = "main" },
      { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = fs, .pName = "main" } };
   VkVertexInputBindingDescription vb = { 0, sizeof(struct vertex), VK_VERTEX_INPUT_RATE_VERTEX };
   VkVertexInputAttributeDescription va[2] = { { 0, 0, VK_FORMAT_R32G32B32_SFLOAT, 0 }, { 1, 0, VK_FORMAT_R32G32_SFLOAT, 12 } };
   VkPipelineVertexInputStateCreateInfo vin = { .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
      .vertexBindingDescriptionCount = 1, .pVertexBindingDescriptions = &vb, .vertexAttributeDescriptionCount = 2, .pVertexAttributeDescriptions = va };
   VkPipelineInputAssemblyStateCreateInfo ia = { .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
      .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST };
   VkViewport vp = { 0, 0, SIZE, SIZE, 0, 1 };
   VkRect2D sc = { { 0, 0 }, { SIZE, SIZE } };
   VkPipelineViewportStateCreateInfo vps = { .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
      .viewportCount = 1, .pViewports = &vp, .scissorCount = 1, .pScissors = &sc };
   VkPipelineRasterizationStateCreateInfo rs = { .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
      .cullMode = VK_CULL_MODE_BACK_BIT, .frontFace = VK_FRONT_FACE_CLOCKWISE, .lineWidth = 1.0f };
   VkPipelineMultisampleStateCreateInfo ms = { .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
      .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT };
   VkPipelineDepthStencilStateCreateInfo ds = { .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
      .depthTestEnable = VK_TRUE, .depthWriteEnable = VK_TRUE, .depthCompareOp = VK_COMPARE_OP_LESS };
   VkPipelineColorBlendAttachmentState ba = { VK_TRUE, VK_BLEND_FACTOR_SRC_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, VK_BLEND_OP_ADD,
      VK_BLEND_FACTOR_ZERO, VK_BLEND_FACTOR_ONE, VK_BLEND_OP_ADD, 0xf };
   VkPipelineColorBlendStateCreateInfo bs = { .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
      .attachmentCount = 1, .pAttachments = &ba };
   VkFormat cf = VK_FORMAT_R8G8B8A8_UNORM;
   VkPipelineRenderingCreateInfo ri = { .sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
      .colorAttachmentCount = 1, .pColorAttachmentFormats = &cf, .depthAttachmentFormat = VK_FORMAT_D32_SFLOAT };
   VkGraphicsPipelineCreateInfo gp = { .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &ri, .stageCount = 2,
      .pStages = stages, .pVertexInputState = &vin, .pInputAssemblyState = &ia, .pViewportState = &vps, .pRasterizationState = &rs,
      .pMultisampleState = &ms, .pDepthStencilState = &ds, .pColorBlendState = &bs, .layout = layout };
   VkPipeline pipe;
   CHECK(vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gp, NULL, &pipe));

   VkShaderModuleCreateInfo am = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = sizeof(scratch_spv), .pCode = scratch_spv };
   CHECK(vkCreateShaderModule(dev, &am, NULL, &stages[1].module));
   VkPipeline scratch_pipe[2];
   for (int i = 0; i < 2; i++) {
      const uint32_t n = i ? 200 : 32;
      const VkSpecializationMapEntry entry = { 0, 0, sizeof(n) };
      const VkSpecializationInfo spec = { 1, &entry, sizeof(n), &n };
      stages[1].pSpecializationInfo = &spec;
      CHECK(vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gp, NULL, &scratch_pipe[i]));
   }

   VkCommandPoolCreateInfo cp = { .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT };
   VkCommandPool cpool;
   CHECK(vkCreateCommandPool(dev, &cp, NULL, &cpool));
   VkCommandBufferAllocateInfo ca = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = cpool, .commandBufferCount = 1 };
   VkCommandBuffer cb;
   CHECK(vkAllocateCommandBuffers(dev, &ca, &cb));

   static const struct push draws[6] = {
      { { 1, 1, 1, 1 }, { 0, 0 }, 1, 0 }, { { 0, 1, 0, 1 }, { 0, 0 }, 0, 0 }, { { 1, 0, 0, 1 }, { 0, 0 }, 0, 0 },
      { { 0, 0, 1, 0.5f }, { 0, 0 }, 0, 0 }, { { 1, 1, 1, 1 }, { 0, 0 }, 0, 0 }, { { 1, 1, 0, 1 }, { 0, 0 }, 0, 0 } };
   VkCommandBufferBeginInfo begin = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
   VkRenderingAttachmentInfo att = { .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = color_view,
      .imageLayout = VK_IMAGE_LAYOUT_GENERAL, .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
      .clearValue.color.float32 = { 10 / 255.0f, 20 / 255.0f, 30 / 255.0f, 1.0f } };
   VkRenderingAttachmentInfo datt = { .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = depth_view,
      .imageLayout = VK_IMAGE_LAYOUT_GENERAL, .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
      .clearValue.depthStencil.depth = 1.0f };
   VkRenderingInfo rend = { .sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = sc, .layerCount = 1,
      .colorAttachmentCount = 1, .pColorAttachments = &att, .pDepthAttachment = &datt };
   VkSubmitInfo sub = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb };
   VkDeviceSize zero = 0;
   double record = 1e9, submit = 1e9;
   int failed = 0;

   for (int round = 0; round < 7; round++) {
      double t0 = now_ms();
      CHECK(vkBeginCommandBuffer(cb, &begin));
      if (round == 0) {
         VkBufferImageCopy up = { .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .imageExtent = { 4, 4, 1 } };
         barrier(cb, tex, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
         vkCmdCopyBufferToImage(cb, tbuf, tex, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &up);
         barrier(cb, tex, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
      }
      barrier(cb, color, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
      barrier(cb, depth, VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
      vkCmdBeginRendering(cb, &rend);
      vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
      vkCmdBindVertexBuffers(cb, 0, 1, &vbuf, &zero);
      vkCmdBindIndexBuffer(cb, ibuf, 0, VK_INDEX_TYPE_UINT16);
      vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &set, 0, NULL);
      if (round == 0) {
         for (int i = 0; i < 5; i++) {
            vkCmdPushConstants(cb, layout, range.stageFlags, 0, sizeof(struct push), &draws[i]);
            vkCmdDrawIndexed(cb, 6, 1, 0, i * 4, 0);
         }
         vkCmdPushConstants(cb, layout, range.stageFlags, 0, sizeof(struct push), &draws[5]);
         vkCmdDraw(cb, 3, 1, 20, 0);
      } else if (round == 1) {
         for (int i = 0; i < 256; i++) {
            const struct push p = { { (float)i, 0, 0, 0 }, { i % 16 / 8.0f, i / 16 / 8.0f }, 0, 0 };
            vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, scratch_pipe[array_size(i) == 200]);
            vkCmdPushConstants(cb, layout, range.stageFlags, 0, sizeof(p), &p);
            vkCmdDrawIndexed(cb, 6, 1, 0, 24, 0);
         }
      } else {
         for (int i = 0; i < draw_count; i++) {
            struct push p = draws[1];
            p.tint[0] = (float)(i & 255) / 255.0f;
            vkCmdPushConstants(cb, layout, range.stageFlags, 0, sizeof(p), &p);
            vkCmdDrawIndexed(cb, 6, 1, 0, 16, 0);
         }
      }
      vkCmdEndRendering(cb);
      if (round <= 1) {
         VkBufferImageCopy down = { .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .imageExtent = { SIZE, SIZE, 1 } };
         barrier(cb, color, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
         vkCmdCopyImageToBuffer(cb, color, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rbuf, 1, &down);
      }
      CHECK(vkEndCommandBuffer(cb));
      double t1 = now_ms();
      CHECK(vkQueueSubmit(queue, 1, &sub, VK_NULL_HANDLE));
      double t2 = now_ms();
      CHECK(vkQueueWaitIdle(queue));
      if (round > 1) {
         record = min(record, t1 - t0);
         submit = min(submit, t2 - t1);
         continue;
      }
      int bad = 0, skipped = 0;
      for (int y = 0; y < SIZE; y++)
         for (int x = 0; x < SIZE; x++) {
            const uint8_t *p = rdata + (y * SIZE + x) * 4;
            int c[4], off = 0;
            if (!(round ? expected_scratch : expected)(x, y, c)) {
               skipped++;
               continue;
            }
            for (int k = 0; k < 4; k++)
               off = max(off, abs(p[k] - c[k]));
            if (off > 1 && bad++ < 8)
               printf("  (%d,%d) is %d %d %d %d, expected %d %d %d %d\n", x, y, p[0], p[1], p[2], p[3], c[0], c[1], c[2], c[3]);
         }
      printf("%s: %s: %d of %d pixels wrong (%d on the diagonal not compared)\n", bad ? "FAIL" : "PASS",
             round ? "scratch" : "states", bad, SIZE * SIZE - skipped, skipped);
      failed |= bad != 0;
   }
   printf("%d draws: record %.2f ms, submit %.2f ms (best of 5)\n", draw_count, record, submit);
   vkDeviceWaitIdle(dev);
   vkDestroyDevice(dev, NULL);
   vkDestroyInstance(inst, NULL);
   return failed;
}
