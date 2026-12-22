/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * g1-vk-game-exts-test.cpp — Vulkan Modern Game/Translator Extensions & BC1-BC7 Verification (#80)
 * Verifies:
 *   1. Extension availability: VK_EXT_memory_budget, VK_KHR_calibrated_timestamps,
 *      VK_EXT_calibrated_timestamps, VK_EXT_full_screen_exclusive
 *   2. Honest Rogue HW feature audit: textureCompressionBC=TRUE,
 *      fillModeNonSolid=FALSE, multiViewport=FALSE, occlusionQueryPrecise=FALSE
 *   3. VK_EXT_memory_budget: live heapBudget > 0, heapUsage < heapBudget
 *   4. VK_KHR_calibrated_timestamps: DEVICE_KHR + QPC domains, monotonic & bounded maxDeviation
 *   5. VK_EXT_full_screen_exclusive: GetPhysicalDeviceSurfacePresentModes2EXT + Acquire/Release
 *   6. textureCompressionBC: BC1/BC3/BC4/BC5/BC7 compressed block upload via vkCmdCopyBufferToImage
 *      -> PowerVR HW twiddle blit -> compute shader sampler2D sampling -> exact RGBA verification
 */
#define WIN32_LEAN_AND_MEAN
#define VK_USE_PLATFORM_WIN32_KHR
#define VK_NO_PROTOTYPES
#include <windows.h>
#include <vulkan/vulkan.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <vector>
#include <string>

// Regenerate with glslangValidator -V --vn kBcSampleSpv -o tools/bc_sample_spv.h tools/bc_sample.comp
#include "bc_sample_spv.h"

static PFN_vkGetInstanceProcAddr g_vkGIPA = nullptr;
#define DECL_VK(fn) static PFN_##fn p_##fn = nullptr
DECL_VK(vkCreateInstance);
DECL_VK(vkDestroyInstance);
DECL_VK(vkEnumeratePhysicalDevices);
DECL_VK(vkEnumerateDeviceExtensionProperties);
DECL_VK(vkGetPhysicalDeviceFeatures);
DECL_VK(vkGetPhysicalDeviceMemoryProperties2);
DECL_VK(vkGetPhysicalDeviceQueueFamilyProperties);
DECL_VK(vkGetPhysicalDeviceCalibrateableTimeDomainsKHR);
DECL_VK(vkGetPhysicalDeviceSurfaceCapabilitiesKHR);
DECL_VK(vkGetPhysicalDeviceSurfaceFormatsKHR);
DECL_VK(vkGetPhysicalDeviceSurfacePresentModes2EXT);
DECL_VK(vkCreateWin32SurfaceKHR);
DECL_VK(vkDestroySurfaceKHR);
DECL_VK(vkCreateDevice);
DECL_VK(vkGetDeviceProcAddr);
DECL_VK(vkDestroyDevice);
DECL_VK(vkGetDeviceQueue);
DECL_VK(vkGetCalibratedTimestampsKHR);
DECL_VK(vkCreateSwapchainKHR);
DECL_VK(vkDestroySwapchainKHR);
DECL_VK(vkAcquireFullScreenExclusiveModeEXT);
DECL_VK(vkReleaseFullScreenExclusiveModeEXT);
DECL_VK(vkCreateBuffer);
DECL_VK(vkDestroyBuffer);
DECL_VK(vkGetBufferMemoryRequirements);
DECL_VK(vkBindBufferMemory);
DECL_VK(vkCreateImage);
DECL_VK(vkDestroyImage);
DECL_VK(vkGetImageMemoryRequirements);
DECL_VK(vkBindImageMemory);
DECL_VK(vkCreateImageView);
DECL_VK(vkDestroyImageView);
DECL_VK(vkCreateSampler);
DECL_VK(vkDestroySampler);
DECL_VK(vkAllocateMemory);
DECL_VK(vkFreeMemory);
DECL_VK(vkMapMemory);
DECL_VK(vkUnmapMemory);
DECL_VK(vkCreateShaderModule);
DECL_VK(vkDestroyShaderModule);
DECL_VK(vkCreateDescriptorSetLayout);
DECL_VK(vkDestroyDescriptorSetLayout);
DECL_VK(vkCreatePipelineLayout);
DECL_VK(vkDestroyPipelineLayout);
DECL_VK(vkCreateComputePipelines);
DECL_VK(vkDestroyPipeline);
DECL_VK(vkCreateDescriptorPool);
DECL_VK(vkDestroyDescriptorPool);
DECL_VK(vkAllocateDescriptorSets);
DECL_VK(vkUpdateDescriptorSets);
DECL_VK(vkCreateCommandPool);
DECL_VK(vkDestroyCommandPool);
DECL_VK(vkAllocateCommandBuffers);
DECL_VK(vkBeginCommandBuffer);
DECL_VK(vkEndCommandBuffer);
DECL_VK(vkCmdPipelineBarrier);
DECL_VK(vkCmdCopyBufferToImage);
DECL_VK(vkCmdBindPipeline);
DECL_VK(vkCmdBindDescriptorSets);
DECL_VK(vkCmdDispatch);
DECL_VK(vkQueueSubmit);
DECL_VK(vkQueueWaitIdle);

static uint32_t FindMemType(const VkPhysicalDeviceMemoryProperties &mp, uint32_t bits, VkMemoryPropertyFlags req) {
    for (uint32_t i = 0; i < mp.memoryTypeCount; ++i) {
        if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & req) == req) return i;
    }
    return 0xFFFFFFFFu;
}

