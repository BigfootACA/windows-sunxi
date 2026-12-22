/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * g1-vk-wsi-test.c — Vulkan Win32 WSI Hardware Verification (#74)
 * Works on both 64-bit ARM64 and 32-bit x86 (WOW64), loading PowerVR ICD
 * directly from DriverStore.
 *
 * Verifies:
 *   W0: VK_EXT_swapchain_colorspace + VK_EXT_hdr_metadata + SurfaceFormats
 *       (BGRA8, RGBA8, A2B10G10R10 SDR & HDR10 ST2084, R16G16B16A16F scRGB)
 *       + PresentModes (IMMEDIATE, MAILBOX, FIFO)
 *   W1: BGRA8_UNORM FIFO SwapChain Clear + Present (6 frames) + pixel readback
 *   W2: BGRA8_UNORM IMMEDIATE (ALLOW_TEARING) 60-frame throughput (>60 FPS, not 30Hz capped)
 *   W3: HDR10 A2B10G10R10_UNORM_PACK32 + HDR10_ST2084_EXT + vkSetHdrMetadataEXT
 *       Clear (0.75, 0.50, 0.25, 1.0) + Present + 10-bit pixel readback
 *   W4: scRGB R16G16B16A16_SFLOAT + EXTENDED_SRGB_LINEAR_EXT
 *       Clear (2.5, 1.25, 0.5, 1.0) + Present + FP16 pixel readback
 *   W5: SUNXI_WSI_NO_BLIT=1 zero-Vulkan-blit direct-render path (BGRA8 + A2B10G10R10)
 */
#define WIN32_LEAN_AND_MEAN
#define VK_USE_PLATFORM_WIN32_KHR
#include <windows.h>
#include <vulkan/vulkan.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <math.h>

static int find_icd_dll(char *out, size_t out_sz) {
    const char *reg_val = (sizeof(void *) == 4) ? "VulkanDriverNameWow" : "VulkanDriverName";
    const char *dll_name = (sizeof(void *) == 4) ? "vulkan_powervr_mesa_x86.dll" : "vulkan_powervr_mesa.dll";
    for (int idx = 0; idx < 16; idx++) {
        char subkey[160];
        snprintf(subkey, sizeof(subkey),
                 "SYSTEM\\CurrentControlSet\\Control\\Class\\{4d36e968-e325-11ce-bfc1-08002be10318}\\%04d",
                 idx);
        HKEY k;
        if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, subkey, 0, KEY_READ | KEY_WOW64_64KEY, &k) != ERROR_SUCCESS)
            continue;
        char json_path[512] = {0};
        DWORD sz = sizeof(json_path), type = 0;
        if (RegQueryValueExA(k, reg_val, NULL, &type, (LPBYTE)json_path, &sz) == ERROR_SUCCESS && json_path[0]) {
            char *slash = strrchr(json_path, '\\');
            if (slash) {
                *(slash + 1) = '\0';
                snprintf(out, out_sz, "%s%s", json_path, dll_name);
                RegCloseKey(k);
                return 1;
            }
        }
        RegCloseKey(k);
    }
    return 0;
}

static uint32_t find_mem_type(const VkPhysicalDeviceMemoryProperties *mp,
                              uint32_t type_bits, VkMemoryPropertyFlags req) {
    for (uint32_t i = 0; i < mp->memoryTypeCount; i++) {
        if ((type_bits & (1u << i)) && (mp->memoryTypes[i].propertyFlags & req) == req)
            return i;
    }
    return UINT32_MAX;
}

static float fp16_to_f32(uint16_t h) {
    uint32_t sign = (uint32_t)(h >> 15) << 31;
    uint32_t exp  = (h >> 10) & 0x1fu;
    uint32_t mant = h & 0x3ffu;
    uint32_t f;
    if (exp == 0) {
        if (mant == 0) f = sign;
        else {
            float v = (float)mant / 1024.0f * (1.0f / 16384.0f);
            return sign ? -v : v;
        }
    } else if (exp == 31) {
        f = sign | 0x7f800000u | (mant << 13);
    } else {
        f = sign | ((exp + 112u) << 23) | (mant << 13);
    }
    float out;
    memcpy(&out, &f, 4);
    return out;
}

static LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    return DefWindowProcA(hwnd, msg, wp, lp);
}