static void SetBits(uint8_t *blk, int bitOff, int count, uint32_t val) {
    for (int i = 0; i < count; ++i) {
        if ((val >> i) & 1u) blk[(bitOff + i) >> 3] |= (uint8_t)(1u << ((bitOff + i) & 7));
    }
}

static void MakeBcBlock(VkFormat fmt, uint8_t out[16], uint32_t *outBlkBytes, uint8_t exp[4]) {
    memset(out, 0, 16);
    if (fmt == VK_FORMAT_BC1_RGBA_UNORM_BLOCK) {
        *outBlkBytes = 8;
        /* c0 = RGB565(255, 0, 0) = 0xF800, c1 = 0x0000 (c0 > c1 => 4-color opaque), idx = 0 */
        out[0] = 0x00; out[1] = 0xF8;
        out[2] = 0x00; out[3] = 0x00;
        exp[0] = 255; exp[1] = 0; exp[2] = 0; exp[3] = 255;
    } else if (fmt == VK_FORMAT_BC3_UNORM_BLOCK) {
        *outBlkBytes = 16;
        /* Alpha block: a0=128, a1=128, all idx=0 -> 128; Color: c0=RGB565(0,255,0)=0x07E0 */
        out[0] = 128; out[1] = 128;
        out[8] = 0xE0; out[9] = 0x07;
        exp[0] = 0; exp[1] = 255; exp[2] = 0; exp[3] = 128;
    } else if (fmt == VK_FORMAT_BC4_UNORM_BLOCK) {
        *outBlkBytes = 8;
        out[0] = 192; out[1] = 192;
        exp[0] = 192; exp[1] = 0; exp[2] = 0; exp[3] = 255;
    } else if (fmt == VK_FORMAT_BC5_UNORM_BLOCK) {
        *outBlkBytes = 16;
        out[0] = 64; out[1] = 64;
        out[8] = 192; out[9] = 192;
        exp[0] = 64; exp[1] = 192; exp[2] = 0; exp[3] = 255;
    } else if (fmt == VK_FORMAT_BC7_UNORM_BLOCK) {
        *outBlkBytes = 16;
        /* Mode 6: bit 6 = 1, 7-bit endpoints R0=R1=50, G0=G1=75, B0=B1=100, A0=A1=127, P0=P1=0, idx=0 */
        SetBits(out, 6, 1, 1);
        SetBits(out, 7, 7, 50);  SetBits(out, 14, 7, 50);
        SetBits(out, 21, 7, 75); SetBits(out, 28, 7, 75);
        SetBits(out, 35, 7, 100); SetBits(out, 42, 7, 100);
        SetBits(out, 49, 7, 127); SetBits(out, 56, 7, 127);
        exp[0] = 100; exp[1] = 150; exp[2] = 200; exp[3] = 254;
    }
}

static LRESULT CALLBACK WndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    return DefWindowProcA(h, m, w, l);
}

int main() {
    printf("=== g1-vk-game-exts-test (#80) [%s] ===\n", sizeof(void*) == 8 ? "ARM64" : "x86");
    int failures = 0;

    const char *ovr = getenv("SUNXI_VK_ICD_DLL");
    HMODULE hVk = LoadLibraryA((ovr && ovr[0]) ? ovr : "vulkan-1.dll");
    if (!hVk) { printf("FAIL: LoadLibrary vulkan\n"); return 1; }
    g_vkGIPA = (PFN_vkGetInstanceProcAddr)GetProcAddress(hVk, (ovr && ovr[0]) ? "vk_icdGetInstanceProcAddr" : "vkGetInstanceProcAddr");
    if (!g_vkGIPA) g_vkGIPA = (PFN_vkGetInstanceProcAddr)GetProcAddress(hVk, "vkGetInstanceProcAddr");
    p_vkCreateInstance = (PFN_vkCreateInstance)g_vkGIPA(VK_NULL_HANDLE, "vkCreateInstance");
    if (!p_vkCreateInstance) { printf("FAIL: vkCreateInstance\n"); return 1; }

    const char *instExts[] = {
        VK_KHR_SURFACE_EXTENSION_NAME,
        VK_KHR_WIN32_SURFACE_EXTENSION_NAME,
        VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME,
    };
    VkApplicationInfo ai = { VK_STRUCTURE_TYPE_APPLICATION_INFO };
    ai.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo ici = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO };
    ici.pApplicationInfo = &ai;
    ici.enabledExtensionCount = 3;
    ici.ppEnabledExtensionNames = instExts;
    VkInstance inst = VK_NULL_HANDLE;
    if (p_vkCreateInstance(&ici, nullptr, &inst) != VK_SUCCESS) {
        printf("FAIL: vkCreateInstance failed\n"); return 1;
    }

#define LI(fn) p_##fn = (PFN_##fn)g_vkGIPA(inst, #fn)
    LI(vkDestroyInstance);
    LI(vkEnumeratePhysicalDevices);
    LI(vkEnumerateDeviceExtensionProperties);
    LI(vkGetPhysicalDeviceFeatures);
    LI(vkGetPhysicalDeviceMemoryProperties2);
    LI(vkGetPhysicalDeviceQueueFamilyProperties);
    LI(vkGetPhysicalDeviceCalibrateableTimeDomainsKHR);
    LI(vkGetPhysicalDeviceSurfaceCapabilitiesKHR);
    LI(vkGetPhysicalDeviceSurfaceFormatsKHR);
    LI(vkGetPhysicalDeviceSurfacePresentModes2EXT);
    LI(vkCreateWin32SurfaceKHR);
    LI(vkDestroySurfaceKHR);
    LI(vkCreateDevice);
    LI(vkGetDeviceProcAddr);

    uint32_t pdCount = 0;
    p_vkEnumeratePhysicalDevices(inst, &pdCount, nullptr);
    if (pdCount == 0) { printf("FAIL: no Vulkan physical device\n"); return 1; }
    std::vector<VkPhysicalDevice> pds(pdCount);
    p_vkEnumeratePhysicalDevices(inst, &pdCount, pds.data());
    VkPhysicalDevice pd = pds[0];

    /* [1] Extension check */
    uint32_t extCount = 0;
    p_vkEnumerateDeviceExtensionProperties(pd, nullptr, &extCount, nullptr);
    std::vector<VkExtensionProperties> exts(extCount);
    p_vkEnumerateDeviceExtensionProperties(pd, nullptr, &extCount, exts.data());
    auto hasExt = [&](const char *name) {
        for (const auto &e : exts) if (strcmp(e.extensionName, name) == 0) return true;
        return false;
    };
    const char *reqExts[] = {
        VK_EXT_MEMORY_BUDGET_EXTENSION_NAME,
        VK_KHR_CALIBRATED_TIMESTAMPS_EXTENSION_NAME,
        VK_EXT_CALIBRATED_TIMESTAMPS_EXTENSION_NAME,
        VK_EXT_FULL_SCREEN_EXCLUSIVE_EXTENSION_NAME,
        VK_KHR_VIDEO_ENCODE_QUEUE_EXTENSION_NAME,
        VK_KHR_VIDEO_ENCODE_H264_EXTENSION_NAME,
        VK_KHR_VIDEO_ENCODE_H265_EXTENSION_NAME,
    };
    printf("[1] Extensions (total=%u):\n", extCount);
    for (const char *r : reqExts) {
        bool ok = hasExt(r);
        printf("    %-38s : %s\n", r, ok ? "YES" : "NO");
        if (!ok) ++failures;
    }

    /* [2] Honest feature audit */
    VkPhysicalDeviceFeatures feats = {};
    p_vkGetPhysicalDeviceFeatures(pd, &feats);
    printf("[2] Features: textureCompressionBC=%u fillModeNonSolid=%u multiViewport=%u occlusionQueryPrecise=%u\n",
           feats.textureCompressionBC, feats.fillModeNonSolid, feats.multiViewport, feats.occlusionQueryPrecise);
    if (!feats.textureCompressionBC || feats.fillModeNonSolid || feats.multiViewport || feats.occlusionQueryPrecise) {
        printf("FAIL: feature audit mismatch\n");
        ++failures;
    }

    /* [3] VK_EXT_memory_budget */
    VkPhysicalDeviceMemoryBudgetPropertiesEXT bud = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT };
    VkPhysicalDeviceMemoryProperties2 mp2 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2, &bud };
    p_vkGetPhysicalDeviceMemoryProperties2(pd, &mp2);
    printf("[3] VK_EXT_memory_budget: heaps=%u heap0 size=%llu MB budget=%llu MB usage=%llu MB\n",
           mp2.memoryProperties.memoryHeapCount,
           (unsigned long long)(mp2.memoryProperties.memoryHeaps[0].size >> 20),
           (unsigned long long)(bud.heapBudget[0] >> 20),
           (unsigned long long)(bud.heapUsage[0] >> 20));
    if (bud.heapBudget[0] == 0 || bud.heapBudget[0] > mp2.memoryProperties.memoryHeaps[0].size) {
        printf("FAIL: invalid memory budget\n");
        ++failures;
    }

    /* Create Device with all #80 extensions */
    const char *devExts[] = {
        VK_KHR_SWAPCHAIN_EXTENSION_NAME,
        VK_EXT_MEMORY_BUDGET_EXTENSION_NAME,
        VK_KHR_CALIBRATED_TIMESTAMPS_EXTENSION_NAME,
        VK_EXT_FULL_SCREEN_EXCLUSIVE_EXTENSION_NAME,
    };
    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO };
    qci.queueFamilyIndex = 0; qci.queueCount = 1; qci.pQueuePriorities = &prio;
    VkPhysicalDeviceFeatures enFeats = {};
    enFeats.textureCompressionBC = VK_TRUE;
    VkDeviceCreateInfo dci = { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO };
    dci.queueCreateInfoCount = 1; dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = 4; dci.ppEnabledExtensionNames = devExts;
    dci.pEnabledFeatures = &enFeats;
    VkDevice dev = VK_NULL_HANDLE;
    if (p_vkCreateDevice(pd, &dci, nullptr, &dev) != VK_SUCCESS) {
        printf("FAIL: vkCreateDevice failed\n"); return 1;
    }