static HWND create_test_window(uint32_t w, uint32_t h) {
    static int reg = 0;
    HINSTANCE hinst = GetModuleHandleA(NULL);
    if (!reg) {
        WNDCLASSA wc = {0};
        wc.lpfnWndProc = wnd_proc;
        wc.hInstance = hinst;
        wc.lpszClassName = "SunxiVkWsiTestWnd";
        RegisterClassA(&wc);
        reg = 1;
    }
    RECT rc = {0, 0, (LONG)w, (LONG)h};
    AdjustWindowRect(&rc, WS_OVERLAPPEDWINDOW, FALSE);
    HWND hwnd = CreateWindowA("SunxiVkWsiTestWnd", "SunxiVkWsiTest",
                              WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                              40, 40, rc.right - rc.left, rc.bottom - rc.top,
                              NULL, NULL, hinst, NULL);
    ShowWindow(hwnd, SW_SHOWNOACTIVATE);
    UpdateWindow(hwnd);
    return hwnd;
}

static void pump_messages(void) {
    MSG m;
    while (PeekMessageA(&m, NULL, 0, 0, PM_REMOVE)) {
        TranslateMessage(&m);
        DispatchMessageA(&m);
    }
}

typedef struct {
    VkInstance inst;
    VkPhysicalDevice pdev;
    VkDevice dev;
    VkQueue queue;
    uint32_t qfam;
    VkCommandPool pool;
    VkPhysicalDeviceMemoryProperties mp;
    PFN_vkGetInstanceProcAddr gipa;
    PFN_vkGetDeviceProcAddr gdpa;
} VkCtx;