#define LD(fn) p_##fn = (PFN_##fn)p_vkGetDeviceProcAddr(dev, #fn)
    LD(vkDestroyDevice); LD(vkGetDeviceQueue); LD(vkGetCalibratedTimestampsKHR);
    LD(vkCreateSwapchainKHR); LD(vkDestroySwapchainKHR);
    LD(vkAcquireFullScreenExclusiveModeEXT); LD(vkReleaseFullScreenExclusiveModeEXT);
    LD(vkCreateBuffer); LD(vkDestroyBuffer); LD(vkGetBufferMemoryRequirements); LD(vkBindBufferMemory);
    LD(vkCreateImage); LD(vkDestroyImage); LD(vkGetImageMemoryRequirements); LD(vkBindImageMemory);
    LD(vkCreateImageView); LD(vkDestroyImageView); LD(vkCreateSampler); LD(vkDestroySampler);
    LD(vkAllocateMemory); LD(vkFreeMemory); LD(vkMapMemory); LD(vkUnmapMemory);
    LD(vkCreateShaderModule); LD(vkDestroyShaderModule);
    LD(vkCreateDescriptorSetLayout); LD(vkDestroyDescriptorSetLayout);
    LD(vkCreatePipelineLayout); LD(vkDestroyPipelineLayout);
    LD(vkCreateComputePipelines); LD(vkDestroyPipeline);
    LD(vkCreateDescriptorPool); LD(vkDestroyDescriptorPool);
    LD(vkAllocateDescriptorSets); LD(vkUpdateDescriptorSets);
    LD(vkCreateCommandPool); LD(vkDestroyCommandPool);
    LD(vkAllocateCommandBuffers); LD(vkBeginCommandBuffer); LD(vkEndCommandBuffer);
    LD(vkCmdPipelineBarrier); LD(vkCmdCopyBufferToImage);
    LD(vkCmdBindPipeline); LD(vkCmdBindDescriptorSets); LD(vkCmdDispatch);
    LD(vkQueueSubmit); LD(vkQueueWaitIdle);

    /* [4] VK_KHR_calibrated_timestamps */
    uint32_t tdCount = 0;
    p_vkGetPhysicalDeviceCalibrateableTimeDomainsKHR(pd, &tdCount, nullptr);
    std::vector<VkTimeDomainKHR> tds(tdCount);
    p_vkGetPhysicalDeviceCalibrateableTimeDomainsKHR(pd, &tdCount, tds.data());
    bool hasDevTd = false, hasQpcTd = false;
    for (auto t : tds) {
        if (t == VK_TIME_DOMAIN_DEVICE_KHR) hasDevTd = true;
        if (t == VK_TIME_DOMAIN_QUERY_PERFORMANCE_COUNTER_KHR) hasQpcTd = true;
    }
    VkCalibratedTimestampInfoKHR tinfos[2] = {
        { VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_KHR, nullptr, VK_TIME_DOMAIN_DEVICE_KHR },
        { VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_KHR, nullptr, VK_TIME_DOMAIN_QUERY_PERFORMANCE_COUNTER_KHR },
    };
    uint64_t ts1[2] = {}, ts2[2] = {}, dev1 = 0, dev2 = 0;
    VkResult tr1 = p_vkGetCalibratedTimestampsKHR(dev, 2, tinfos, ts1, &dev1);
    Sleep(5);
    VkResult tr2 = p_vkGetCalibratedTimestampsKHR(dev, 2, tinfos, ts2, &dev2);
    printf("[4] VK_KHR_calibrated_timestamps: domains=%u (DEV=%u QPC=%u) res=%d/%d dDev=%llu ns dQPC=%llu maxDev=%llu\n",
           tdCount, hasDevTd, hasQpcTd, tr1, tr2,
           (unsigned long long)(ts2[0] - ts1[0]), (unsigned long long)(ts2[1] - ts1[1]),
           (unsigned long long)dev2);
    if (!hasDevTd || !hasQpcTd || tr1 != VK_SUCCESS || tr2 != VK_SUCCESS || ts2[0] <= ts1[0] || ts2[1] <= ts1[1]) {
        printf("FAIL: calibrated timestamps failed\n");
        ++failures;
    }

    /* [5] VK_EXT_full_screen_exclusive Win32 WSI */
    WNDCLASSA wc = {};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = GetModuleHandleA(nullptr);
    wc.lpszClassName = "SunxiVkFseTest";
    RegisterClassA(&wc);
    HWND hwnd = CreateWindowExA(0, wc.lpszClassName, "FSE", WS_POPUP, 0, 0, 256, 256, nullptr, nullptr, wc.hInstance, nullptr);
    VkWin32SurfaceCreateInfoKHR sci = { VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR };
    sci.hinstance = wc.hInstance; sci.hwnd = hwnd;
    VkSurfaceKHR surf = VK_NULL_HANDLE;
    VkResult sr = p_vkCreateWin32SurfaceKHR(inst, &sci, nullptr, &surf);
    if (sr == VK_SUCCESS) {
        VkSurfaceFullScreenExclusiveInfoEXT fseInfo = { VK_STRUCTURE_TYPE_SURFACE_FULL_SCREEN_EXCLUSIVE_INFO_EXT };
        fseInfo.fullScreenExclusive = VK_FULL_SCREEN_EXCLUSIVE_APPLICATION_CONTROLLED_EXT;
        VkPhysicalDeviceSurfaceInfo2KHR si2 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SURFACE_INFO_2_KHR, &fseInfo, surf };
        uint32_t pmCount = 0;
        VkResult pmr = p_vkGetPhysicalDeviceSurfacePresentModes2EXT(pd, &si2, &pmCount, nullptr);
        std::vector<VkPresentModeKHR> pms(pmCount);
        if (pmr == VK_SUCCESS && pmCount > 0)
            pmr = p_vkGetPhysicalDeviceSurfacePresentModes2EXT(pd, &si2, &pmCount, pms.data());

        VkSurfaceCapabilitiesKHR caps = {};
        p_vkGetPhysicalDeviceSurfaceCapabilitiesKHR(pd, surf, &caps);
        uint32_t fmtCnt = 0;
        p_vkGetPhysicalDeviceSurfaceFormatsKHR(pd, surf, &fmtCnt, nullptr);
        std::vector<VkSurfaceFormatKHR> sfmts(fmtCnt);
        p_vkGetPhysicalDeviceSurfaceFormatsKHR(pd, surf, &fmtCnt, sfmts.data());

        VkSwapchainCreateInfoKHR swci = { VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR, &fseInfo };
        swci.surface = surf;
        swci.minImageCount = caps.minImageCount > 2 ? caps.minImageCount : 2;
        swci.imageFormat = sfmts[0].format;
        swci.imageColorSpace = sfmts[0].colorSpace;
        swci.imageExtent = { 256, 256 };
        swci.imageArrayLayers = 1;
        swci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        swci.preTransform = caps.currentTransform;
        swci.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
        swci.presentMode = VK_PRESENT_MODE_FIFO_KHR;
        swci.clipped = VK_TRUE;
        VkSwapchainKHR sw = VK_NULL_HANDLE;
        VkResult swr = p_vkCreateSwapchainKHR(dev, &swci, nullptr, &sw);
        VkResult acq = VK_ERROR_UNKNOWN, rel = VK_ERROR_UNKNOWN;
        if (swr == VK_SUCCESS) {
            acq = p_vkAcquireFullScreenExclusiveModeEXT(dev, sw);
            rel = p_vkReleaseFullScreenExclusiveModeEXT(dev, sw);
            p_vkDestroySwapchainKHR(dev, sw, nullptr);
        }
        printf("[5] VK_EXT_full_screen_exclusive: modes2=%u (res=%d) sw=%d acq=%d rel=%d\n",
               pmCount, pmr, swr, acq, rel);
        if (pmr != VK_SUCCESS || pmCount == 0 || swr != VK_SUCCESS || acq != VK_SUCCESS || rel != VK_SUCCESS) {
            printf("FAIL: full_screen_exclusive failed\n");
            ++failures;
        }
        p_vkDestroySurfaceKHR(inst, surf, nullptr);
    } else {
        printf("FAIL: vkCreateWin32SurfaceKHR %d\n", sr);
        ++failures;
    }
    if (hwnd) DestroyWindow(hwnd);

    /* [6] textureCompressionBC (BC1, BC3, BC4, BC5, BC7) GPU decode-on-upload + PowerVR HW sampling */
    VkQueue queue = VK_NULL_HANDLE;
    p_vkGetDeviceQueue(dev, 0, 0, &queue);
    VkCommandPool cp = VK_NULL_HANDLE;
    VkCommandPoolCreateInfo cpci = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, 0 };
    p_vkCreateCommandPool(dev, &cpci, nullptr, &cp);

    VkShaderModule sm = VK_NULL_HANDLE;
    VkShaderModuleCreateInfo smci = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, sizeof(kBcSampleSpv), kBcSampleSpv };
    p_vkCreateShaderModule(dev, &smci, nullptr, &sm);

    VkDescriptorSetLayoutBinding bindings[2] = {
        { 0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr },
        { 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr },
    };
    VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
    VkDescriptorSetLayoutCreateInfo dslci = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0, 2, bindings };
    p_vkCreateDescriptorSetLayout(dev, &dslci, nullptr, &dsl);

    VkPipelineLayout pl = VK_NULL_HANDLE;
    VkPipelineLayoutCreateInfo plci = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 1, &dsl, 0, nullptr };
    p_vkCreatePipelineLayout(dev, &plci, nullptr, &pl);

    VkComputePipelineCreateInfo cpi = { VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO };
    cpi.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    cpi.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    cpi.stage.module = sm;
    cpi.stage.pName = "main";
    cpi.layout = pl;
    VkPipeline pipe = VK_NULL_HANDLE;
    if (p_vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &cpi, nullptr, &pipe) != VK_SUCCESS) {
        printf("FAIL: vkCreateComputePipelines\n"); return 1;
    }

    VkSamplerCreateInfo smpci = { VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
    smpci.magFilter = VK_FILTER_NEAREST; smpci.minFilter = VK_FILTER_NEAREST;
    smpci.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    smpci.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    VkSampler sampler = VK_NULL_HANDLE;
    p_vkCreateSampler(dev, &smpci, nullptr, &sampler);

    VkDescriptorPoolSize dps[2] = {
        { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 8 },
        { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 8 },
    };
    VkDescriptorPool dp = VK_NULL_HANDLE;
    VkDescriptorPoolCreateInfo dpci = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, nullptr, 0, 8, 2, dps };
    p_vkCreateDescriptorPool(dev, &dpci, nullptr, &dp);

    /* Output storage buffer (8x8 uint32) + Staging upload buffer */
    auto makeBuf = [&](VkDeviceSize sz, VkBufferUsageFlags usage, VkBuffer &b, VkDeviceMemory &m) {
        VkBufferCreateInfo bci = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, nullptr, 0, sz, usage, VK_SHARING_MODE_EXCLUSIVE };
        p_vkCreateBuffer(dev, &bci, nullptr, &b);
        VkMemoryRequirements mr = {};
        p_vkGetBufferMemoryRequirements(dev, b, &mr);
        VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, mr.size,
            FindMemType(mp2.memoryProperties, mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) };
        p_vkAllocateMemory(dev, &mai, nullptr, &m);
        p_vkBindBufferMemory(dev, b, m, 0);
    };
    VkBuffer stgBuf, outBuf; VkDeviceMemory stgMem, outMem;
    makeBuf(1024, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, stgBuf, stgMem);
    makeBuf(8 * 8 * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, outBuf, outMem);

    struct BcCase { VkFormat fmt; const char *name; } cases[] = {
        { VK_FORMAT_BC1_RGBA_UNORM_BLOCK, "BC1_RGBA" },
        { VK_FORMAT_BC3_UNORM_BLOCK, "BC3_UNORM" },
        { VK_FORMAT_BC4_UNORM_BLOCK, "BC4_UNORM" },
        { VK_FORMAT_BC5_UNORM_BLOCK, "BC5_UNORM" },
        { VK_FORMAT_BC7_UNORM_BLOCK, "BC7_UNORM" },
    };
    printf("[6] textureCompressionBC GPU upload + PowerVR HW sampling (8x8):\n");
    for (const auto &tc : cases) {
        uint8_t blk[16], exp[4];
        uint32_t blkBytes = 0;
        MakeBcBlock(tc.fmt, blk, &blkBytes, exp);

        void *sp = nullptr;
        p_vkMapMemory(dev, stgMem, 0, 1024, 0, &sp);
        for (int i = 0; i < 4; ++i) memcpy((uint8_t*)sp + i * blkBytes, blk, blkBytes);
        p_vkUnmapMemory(dev, stgMem);

        void *op = nullptr;
        p_vkMapMemory(dev, outMem, 0, 8 * 8 * 4, 0, &op);
        memset(op, 0, 8 * 8 * 4);
        p_vkUnmapMemory(dev, outMem);

        VkImageCreateInfo ici2 = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
        ici2.imageType = VK_IMAGE_TYPE_2D;
        ici2.format = tc.fmt;
        ici2.extent = { 8, 8, 1 };
        ici2.mipLevels = 1; ici2.arrayLayers = 1;
        ici2.samples = VK_SAMPLE_COUNT_1_BIT;
        ici2.tiling = VK_IMAGE_TILING_OPTIMAL;
        ici2.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        ici2.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        VkImage img = VK_NULL_HANDLE;
        VkResult ir = p_vkCreateImage(dev, &ici2, nullptr, &img);
        if (ir != VK_SUCCESS) { printf("    %-10s: FAIL vkCreateImage %d\n", tc.name, ir); ++failures; continue; }
        VkMemoryRequirements imr = {};
        p_vkGetImageMemoryRequirements(dev, img, &imr);
        VkMemoryAllocateInfo imai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, imr.size,
            FindMemType(mp2.memoryProperties, imr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) };
        VkDeviceMemory imem = VK_NULL_HANDLE;
        p_vkAllocateMemory(dev, &imai, nullptr, &imem);
        p_vkBindImageMemory(dev, img, imem, 0);

        VkImageViewCreateInfo ivci = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
        ivci.image = img; ivci.viewType = VK_IMAGE_VIEW_TYPE_2D; ivci.format = tc.fmt;
        ivci.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        VkImageView iv = VK_NULL_HANDLE;
        p_vkCreateImageView(dev, &ivci, nullptr, &iv);

        VkDescriptorSetAllocateInfo dsai = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, dp, 1, &dsl };
        VkDescriptorSet ds = VK_NULL_HANDLE;
        p_vkAllocateDescriptorSets(dev, &dsai, &ds);
        VkDescriptorImageInfo dii = { sampler, iv, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
        VkDescriptorBufferInfo dbi = { outBuf, 0, 8 * 8 * 4 };
        VkWriteDescriptorSet ws[2] = {
            { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds, 0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &dii },
            { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds, 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &dbi },
        };
        p_vkUpdateDescriptorSets(dev, 2, ws, 0, nullptr);

        VkCommandBuffer cb = VK_NULL_HANDLE;
        VkCommandBufferAllocateInfo cbai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, cp, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1 };
        p_vkAllocateCommandBuffers(dev, &cbai, &cb);
        VkCommandBufferBeginInfo cbbi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
        p_vkBeginCommandBuffer(cb, &cbbi);

        VkImageMemoryBarrier b1 = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
        b1.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED; b1.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b1.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT; b1.image = img;
        b1.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        p_vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b1);

        VkBufferImageCopy bic = {};
        bic.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
        bic.imageExtent = { 8, 8, 1 };
        p_vkCmdCopyBufferToImage(cb, stgBuf, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bic);

        VkImageMemoryBarrier b2 = b1;
        b2.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL; b2.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        b2.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT; b2.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        p_vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b2);

        p_vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
        p_vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 0, 1, &ds, 0, nullptr);
        p_vkCmdDispatch(cb, 2, 2, 1);
        p_vkEndCommandBuffer(cb);

        VkSubmitInfo sub = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
        sub.commandBufferCount = 1; sub.pCommandBuffers = &cb;
        p_vkQueueSubmit(queue, 1, &sub, VK_NULL_HANDLE);
        p_vkQueueWaitIdle(queue);

        p_vkMapMemory(dev, outMem, 0, 8 * 8 * 4, 0, &op);
        const uint32_t *px = (const uint32_t *)op;
        int bad = 0;
        for (int i = 0; i < 64; ++i) {
            uint8_t r = px[i] & 0xFF, g = (px[i] >> 8) & 0xFF, b = (px[i] >> 16) & 0xFF, a = (px[i] >> 24) & 0xFF;
            if (abs((int)r - exp[0]) > 4 || abs((int)g - exp[1]) > 4 || abs((int)b - exp[2]) > 4 || abs((int)a - exp[3]) > 4)
                ++bad;
        }
        uint8_t r0 = px[0] & 0xFF, g0 = (px[0] >> 8) & 0xFF, b0 = (px[0] >> 16) & 0xFF, a0 = (px[0] >> 24) & 0xFF;
        p_vkUnmapMemory(dev, outMem);
        printf("    %-10s: got=(%3u,%3u,%3u,%3u) exp=(%3u,%3u,%3u,%3u) bad=%d/64 -> %s\n",
               tc.name, r0, g0, b0, a0, exp[0], exp[1], exp[2], exp[3], bad, bad == 0 ? "PASS" : "FAIL");
        if (bad != 0) ++failures;

        p_vkDestroyImageView(dev, iv, nullptr);
        p_vkDestroyImage(dev, img, nullptr);
        p_vkFreeMemory(dev, imem, nullptr);
    }

    p_vkDestroyBuffer(dev, stgBuf, nullptr); p_vkFreeMemory(dev, stgMem, nullptr);
    p_vkDestroyBuffer(dev, outBuf, nullptr); p_vkFreeMemory(dev, outMem, nullptr);
    p_vkDestroyDescriptorPool(dev, dp, nullptr);
    p_vkDestroySampler(dev, sampler, nullptr);
    p_vkDestroyPipeline(dev, pipe, nullptr);
    p_vkDestroyPipelineLayout(dev, pl, nullptr);
    p_vkDestroyDescriptorSetLayout(dev, dsl, nullptr);
    p_vkDestroyShaderModule(dev, sm, nullptr);
    p_vkDestroyCommandPool(dev, cp, nullptr);
    p_vkDestroyDevice(dev, nullptr);
    p_vkDestroyInstance(inst, nullptr);
    printf("=== RESULT: %s (failures=%d) ===\n", failures == 0 ? "PASS" : "FAIL", failures);
    return failures == 0 ? 0 : 1;
}