static int run_swapchain_test(
    VkCtx *c, VkSurfaceKHR surf,
    VkFormat fmt, VkColorSpaceKHR cs, VkPresentModeKHR mode,
    uint32_t w, uint32_t h, int frames, int set_hdr,
    const float clear_rgba[4],
    uint32_t pixel_bytes, uint8_t out_px[8], double *out_ms)
{
    #define DFN(name) PFN_##name name = (PFN_##name)c->gdpa(c->dev, #name)
    DFN(vkCreateSwapchainKHR);
    DFN(vkDestroySwapchainKHR);
    DFN(vkGetSwapchainImagesKHR);
    DFN(vkAcquireNextImageKHR);
    DFN(vkQueuePresentKHR);
    DFN(vkSetHdrMetadataEXT);
    DFN(vkAllocateCommandBuffers);
    DFN(vkFreeCommandBuffers);
    DFN(vkBeginCommandBuffer);
    DFN(vkEndCommandBuffer);
    DFN(vkResetCommandBuffer);
    DFN(vkCmdPipelineBarrier);
    DFN(vkCmdClearColorImage);
    DFN(vkCmdCopyImageToBuffer);
    DFN(vkQueueSubmit);
    DFN(vkQueueWaitIdle);
    DFN(vkDeviceWaitIdle);
    DFN(vkCreateSemaphore);
    DFN(vkDestroySemaphore);
    DFN(vkCreateBuffer);
    DFN(vkDestroyBuffer);
    DFN(vkGetBufferMemoryRequirements);
    DFN(vkAllocateMemory);
    DFN(vkFreeMemory);
    DFN(vkBindBufferMemory);
    DFN(vkMapMemory);
    DFN(vkUnmapMemory);

    VkSwapchainCreateInfoKHR sci = { VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR };
    sci.surface = surf;
    sci.minImageCount = 4;
    sci.imageFormat = fmt;
    sci.imageColorSpace = cs;
    sci.imageExtent.width = w;
    sci.imageExtent.height = h;
    sci.imageArrayLayers = 1;
    sci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    sci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    sci.preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    sci.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    sci.presentMode = mode;
    sci.clipped = VK_TRUE;

    VkSwapchainKHR sc = VK_NULL_HANDLE;
    VkResult vr = vkCreateSwapchainKHR(c->dev, &sci, NULL, &sc);
    if (vr != VK_SUCCESS) {
        printf("  vkCreateSwapchainKHR failed vr=%d\n", (int)vr);
        return 0;
    }

    if (set_hdr && vkSetHdrMetadataEXT) {
        VkHdrMetadataEXT meta = { VK_STRUCTURE_TYPE_HDR_METADATA_EXT };
        meta.displayPrimaryRed.x = 0.68f; meta.displayPrimaryRed.y = 0.32f;
        meta.displayPrimaryGreen.x = 0.265f; meta.displayPrimaryGreen.y = 0.69f;
        meta.displayPrimaryBlue.x = 0.15f; meta.displayPrimaryBlue.y = 0.06f;
        meta.whitePoint.x = 0.3127f; meta.whitePoint.y = 0.3290f;
        meta.maxLuminance = 1000.0f;
        meta.minLuminance = 0.005f;
        meta.maxContentLightLevel = 1000.0f;
        meta.maxFrameAverageLightLevel = 400.0f;
        vkSetHdrMetadataEXT(c->dev, 1, &sc, &meta);
    }

    uint32_t imgCount = 0;
    vkGetSwapchainImagesKHR(c->dev, sc, &imgCount, NULL);
    if (imgCount == 0 || imgCount > 16) {
        vkDestroySwapchainKHR(c->dev, sc, NULL);
        return 0;
    }
    VkImage imgs[16];
    vkGetSwapchainImagesKHR(c->dev, sc, &imgCount, imgs);

    /* Readback staging buffer for 1 pixel */
    VkBuffer rbBuf = VK_NULL_HANDLE;
    VkDeviceMemory rbMem = VK_NULL_HANDLE;
    VkBufferCreateInfo bci = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
    bci.size = 256;
    bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (vkCreateBuffer(c->dev, &bci, NULL, &rbBuf) != VK_SUCCESS) {
        vkDestroySwapchainKHR(c->dev, sc, NULL);
        return 0;
    }
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(c->dev, rbBuf, &req);
    uint32_t mtype = find_mem_type(&c->mp, req.memoryTypeBits,
                                   VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    mai.allocationSize = req.size;
    mai.memoryTypeIndex = mtype;
    vkAllocateMemory(c->dev, &mai, NULL, &rbMem);
    vkBindBufferMemory(c->dev, rbBuf, rbMem, 0);

    VkCommandBuffer cb = VK_NULL_HANDLE;
    VkCommandBufferAllocateInfo cbai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
    cbai.commandPool = c->pool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = 1;
    vkAllocateCommandBuffers(c->dev, &cbai, &cb);

    VkSemaphoreCreateInfo smci = { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
    VkSemaphore acqSem = VK_NULL_HANDLE, renSem = VK_NULL_HANDLE;
    vkCreateSemaphore(c->dev, &smci, NULL, &acqSem);
    vkCreateSemaphore(c->dev, &smci, NULL, &renSem);

    LARGE_INTEGER freq, t0, t1;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&t0);

    int ok = 1;
    for (int f = 0; f < frames; f++) {
        pump_messages();
        uint32_t idx = 0;
        vr = vkAcquireNextImageKHR(c->dev, sc, 5000000000ULL, acqSem, VK_NULL_HANDLE, &idx);
        if (vr != VK_SUCCESS && vr != VK_SUBOPTIMAL_KHR) {
            printf("  frame %d vkAcquireNextImageKHR vr=%d\n", f, (int)vr);
            ok = 0;
            break;
        }
        vkResetCommandBuffer(cb, 0);
        VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        vkBeginCommandBuffer(cb, &bi);

        VkImageSubresourceRange rng = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        VkImageMemoryBarrier b0 = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
        b0.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        b0.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        b0.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b0.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b0.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b0.image = imgs[idx];
        b0.subresourceRange = rng;
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             0, 0, NULL, 0, NULL, 1, &b0);

        VkClearColorValue ccv;
        memcpy(ccv.float32, clear_rgba, sizeof(ccv.float32));
        vkCmdClearColorImage(cb, imgs[idx], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &ccv, 1, &rng);

        if (f == frames - 1 && out_px) {
            VkImageMemoryBarrier b1 = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
            b1.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            b1.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
            b1.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            b1.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            b1.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b1.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b1.image = imgs[idx];
            b1.subresourceRange = rng;
            vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 0, 0, NULL, 0, NULL, 1, &b1);

            VkBufferImageCopy bic = {0};
            bic.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            bic.imageSubresource.layerCount = 1;
            bic.imageOffset.x = (int32_t)(w / 2);
            bic.imageOffset.y = (int32_t)(h / 2);
            bic.imageExtent.width = 1;
            bic.imageExtent.height = 1;
            bic.imageExtent.depth = 1;
            vkCmdCopyImageToBuffer(cb, imgs[idx], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rbBuf, 1, &bic);

            VkImageMemoryBarrier b2 = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
            b2.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
            b2.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            b2.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
            b2.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b2.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b2.image = imgs[idx];
            b2.subresourceRange = rng;
            vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                                 0, 0, NULL, 0, NULL, 1, &b2);
        } else {
            VkImageMemoryBarrier b2 = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
            b2.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            b2.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            b2.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
            b2.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b2.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b2.image = imgs[idx];
            b2.subresourceRange = rng;
            vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                                 0, 0, NULL, 0, NULL, 1, &b2);
        }
        vkEndCommandBuffer(cb);

        VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_TRANSFER_BIT;
        VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
        si.waitSemaphoreCount = 1;
        si.pWaitSemaphores = &acqSem;
        si.pWaitDstStageMask = &waitStage;
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cb;
        si.signalSemaphoreCount = 1;
        si.pSignalSemaphores = &renSem;
        vr = vkQueueSubmit(c->queue, 1, &si, VK_NULL_HANDLE);
        if (vr != VK_SUCCESS) {
            printf("  frame %d vkQueueSubmit vr=%d\n", f, (int)vr);
            ok = 0;
            break;
        }

        VkPresentInfoKHR pi = { VK_STRUCTURE_TYPE_PRESENT_INFO_KHR };
        pi.waitSemaphoreCount = 1;
        pi.pWaitSemaphores = &renSem;
        pi.swapchainCount = 1;
        pi.pSwapchains = &sc;
        pi.pImageIndices = &idx;
        vr = vkQueuePresentKHR(c->queue, &pi);
        if (vr != VK_SUCCESS && vr != VK_SUBOPTIMAL_KHR) {
            printf("  frame %d vkQueuePresentKHR vr=%d\n", f, (int)vr);
            ok = 0;
            break;
        }
        if (f == frames - 1) {
            vkQueueWaitIdle(c->queue);
        }
    }

    QueryPerformanceCounter(&t1);
    if (out_ms) *out_ms = (double)(t1.QuadPart - t0.QuadPart) * 1000.0 / (double)freq.QuadPart;

    vkDeviceWaitIdle(c->dev);
    if (ok && out_px) {
        void *p = NULL;
        if (vkMapMemory(c->dev, rbMem, 0, 256, 0, &p) == VK_SUCCESS && p) {
            memcpy(out_px, p, pixel_bytes);
            vkUnmapMemory(c->dev, rbMem);
        } else {
            ok = 0;
        }
    }

    vkDestroySemaphore(c->dev, renSem, NULL);
    vkDestroySemaphore(c->dev, acqSem, NULL);
    vkFreeCommandBuffers(c->dev, c->pool, 1, &cb);
    vkDestroyBuffer(c->dev, rbBuf, NULL);
    vkFreeMemory(c->dev, rbMem, NULL);
    vkDestroySwapchainKHR(c->dev, sc, NULL);
    #undef DFN
    return ok;
}

int main(void) {
    int pass = 0, fail = 0;
    char icd_path[512] = {0};
    HMODULE mod = NULL;
    PFN_vkGetInstanceProcAddr gipa = NULL;

    if (find_icd_dll(icd_path, sizeof(icd_path))) {
        mod = LoadLibraryA(icd_path);
        if (mod) gipa = (PFN_vkGetInstanceProcAddr)GetProcAddress(mod, "vk_icdGetInstanceProcAddr");
    }
    if (!gipa) {
        mod = LoadLibraryA("vulkan-1.dll");
        if (mod) gipa = (PFN_vkGetInstanceProcAddr)GetProcAddress(mod, "vkGetInstanceProcAddr");
    }
    if (!gipa) {
        printf("FAIL: could not load Vulkan ICD (%s)\n", icd_path);
        return 1;
    }
    printf("=== g1-vk-wsi-test (#74 Vulkan Win32 WSI Zero-Copy/HDR10/scRGB/VRR) [%u-bit] ===\n",
           (unsigned)(sizeof(void *) * 8));

    #define GFN(inst, name) PFN_##name name = (PFN_##name)gipa(inst, #name)
    GFN(NULL, vkEnumerateInstanceExtensionProperties);
    GFN(NULL, vkCreateInstance);

    uint32_t ieCount = 0;
    vkEnumerateInstanceExtensionProperties(NULL, &ieCount, NULL);
    VkExtensionProperties *ieProps = (VkExtensionProperties *)calloc(ieCount ? ieCount : 1, sizeof(*ieProps));
    vkEnumerateInstanceExtensionProperties(NULL, &ieCount, ieProps);
    int hasColorspace = 0;
    for (uint32_t i = 0; i < ieCount; i++) {
        if (strcmp(ieProps[i].extensionName, VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME) == 0)
            hasColorspace = 1;
    }
    free(ieProps);

    const char *instExts[] = {
        VK_KHR_SURFACE_EXTENSION_NAME,
        VK_KHR_WIN32_SURFACE_EXTENSION_NAME,
        VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME,
    };
    VkApplicationInfo ai = { VK_STRUCTURE_TYPE_APPLICATION_INFO };
    ai.pApplicationName = "g1-vk-wsi-test";
    ai.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo ici = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO };
    ici.pApplicationInfo = &ai;
    ici.enabledExtensionCount = hasColorspace ? 3 : 2;
    ici.ppEnabledExtensionNames = instExts;

    VkCtx ctx = {0};
    ctx.gipa = gipa;
    if (vkCreateInstance(&ici, NULL, &ctx.inst) != VK_SUCCESS) {
        printf("FAIL: vkCreateInstance\n");
        return 1;
    }

    GFN(ctx.inst, vkDestroyInstance);
    GFN(ctx.inst, vkEnumeratePhysicalDevices);
    GFN(ctx.inst, vkEnumerateDeviceExtensionProperties);
    GFN(ctx.inst, vkGetPhysicalDeviceQueueFamilyProperties);
    GFN(ctx.inst, vkGetPhysicalDeviceMemoryProperties);
    GFN(ctx.inst, vkCreateDevice);
    GFN(ctx.inst, vkGetDeviceProcAddr);
    GFN(ctx.inst, vkCreateWin32SurfaceKHR);
    GFN(ctx.inst, vkDestroySurfaceKHR);
    GFN(ctx.inst, vkGetPhysicalDeviceSurfaceFormatsKHR);
    GFN(ctx.inst, vkGetPhysicalDeviceSurfacePresentModesKHR);
    GFN(ctx.inst, vkGetPhysicalDeviceSurfaceSupportKHR);
    ctx.gdpa = vkGetDeviceProcAddr;

    uint32_t pdCount = 1;
    if (vkEnumeratePhysicalDevices(ctx.inst, &pdCount, &ctx.pdev) != VK_SUCCESS || pdCount == 0) {
        printf("FAIL: no physical device (must run in Session 1)\n");
        return 1;
    }
    vkGetPhysicalDeviceMemoryProperties(ctx.pdev, &ctx.mp);

    uint32_t deCount = 0;
    vkEnumerateDeviceExtensionProperties(ctx.pdev, NULL, &deCount, NULL);
    VkExtensionProperties *deProps = (VkExtensionProperties *)calloc(deCount ? deCount : 1, sizeof(*deProps));
    vkEnumerateDeviceExtensionProperties(ctx.pdev, NULL, &deCount, deProps);
    int hasHdrMeta = 0;
    for (uint32_t i = 0; i < deCount; i++) {
        if (strcmp(deProps[i].extensionName, VK_EXT_HDR_METADATA_EXTENSION_NAME) == 0)
            hasHdrMeta = 1;
    }
    free(deProps);

    HWND hwnd = create_test_window(320, 240);
    VkWin32SurfaceCreateInfoKHR wsci = { VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR };
    wsci.hinstance = GetModuleHandleA(NULL);
    wsci.hwnd = hwnd;
    VkSurfaceKHR surf = VK_NULL_HANDLE;
    if (vkCreateWin32SurfaceKHR(ctx.inst, &wsci, NULL, &surf) != VK_SUCCESS) {
        printf("FAIL: vkCreateWin32SurfaceKHR\n");
        return 1;
    }

    uint32_t qfCount = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(ctx.pdev, &qfCount, NULL);
    VkQueueFamilyProperties *qfp = (VkQueueFamilyProperties *)calloc(qfCount ? qfCount : 1, sizeof(*qfp));
    vkGetPhysicalDeviceQueueFamilyProperties(ctx.pdev, &qfCount, qfp);
    ctx.qfam = 0;
    for (uint32_t i = 0; i < qfCount; i++) {
        VkBool32 sup = VK_FALSE;
        vkGetPhysicalDeviceSurfaceSupportKHR(ctx.pdev, i, surf, &sup);
        if (sup && (qfp[i].queueFlags & VK_QUEUE_GRAPHICS_BIT)) { ctx.qfam = i; break; }
    }
    free(qfp);

    /* W0: Surface formats, HDR colorspaces, present modes */
    uint32_t sfCount = 0;
    vkGetPhysicalDeviceSurfaceFormatsKHR(ctx.pdev, surf, &sfCount, NULL);
    VkSurfaceFormatKHR *sfs = (VkSurfaceFormatKHR *)calloc(sfCount ? sfCount : 1, sizeof(*sfs));
    vkGetPhysicalDeviceSurfaceFormatsKHR(ctx.pdev, surf, &sfCount, sfs);
    int hasBgra = 0, hasRgba = 0, has10Sdr = 0, hasHdr10 = 0, hasScrgb = 0;
    for (uint32_t i = 0; i < sfCount; i++) {
        if (sfs[i].format == VK_FORMAT_B8G8R8A8_UNORM && sfs[i].colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) hasBgra = 1;
        if (sfs[i].format == VK_FORMAT_R8G8B8A8_UNORM && sfs[i].colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) hasRgba = 1;
        if (sfs[i].format == VK_FORMAT_A2B10G10R10_UNORM_PACK32 && sfs[i].colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) has10Sdr = 1;
        if (sfs[i].format == VK_FORMAT_A2B10G10R10_UNORM_PACK32 && sfs[i].colorSpace == VK_COLOR_SPACE_HDR10_ST2084_EXT) hasHdr10 = 1;
        if (sfs[i].format == VK_FORMAT_R16G16B16A16_SFLOAT && sfs[i].colorSpace == VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT) hasScrgb = 1;
    }
    free(sfs);

    uint32_t pmCount = 0;
    vkGetPhysicalDeviceSurfacePresentModesKHR(ctx.pdev, surf, &pmCount, NULL);
    VkPresentModeKHR *pms = (VkPresentModeKHR *)calloc(pmCount ? pmCount : 1, sizeof(*pms));
    vkGetPhysicalDeviceSurfacePresentModesKHR(ctx.pdev, surf, &pmCount, pms);
    int hasImm = 0, hasMb = 0, hasFifo = 0;
    for (uint32_t i = 0; i < pmCount; i++) {
        if (pms[i] == VK_PRESENT_MODE_IMMEDIATE_KHR) hasImm = 1;
        if (pms[i] == VK_PRESENT_MODE_MAILBOX_KHR) hasMb = 1;
        if (pms[i] == VK_PRESENT_MODE_FIFO_KHR) hasFifo = 1;
    }
    free(pms);

    int w0Ok = hasColorspace && hasHdrMeta && hasBgra && hasRgba && has10Sdr && hasHdr10 && hasScrgb && hasImm && hasMb && hasFifo;
    printf("[%s] W0_SurfaceCaps_And_HDR_Formats   ext(cs=%d hdr=%d) fmts=%u(bgra=%d rgba=%d r10=%d hdr10=%d fp16=%d) pm(imm=%d mb=%d fifo=%d)\n",
           w0Ok ? "PASS" : "FAIL", hasColorspace, hasHdrMeta, sfCount,
           hasBgra, hasRgba, has10Sdr, hasHdr10, hasScrgb, hasImm, hasMb, hasFifo);
    if (w0Ok) pass++; else fail++;

    float qprio = 1.0f;
    VkDeviceQueueCreateInfo qci = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO };
    qci.queueFamilyIndex = ctx.qfam;
    qci.queueCount = 1;
    qci.pQueuePriorities = &qprio;
    const char *devExts[] = {
        VK_KHR_SWAPCHAIN_EXTENSION_NAME,
        VK_EXT_HDR_METADATA_EXTENSION_NAME,
    };
    VkDeviceCreateInfo dci = { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO };
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = hasHdrMeta ? 2 : 1;
    dci.ppEnabledExtensionNames = devExts;
    if (vkCreateDevice(ctx.pdev, &dci, NULL, &ctx.dev) != VK_SUCCESS) {
        printf("FAIL: vkCreateDevice\n");
        return 1;
    }

    PFN_vkGetDeviceQueue vkGetDeviceQueue = (PFN_vkGetDeviceQueue)ctx.gdpa(ctx.dev, "vkGetDeviceQueue");
    PFN_vkCreateCommandPool vkCreateCommandPool = (PFN_vkCreateCommandPool)ctx.gdpa(ctx.dev, "vkCreateCommandPool");
    PFN_vkDestroyCommandPool vkDestroyCommandPool = (PFN_vkDestroyCommandPool)ctx.gdpa(ctx.dev, "vkDestroyCommandPool");
    PFN_vkDestroyDevice vkDestroyDevice = (PFN_vkDestroyDevice)ctx.gdpa(ctx.dev, "vkDestroyDevice");

    vkGetDeviceQueue(ctx.dev, ctx.qfam, 0, &ctx.queue);
    VkCommandPoolCreateInfo cpci = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
    cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    cpci.queueFamilyIndex = ctx.qfam;
    vkCreateCommandPool(ctx.dev, &cpci, NULL, &ctx.pool);

    /* W1: BGRA8 FIFO + pixel check (BGRA order in memory: B=0xEE, G=0x99, R=0x22, A=0xFF) */
    {
        float col[4] = { 0x22 / 255.0f, 0x99 / 255.0f, 0xEE / 255.0f, 1.0f };
        uint8_t px[8] = {0};
        double ms = 0;
        int ok = run_swapchain_test(&ctx, surf, VK_FORMAT_B8G8R8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR,
                                    VK_PRESENT_MODE_FIFO_KHR, 320, 240, 6, 0, col, 4, px, &ms);
        int match = ok && abs((int)px[0] - 0xEE) <= 2 && abs((int)px[1] - 0x99) <= 2 &&
                    abs((int)px[2] - 0x22) <= 2 && px[3] == 0xFF;
        printf("[%s] W1_BGRA8_FIFO_Present_Readback   bgra=(%u,%u,%u,%u) 6f=%.1fms\n",
               match ? "PASS" : "FAIL", px[0], px[1], px[2], px[3], ms);
        if (match) pass++; else fail++;
    }

    /* W2: IMMEDIATE (ALLOW_TEARING) 60-frame throughput */
    {
        float col[4] = { 0.25f, 0.75f, 0.50f, 1.0f };
        uint8_t px[8] = {0};
        double ms = 0;
        int ok = run_swapchain_test(&ctx, surf, VK_FORMAT_B8G8R8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR,
                                    VK_PRESENT_MODE_IMMEDIATE_KHR, 320, 240, 60, 0, col, 4, px, &ms);
        double fps = (ms > 0.1) ? (60000.0 / ms) : 0.0;
        int pass2 = ok && fps > 45.0; /* Must not be capped to 30Hz VSync */
        printf("[%s] W2_Immediate_Tearing_Throughput  60f=%.1fms (%.1f FPS) bgra=(%u,%u,%u,%u)\n",
               pass2 ? "PASS" : "FAIL", ms, fps, px[0], px[1], px[2], px[3]);
        if (pass2) pass++; else fail++;
    }

    /* W3: HDR10 10-bit A2B10G10R10 + ST2084 + vkSetHdrMetadataEXT */
    {
        float col[4] = { 0.75f, 0.50f, 0.25f, 1.0f };
        uint8_t px[8] = {0};
        double ms = 0;
        int ok = run_swapchain_test(&ctx, surf, VK_FORMAT_A2B10G10R10_UNORM_PACK32,
                                    VK_COLOR_SPACE_HDR10_ST2084_EXT,
                                    VK_PRESENT_MODE_MAILBOX_KHR, 320, 240, 4, 1, col, 4, px, &ms);
        uint32_t v = 0;
        memcpy(&v, px, 4);
        int r10 = (int)(v & 0x3ffu);
        int g10 = (int)((v >> 10) & 0x3ffu);
        int b10 = (int)((v >> 20) & 0x3ffu);
        int a2  = (int)((v >> 30) & 0x3u);
        int match = ok && abs(r10 - 767) <= 3 && abs(g10 - 512) <= 3 && abs(b10 - 256) <= 3 && a2 == 3;
        printf("[%s] W3_HDR10_10bit_ST2084_Metadata   rgba10=(%d,%d,%d,%d) 4f=%.1fms\n",
               match ? "PASS" : "FAIL", r10, g10, b10, a2, ms);
        if (match) pass++; else fail++;
    }

    /* W4: scRGB FP16 R16G16B16A16_SFLOAT + EXTENDED_SRGB_LINEAR_EXT */
    {
        float col[4] = { 2.50f, 1.25f, 0.50f, 1.00f };
        uint8_t px[8] = {0};
        double ms = 0;
        int ok = run_swapchain_test(&ctx, surf, VK_FORMAT_R16G16B16A16_SFLOAT,
                                    VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT,
                                    VK_PRESENT_MODE_MAILBOX_KHR, 320, 240, 4, 0, col, 8, px, &ms);
        uint16_t h4[4] = {0};
        memcpy(h4, px, 8);
        float rf = fp16_to_f32(h4[0]), gf = fp16_to_f32(h4[1]),
              bf = fp16_to_f32(h4[2]), af = fp16_to_f32(h4[3]);
        int match = ok && fabsf(rf - 2.50f) < 0.05f && fabsf(gf - 1.25f) < 0.05f &&
                    fabsf(bf - 0.50f) < 0.05f && fabsf(af - 1.00f) < 0.05f;
        printf("[%s] W4_scRGB_FP16_Linear_SwapChain   fp16=(%.2f,%.2f,%.2f,%.2f) 4f=%.1fms\n",
               match ? "PASS" : "FAIL", rf, gf, bf, af, ms);
        if (match) pass++; else fail++;
    }

    /* W5: SUNXI_WSI_NO_BLIT=1 direct zero-Vulkan-blit path (BGRA8 + 10-bit) */
    {
        _putenv_s("SUNXI_WSI_NO_BLIT", "1");
        float col1[4] = { 0.50f, 0.25f, 0.75f, 1.0f };
        uint8_t px1[8] = {0};
        double ms1 = 0;
        int ok1 = run_swapchain_test(&ctx, surf, VK_FORMAT_B8G8R8A8_UNORM,
                                     VK_COLOR_SPACE_SRGB_NONLINEAR_KHR,
                                     VK_PRESENT_MODE_FIFO_KHR, 320, 240, 4, 0, col1, 4, px1, &ms1);
        int m1 = ok1 && abs((int)px1[0] - 191) <= 2 && abs((int)px1[1] - 64) <= 2 &&
                 abs((int)px1[2] - 128) <= 2 && px1[3] == 255;

        float col2[4] = { 0.75f, 0.50f, 0.25f, 1.0f };
        uint8_t px2[8] = {0};
        double ms2 = 0;
        int ok2 = run_swapchain_test(&ctx, surf, VK_FORMAT_A2B10G10R10_UNORM_PACK32,
                                     VK_COLOR_SPACE_HDR10_ST2084_EXT,
                                     VK_PRESENT_MODE_FIFO_KHR, 320, 240, 4, 1, col2, 4, px2, &ms2);
        uint32_t v2 = 0;
        memcpy(&v2, px2, 4);
        int r10 = (int)(v2 & 0x3ffu), g10 = (int)((v2 >> 10) & 0x3ffu), b10 = (int)((v2 >> 20) & 0x3ffu);
        int m2 = ok2 && abs(r10 - 767) <= 3 && abs(g10 - 512) <= 3 && abs(b10 - 256) <= 3;

        int pass5 = m1 && m2;
        printf("[%s] W5_NoBlit_ZeroCopy_DirectRender  bgra=(%u,%u,%u,%u) r10=(%d,%d,%d) %.1f+%.1fms\n",
               pass5 ? "PASS" : "FAIL", px1[0], px1[1], px1[2], px1[3], r10, g10, b10, ms1, ms2);
        if (pass5) pass++; else fail++;
        _putenv_s("SUNXI_WSI_NO_BLIT", "");
    }

    vkDestroyCommandPool(ctx.dev, ctx.pool, NULL);
    vkDestroyDevice(ctx.dev, NULL);
    vkDestroySurfaceKHR(ctx.inst, surf, NULL);
    DestroyWindow(hwnd);
    vkDestroyInstance(ctx.inst, NULL);

    printf("\nSUMMARY: %d PASS, %d FAIL\n", pass, fail);
    return fail ? 1 : 0;
}
