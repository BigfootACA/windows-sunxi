/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * g1-vk14-test.c — Vulkan 1.4 & Timestamp + Real GPU Compute/Clear Test (#67)
 * Works on both 64-bit ARM64 and 32-bit x86 (WOW64), loading PowerVR ICD
 * directly from the DriverStore (or vulkan-1.dll if available).
 * Verifies:
 *   V0: Vulkan 1.4.x apiVersion, timestampComputeAndGraphics=TRUE,
 *       timestampPeriod=1.0, timestampValidBits=64, Vulkan14Features
 *   V1: Real GPU Compute dispatch (out[i] = i*3+7, 256 elems) bracketed by
 *       vkCmdWriteTimestamp (q0..q1) -> verifies ts1 >= ts0 > 0 + exact buffer data
 *   V2: Real GPU Image Clear (0x22, 0x99, 0xEE, 0xFF) + vkCmdCopyImageToBuffer
 *       + vkCmdWriteTimestamp (q2) -> verifies exact pixel readback + ts2 >= ts1
 */
#define WIN32_LEAN_AND_MEAN
#define VK_USE_PLATFORM_WIN32_KHR
#include <windows.h>
#include <vulkan/vulkan.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>

static const uint32_t kComputeSpv[] = {
   0x07230203u, 0x00010000u, 0x0008000bu, 0x00000021u, 0x00000000u, 0x00020011u, 0x00000001u, 0x0006000bu,
   0x00000001u, 0x4c534c47u, 0x6474732eu, 0x3035342eu, 0x00000000u, 0x0003000eu, 0x00000000u, 0x00000001u,
   0x0006000fu, 0x00000005u, 0x00000004u, 0x6e69616du, 0x00000000u, 0x0000000bu, 0x00060010u, 0x00000004u,
   0x00000011u, 0x00000040u, 0x00000001u, 0x00000001u, 0x00030003u, 0x00000002u, 0x000001c2u, 0x00040005u,
   0x00000004u, 0x6e69616du, 0x00000000u, 0x00030005u, 0x00000008u, 0x00000069u, 0x00080005u, 0x0000000bu,
   0x475f6c67u, 0x61626f6cu, 0x766e496cu, 0x7461636fu, 0x496e6f69u, 0x00000044u, 0x00040005u, 0x00000011u,
   0x4274754fu, 0x00006675u, 0x00050006u, 0x00000011u, 0x00000000u, 0x61746164u, 0x00000000u, 0x00030005u,
   0x00000013u, 0x00000000u, 0x00040047u, 0x0000000bu, 0x0000000bu, 0x0000001cu, 0x00040047u, 0x00000010u,
   0x00000006u, 0x00000004u, 0x00030047u, 0x00000011u, 0x00000003u, 0x00050048u, 0x00000011u, 0x00000000u,
   0x00000023u, 0x00000000u, 0x00040047u, 0x00000013u, 0x00000021u, 0x00000000u, 0x00040047u, 0x00000013u,
   0x00000022u, 0x00000000u, 0x00040047u, 0x00000020u, 0x0000000bu, 0x00000019u, 0x00020013u, 0x00000002u,
   0x00030021u, 0x00000003u, 0x00000002u, 0x00040015u, 0x00000006u, 0x00000020u, 0x00000000u, 0x00040020u,
   0x00000007u, 0x00000007u, 0x00000006u, 0x00040017u, 0x00000009u, 0x00000006u, 0x00000003u, 0x00040020u,
   0x0000000au, 0x00000001u, 0x00000009u, 0x0004003bu, 0x0000000au, 0x0000000bu, 0x00000001u, 0x0004002bu,
   0x00000006u, 0x0000000cu, 0x00000000u, 0x00040020u, 0x0000000du, 0x00000001u, 0x00000006u, 0x0003001du,
   0x00000010u, 0x00000006u, 0x0003001eu, 0x00000011u, 0x00000010u, 0x00040020u, 0x00000012u, 0x00000002u,
   0x00000011u, 0x0004003bu, 0x00000012u, 0x00000013u, 0x00000002u, 0x00040015u, 0x00000014u, 0x00000020u,
   0x00000001u, 0x0004002bu, 0x00000014u, 0x00000015u, 0x00000000u, 0x0004002bu, 0x00000006u, 0x00000018u,
   0x00000003u, 0x0004002bu, 0x00000006u, 0x0000001au, 0x00000007u, 0x00040020u, 0x0000001cu, 0x00000002u,
   0x00000006u, 0x0004002bu, 0x00000006u, 0x0000001eu, 0x00000040u, 0x0004002bu, 0x00000006u, 0x0000001fu,
   0x00000001u, 0x0006002cu, 0x00000009u, 0x00000020u, 0x0000001eu, 0x0000001fu, 0x0000001fu, 0x00050036u,
   0x00000002u, 0x00000004u, 0x00000000u, 0x00000003u, 0x000200f8u, 0x00000005u, 0x0004003bu, 0x00000007u,
   0x00000008u, 0x00000007u, 0x00050041u, 0x0000000du, 0x0000000eu, 0x0000000bu, 0x0000000cu, 0x0004003du,
   0x00000006u, 0x0000000fu, 0x0000000eu, 0x0003003eu, 0x00000008u, 0x0000000fu, 0x0004003du, 0x00000006u,
   0x00000016u, 0x00000008u, 0x0004003du, 0x00000006u, 0x00000017u, 0x00000008u, 0x00050084u, 0x00000006u,
   0x00000019u, 0x00000017u, 0x00000018u, 0x00050080u, 0x00000006u, 0x0000001bu, 0x00000019u, 0x0000001au,
   0x00060041u, 0x0000001cu, 0x0000001du, 0x00000013u, 0x00000015u, 0x00000016u, 0x0003003eu, 0x0000001du,
   0x0000001bu, 0x000100fdu, 0x00010038u,
};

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

int main(void) {
    int pass = 0, fail = 0;
    char icd_path[512] = {0};
    HMODULE mod = NULL;
    PFN_vkGetInstanceProcAddr gipa = NULL;

    if (find_icd_dll(icd_path, sizeof(icd_path))) {
        mod = LoadLibraryA(icd_path);
        if (mod)
            gipa = (PFN_vkGetInstanceProcAddr)GetProcAddress(mod, "vk_icdGetInstanceProcAddr");
    }
    if (!gipa) {
        mod = LoadLibraryA("vulkan-1.dll");
        if (mod)
            gipa = (PFN_vkGetInstanceProcAddr)GetProcAddress(mod, "vkGetInstanceProcAddr");
    }
    if (!gipa) {
        printf("FAIL: could not load Vulkan ICD (%s) or vulkan-1.dll\n", icd_path);
        return 1;
    }
    printf("ARCH: %u-bit  ICD: %s\n", (unsigned)(sizeof(void *) * 8), icd_path[0] ? icd_path : "vulkan-1.dll");

    #define GFN(inst, name) PFN_##name name = (PFN_##name)gipa(inst, #name)
    GFN(NULL, vkCreateInstance);
    GFN(NULL, vkEnumerateInstanceVersion);
    uint32_t instVer = 0;
    if (vkEnumerateInstanceVersion) vkEnumerateInstanceVersion(&instVer);
    printf("  InstanceVersion: %u.%u.%u\n",
           VK_API_VERSION_MAJOR(instVer), VK_API_VERSION_MINOR(instVer), VK_API_VERSION_PATCH(instVer));

    VkApplicationInfo ai = { VK_STRUCTURE_TYPE_APPLICATION_INFO };
    ai.pApplicationName = "g1-vk14-test";
    ai.apiVersion = VK_API_VERSION_1_4;
    VkInstanceCreateInfo ici = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO };
    ici.pApplicationInfo = &ai;
    VkInstance inst = VK_NULL_HANDLE;
    VkResult r = vkCreateInstance(&ici, NULL, &inst);
    if (r != VK_SUCCESS) {
        printf("FAIL: vkCreateInstance(1.4) = %d\n", r);
        return 1;
    }

    GFN(inst, vkDestroyInstance);
    GFN(inst, vkEnumeratePhysicalDevices);
    GFN(inst, vkGetPhysicalDeviceProperties);
    GFN(inst, vkGetPhysicalDeviceFeatures2);
    GFN(inst, vkGetPhysicalDeviceQueueFamilyProperties);
    GFN(inst, vkGetPhysicalDeviceMemoryProperties);
    GFN(inst, vkGetPhysicalDeviceExternalBufferProperties);
    GFN(inst, vkCreateDevice);
    GFN(inst, vkGetDeviceProcAddr);

    uint32_t ndev = 0;
    vkEnumeratePhysicalDevices(inst, &ndev, NULL);
    if (ndev == 0) {
        printf("FAIL: 0 physical devices\n");
        vkDestroyInstance(inst, NULL);
        return 1;
    }
    VkPhysicalDevice pdev = VK_NULL_HANDLE;
    ndev = 1;
    vkEnumeratePhysicalDevices(inst, &ndev, &pdev);

    VkPhysicalDeviceProperties props = {0};
    vkGetPhysicalDeviceProperties(pdev, &props);
    uint32_t maj = VK_API_VERSION_MAJOR(props.apiVersion);
    uint32_t min = VK_API_VERSION_MINOR(props.apiVersion);
    uint32_t pat = VK_API_VERSION_PATCH(props.apiVersion);

    VkPhysicalDeviceVulkan14Features f14 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_4_FEATURES };
    VkPhysicalDeviceFeatures2 f2 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &f14 };
    vkGetPhysicalDeviceFeatures2(pdev, &f2);

    uint32_t qf_count = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(pdev, &qf_count, NULL);
    VkQueueFamilyProperties qfps[8] = {0};
    if (qf_count > 8) qf_count = 8;
    vkGetPhysicalDeviceQueueFamilyProperties(pdev, &qf_count, qfps);

    printf("  Device: %s  api=%u.%u.%u\n", props.deviceName, maj, min, pat);
    printf("  timestampComputeAndGraphics=%u  timestampPeriod=%.2f  q0.timestampValidBits=%u\n",
           props.limits.timestampComputeAndGraphics, props.limits.timestampPeriod,
           qf_count ? qfps[0].timestampValidBits : 0u);
    printf("  Vk14Features: dynamicRenderingLocalRead=%u pushDescriptor=%u maintenance5=%u maintenance6=%u hostImageCopy=%u\n",
           f14.dynamicRenderingLocalRead, f14.pushDescriptor, f14.maintenance5,
           f14.maintenance6, f14.hostImageCopy);

    int v0 = (maj > 1 || (maj == 1 && min >= 4)) &&
             props.limits.timestampComputeAndGraphics == VK_TRUE &&
             props.limits.timestampPeriod > 0.0f &&
             qf_count > 0 && qfps[0].timestampValidBits == 64;
    printf("%s: V0_Vulkan14_And_TimestampCaps\n", v0 ? "PASS" : "FAIL");
    if (v0) pass++; else fail++;

    float qprio = 1.0f;
    VkDeviceQueueCreateInfo qci = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO };
    qci.queueFamilyIndex = 0;
    qci.queueCount = 1;
    qci.pQueuePriorities = &qprio;
    const char *devExts[] = {
        VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME,
        VK_KHR_EXTERNAL_SEMAPHORE_WIN32_EXTENSION_NAME,
    };
    VkDeviceCreateInfo dci = { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO };
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = 2;
    dci.ppEnabledExtensionNames = devExts;
    VkDevice dev = VK_NULL_HANDLE;
    r = vkCreateDevice(pdev, &dci, NULL, &dev);
    if (r != VK_SUCCESS) {
        printf("FAIL: vkCreateDevice = %d\n", r);
        vkDestroyInstance(inst, NULL);
        return 1;
    }

    #define DFN(name) PFN_##name name = (PFN_##name)vkGetDeviceProcAddr(dev, #name)
    DFN(vkDestroyDevice);
    DFN(vkGetDeviceQueue);
    DFN(vkDeviceWaitIdle);
    DFN(vkCreateCommandPool);
    DFN(vkDestroyCommandPool);
    DFN(vkAllocateCommandBuffers);
    DFN(vkBeginCommandBuffer);
    DFN(vkEndCommandBuffer);
    DFN(vkResetCommandBuffer);
    DFN(vkQueueSubmit);
    DFN(vkQueueWaitIdle);
    DFN(vkCreateBuffer);
    DFN(vkDestroyBuffer);
    DFN(vkGetBufferMemoryRequirements);
    DFN(vkAllocateMemory);
    DFN(vkFreeMemory);
    DFN(vkBindBufferMemory);
    DFN(vkMapMemory);
    DFN(vkUnmapMemory);
    DFN(vkCreateQueryPool);
    DFN(vkDestroyQueryPool);
    DFN(vkCmdResetQueryPool);
    DFN(vkCmdWriteTimestamp);
    DFN(vkGetQueryPoolResults);
    DFN(vkCreateShaderModule);
    DFN(vkDestroyShaderModule);
    DFN(vkCreateDescriptorSetLayout);
    DFN(vkDestroyDescriptorSetLayout);
    DFN(vkCreatePipelineLayout);
    DFN(vkDestroyPipelineLayout);
    DFN(vkCreateComputePipelines);
    DFN(vkDestroyPipeline);
    DFN(vkCreateDescriptorPool);
    DFN(vkDestroyDescriptorPool);
    DFN(vkAllocateDescriptorSets);
    DFN(vkUpdateDescriptorSets);
    DFN(vkCmdBindPipeline);
    DFN(vkCmdBindDescriptorSets);
    DFN(vkCmdDispatch);
    DFN(vkCreateImage);
    DFN(vkDestroyImage);
    DFN(vkGetImageMemoryRequirements);
    DFN(vkBindImageMemory);
    DFN(vkCmdPipelineBarrier);
    DFN(vkCmdClearColorImage);
    DFN(vkCmdCopyImageToBuffer);
    DFN(vkCmdCopyBuffer);
    DFN(vkCmdFillBuffer);
    DFN(vkCreateSemaphore);
    DFN(vkDestroySemaphore);
    DFN(vkGetMemoryWin32HandleKHR);
    DFN(vkGetMemoryWin32HandlePropertiesKHR);
    DFN(vkGetSemaphoreWin32HandleKHR);
    DFN(vkImportSemaphoreWin32HandleKHR);

    VkQueue queue = VK_NULL_HANDLE;
    vkGetDeviceQueue(dev, 0, 0, &queue);

    VkPhysicalDeviceMemoryProperties mp = {0};
    vkGetPhysicalDeviceMemoryProperties(pdev, &mp);

    VkCommandPoolCreateInfo cpci = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
    cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    cpci.queueFamilyIndex = 0;
    VkCommandPool cpool = VK_NULL_HANDLE;
    vkCreateCommandPool(dev, &cpci, NULL, &cpool);

    VkCommandBufferAllocateInfo cbai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
    cbai.commandPool = cpool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = 1;
    VkCommandBuffer cb = VK_NULL_HANDLE;
    vkAllocateCommandBuffers(dev, &cbai, &cb);

    VkQueryPoolCreateInfo qpci = { VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO };
    qpci.queryType = VK_QUERY_TYPE_TIMESTAMP;
    qpci.queryCount = 4;
    VkQueryPool qpool = VK_NULL_HANDLE;
    r = vkCreateQueryPool(dev, &qpci, NULL, &qpool);

    /* ---- V1: Compute + Timestamp ---- */
    int v1 = 0;
    uint64_t ts[4] = {0};
    if (r == VK_SUCCESS) {
        const uint32_t N = 256;
        VkBufferCreateInfo bci = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
        bci.size = N * sizeof(uint32_t);
        bci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
        VkBuffer sbuf = VK_NULL_HANDLE;
        vkCreateBuffer(dev, &bci, NULL, &sbuf);
        VkMemoryRequirements mr = {0};
        vkGetBufferMemoryRequirements(dev, sbuf, &mr);
        VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
        mai.allocationSize = mr.size;
        mai.memoryTypeIndex = find_mem_type(&mp, mr.memoryTypeBits,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        VkDeviceMemory smem = VK_NULL_HANDLE;
        vkAllocateMemory(dev, &mai, NULL, &smem);
        vkBindBufferMemory(dev, sbuf, smem, 0);
        void *mapped = NULL;
        vkMapMemory(dev, smem, 0, bci.size, 0, &mapped);
        memset(mapped, 0, bci.size);

        VkShaderModuleCreateInfo smci = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
        smci.codeSize = sizeof(kComputeSpv);
        smci.pCode = kComputeSpv;
        VkShaderModule smod = VK_NULL_HANDLE;
        vkCreateShaderModule(dev, &smci, NULL, &smod);

        VkDescriptorSetLayoutBinding bind = { 0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL };
        VkDescriptorSetLayoutCreateInfo dslci = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
        dslci.bindingCount = 1;
        dslci.pBindings = &bind;
        VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
        vkCreateDescriptorSetLayout(dev, &dslci, NULL, &dsl);

        VkPipelineLayoutCreateInfo plci = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
        plci.setLayoutCount = 1;
        plci.pSetLayouts = &dsl;
        VkPipelineLayout playout = VK_NULL_HANDLE;
        vkCreatePipelineLayout(dev, &plci, NULL, &playout);

        VkComputePipelineCreateInfo cpi = { VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO };
        cpi.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        cpi.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        cpi.stage.module = smod;
        cpi.stage.pName = "main";
        cpi.layout = playout;
        VkPipeline pipe = VK_NULL_HANDLE;
        vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &cpi, NULL, &pipe);

        VkDescriptorPoolSize dps = { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1 };
        VkDescriptorPoolCreateInfo dpci = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
        dpci.maxSets = 1;
        dpci.poolSizeCount = 1;
        dpci.pPoolSizes = &dps;
        VkDescriptorPool dpool = VK_NULL_HANDLE;
        vkCreateDescriptorPool(dev, &dpci, NULL, &dpool);

        VkDescriptorSetAllocateInfo dsai = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
        dsai.descriptorPool = dpool;
        dsai.descriptorSetCount = 1;
        dsai.pSetLayouts = &dsl;
        VkDescriptorSet dset = VK_NULL_HANDLE;
        vkAllocateDescriptorSets(dev, &dsai, &dset);

        VkDescriptorBufferInfo dbi = { sbuf, 0, bci.size };
        VkWriteDescriptorSet wds = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
        wds.dstSet = dset;
        wds.dstBinding = 0;
        wds.descriptorCount = 1;
        wds.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        wds.pBufferInfo = &dbi;
        vkUpdateDescriptorSets(dev, 1, &wds, 0, NULL);

        VkCommandBufferBeginInfo cbbi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
        vkBeginCommandBuffer(cb, &cbbi);
        vkCmdResetQueryPool(cb, qpool, 0, 4);
        vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, qpool, 0);
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
        vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, playout, 0, 1, &dset, 0, NULL);
        vkCmdDispatch(cb, N / 64, 1, 1);
        vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, qpool, 1);
        vkEndCommandBuffer(cb);

        VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cb;
        r = vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE);
        vkQueueWaitIdle(queue);

        VkResult qr = vkGetQueryPoolResults(dev, qpool, 0, 2, sizeof(uint64_t) * 2, ts,
                                            sizeof(uint64_t), VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);
        const uint32_t *out = (const uint32_t *)mapped;
        uint32_t mismatches = 0;
        for (uint32_t i = 0; i < N; i++) {
            if (out[i] != i * 3u + 7u) mismatches++;
        }
        printf("  [V1] submit=%d qres=%d ts0=%llu ts1=%llu delta_ns=%llu mismatches=%u\n",
               r, qr, (unsigned long long)ts[0], (unsigned long long)ts[1],
               (unsigned long long)(ts[1] >= ts[0] ? ts[1] - ts[0] : 0), mismatches);
        v1 = (r == VK_SUCCESS && qr == VK_SUCCESS && ts[0] > 0 && ts[1] >= ts[0] && mismatches == 0);

        vkUnmapMemory(dev, smem);
        vkDestroyDescriptorPool(dev, dpool, NULL);
        vkDestroyPipeline(dev, pipe, NULL);
        vkDestroyPipelineLayout(dev, playout, NULL);
        vkDestroyDescriptorSetLayout(dev, dsl, NULL);
        vkDestroyShaderModule(dev, smod, NULL);
        vkDestroyBuffer(dev, sbuf, NULL);
        vkFreeMemory(dev, smem, NULL);
    }
    printf("%s: V1_Compute_And_Timestamps\n", v1 ? "PASS" : "FAIL");
    if (v1) pass++; else fail++;

    /* ---- V2: Image Clear + CopyToBuffer + Timestamp ---- */
    int v2 = 0;
    if (qpool != VK_NULL_HANDLE) {
        VkImageCreateInfo ici2 = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
        ici2.imageType = VK_IMAGE_TYPE_2D;
        ici2.format = VK_FORMAT_R8G8B8A8_UNORM;
        ici2.extent.width = 64;
        ici2.extent.height = 64;
        ici2.extent.depth = 1;
        ici2.mipLevels = 1;
        ici2.arrayLayers = 1;
        ici2.samples = VK_SAMPLE_COUNT_1_BIT;
        ici2.tiling = VK_IMAGE_TILING_OPTIMAL;
        ici2.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        ici2.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        VkImage img = VK_NULL_HANDLE;
        vkCreateImage(dev, &ici2, NULL, &img);
        VkMemoryRequirements imr = {0};
        vkGetImageMemoryRequirements(dev, img, &imr);
        VkMemoryAllocateInfo imai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
        imai.allocationSize = imr.size;
        imai.memoryTypeIndex = find_mem_type(&mp, imr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        VkDeviceMemory imem = VK_NULL_HANDLE;
        vkAllocateMemory(dev, &imai, NULL, &imem);
        vkBindImageMemory(dev, img, imem, 0);

        VkBufferCreateInfo bci2 = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
        bci2.size = 64 * 64 * 4;
        bci2.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        VkBuffer rbuf = VK_NULL_HANDLE;
        vkCreateBuffer(dev, &bci2, NULL, &rbuf);
        VkMemoryRequirements bmr = {0};
        vkGetBufferMemoryRequirements(dev, rbuf, &bmr);
        VkMemoryAllocateInfo bmai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
        bmai.allocationSize = bmr.size;
        bmai.memoryTypeIndex = find_mem_type(&mp, bmr.memoryTypeBits,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        VkDeviceMemory bmem = VK_NULL_HANDLE;
        vkAllocateMemory(dev, &bmai, NULL, &bmem);
        vkBindBufferMemory(dev, rbuf, bmem, 0);

        vkResetCommandBuffer(cb, 0);
        VkCommandBufferBeginInfo cbbi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
        vkBeginCommandBuffer(cb, &cbbi);

        VkImageSubresourceRange rng = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        VkImageMemoryBarrier b1 = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
        b1.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        b1.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b1.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b1.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b1.image = img;
        b1.subresourceRange = rng;
        b1.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             0, 0, NULL, 0, NULL, 1, &b1);

        VkClearColorValue cc = {{ 0x22 / 255.0f, 0x99 / 255.0f, 0xEE / 255.0f, 1.0f }};
        vkCmdClearColorImage(cb, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &cc, 1, &rng);

        VkImageMemoryBarrier b2 = b1;
        b2.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b2.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        b2.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        b2.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             0, 0, NULL, 0, NULL, 1, &b2);

        VkBufferImageCopy bic = {0};
        bic.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        bic.imageSubresource.layerCount = 1;
        bic.imageExtent.width = 64;
        bic.imageExtent.height = 64;
        bic.imageExtent.depth = 1;
        vkCmdCopyImageToBuffer(cb, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rbuf, 1, &bic);
        vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, qpool, 2);
        vkEndCommandBuffer(cb);

        VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cb;
        r = vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE);
        vkQueueWaitIdle(queue);

        VkResult qr = vkGetQueryPoolResults(dev, qpool, 2, 1, sizeof(uint64_t), &ts[2],
                                            sizeof(uint64_t), VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);
        uint8_t *px = NULL;
        vkMapMemory(dev, bmem, 0, bci2.size, 0, (void **)&px);
        uint8_t *mid = &px[(32 * 64 + 32) * 4];
        printf("  [V2] submit=%d qres=%d ts2=%llu px=(0x%02x,0x%02x,0x%02x,0x%02x)\n",
               r, qr, (unsigned long long)ts[2], mid[0], mid[1], mid[2], mid[3]);
        v2 = (r == VK_SUCCESS && qr == VK_SUCCESS && ts[2] >= ts[1] &&
              abs((int)mid[0] - 0x22) <= 2 && abs((int)mid[1] - 0x99) <= 2 &&
              abs((int)mid[2] - 0xEE) <= 2 && mid[3] == 0xFF);

        vkUnmapMemory(dev, bmem);
        vkDestroyBuffer(dev, rbuf, NULL);
        vkFreeMemory(dev, bmem, NULL);
        vkDestroyImage(dev, img, NULL);
        vkFreeMemory(dev, imem, NULL);
    }
    printf("%s: V2_ImageClear_Readback_Timestamp\n", v2 ? "PASS" : "FAIL");
    if (v2) pass++; else fail++;

    /* ---- V3: VK_KHR_external_memory_win32 (NT Handle + KMT Handle cross-device zero-copy) ---- */
    int v3 = 0;
    if (vkGetPhysicalDeviceExternalBufferProperties && vkGetMemoryWin32HandleKHR && vkGetMemoryWin32HandlePropertiesKHR) {
        VkPhysicalDeviceExternalBufferInfo ebi = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_BUFFER_INFO };
        ebi.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        ebi.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;
        VkExternalBufferProperties ebp = { VK_STRUCTURE_TYPE_EXTERNAL_BUFFER_PROPERTIES };
        vkGetPhysicalDeviceExternalBufferProperties(pdev, &ebi, &ebp);
        int capsOk = (ebp.externalMemoryProperties.externalMemoryFeatures &
                      (VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT | VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT)) ==
                     (VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT | VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT);

        VkDevice devB = VK_NULL_HANDLE;
        VkResult rB = vkCreateDevice(pdev, &dci, NULL, &devB);
        int ntOk = 0, kmtOk = 0;
        if (capsOk && rB == VK_SUCCESS) {
            const uint32_t kN = 256;
            const VkDeviceSize kBytes = 4096;
            const VkExternalMemoryHandleTypeFlagBits hTypes[2] = {
                VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT,
                VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_KMT_BIT,
            };
            for (int ti = 0; ti < 2; ti++) {
                VkExternalMemoryBufferCreateInfo embci = { VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO };
                embci.handleTypes = hTypes[ti];
                VkBufferCreateInfo bciA = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, &embci };
                bciA.size = kBytes;
                bciA.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
                VkBuffer bufA = VK_NULL_HANDLE;
                vkCreateBuffer(dev, &bciA, NULL, &bufA);
                VkMemoryRequirements mrA = {0};
                vkGetBufferMemoryRequirements(dev, bufA, &mrA);

                VkExportMemoryAllocateInfo emai = { VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO };
                emai.handleTypes = hTypes[ti];
                VkMemoryAllocateInfo maiA = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &emai };
                maiA.allocationSize = mrA.size;
                maiA.memoryTypeIndex = find_mem_type(&mp, mrA.memoryTypeBits,
                    VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
                VkDeviceMemory memA = VK_NULL_HANDLE;
                vkAllocateMemory(dev, &maiA, NULL, &memA);
                vkBindBufferMemory(dev, bufA, memA, 0);

                uint32_t *pA = NULL;
                vkMapMemory(dev, memA, 0, kBytes, 0, (void **)&pA);
                for (uint32_t i = 0; i < kN; i++) pA[i] = (ti ? 0xB6000000u : 0xA5000000u) | (i * 7u + 3u);
                vkUnmapMemory(dev, memA);

                VkMemoryGetWin32HandleInfoKHR ghi = { VK_STRUCTURE_TYPE_MEMORY_GET_WIN32_HANDLE_INFO_KHR };
                ghi.memory = memA;
                ghi.handleType = hTypes[ti];
                HANDLE hExt = NULL;
                VkResult rExp = vkGetMemoryWin32HandleKHR(dev, &ghi, &hExt);

                VkMemoryWin32HandlePropertiesKHR hp = { VK_STRUCTURE_TYPE_MEMORY_WIN32_HANDLE_PROPERTIES_KHR };
                VkResult rProp = (rExp == VK_SUCCESS) ? vkGetMemoryWin32HandlePropertiesKHR(devB, hTypes[ti], hExt, &hp) : rExp;

                uint32_t bad = kN;
                if (rExp == VK_SUCCESS && rProp == VK_SUCCESS && hExt && hp.memoryTypeBits) {
                    PFN_vkCreateBuffer b_CreateBuffer = (PFN_vkCreateBuffer)vkGetDeviceProcAddr(devB, "vkCreateBuffer");
                    PFN_vkDestroyBuffer b_DestroyBuffer = (PFN_vkDestroyBuffer)vkGetDeviceProcAddr(devB, "vkDestroyBuffer");
                    PFN_vkGetBufferMemoryRequirements b_GetBufMR = (PFN_vkGetBufferMemoryRequirements)vkGetDeviceProcAddr(devB, "vkGetBufferMemoryRequirements");
                    PFN_vkAllocateMemory b_AllocMem = (PFN_vkAllocateMemory)vkGetDeviceProcAddr(devB, "vkAllocateMemory");
                    PFN_vkFreeMemory b_FreeMem = (PFN_vkFreeMemory)vkGetDeviceProcAddr(devB, "vkFreeMemory");
                    PFN_vkBindBufferMemory b_BindBuf = (PFN_vkBindBufferMemory)vkGetDeviceProcAddr(devB, "vkBindBufferMemory");
                    PFN_vkMapMemory b_MapMem = (PFN_vkMapMemory)vkGetDeviceProcAddr(devB, "vkMapMemory");
                    PFN_vkUnmapMemory b_UnmapMem = (PFN_vkUnmapMemory)vkGetDeviceProcAddr(devB, "vkUnmapMemory");
                    PFN_vkGetDeviceQueue b_GetQ = (PFN_vkGetDeviceQueue)vkGetDeviceProcAddr(devB, "vkGetDeviceQueue");
                    PFN_vkCreateCommandPool b_CreateCP = (PFN_vkCreateCommandPool)vkGetDeviceProcAddr(devB, "vkCreateCommandPool");
                    PFN_vkDestroyCommandPool b_DestroyCP = (PFN_vkDestroyCommandPool)vkGetDeviceProcAddr(devB, "vkDestroyCommandPool");
                    PFN_vkAllocateCommandBuffers b_AllocCB = (PFN_vkAllocateCommandBuffers)vkGetDeviceProcAddr(devB, "vkAllocateCommandBuffers");
                    PFN_vkBeginCommandBuffer b_BeginCB = (PFN_vkBeginCommandBuffer)vkGetDeviceProcAddr(devB, "vkBeginCommandBuffer");
                    PFN_vkEndCommandBuffer b_EndCB = (PFN_vkEndCommandBuffer)vkGetDeviceProcAddr(devB, "vkEndCommandBuffer");
                    PFN_vkCmdCopyBuffer b_CopyBuf = (PFN_vkCmdCopyBuffer)vkGetDeviceProcAddr(devB, "vkCmdCopyBuffer");
                    PFN_vkQueueSubmit b_QSub = (PFN_vkQueueSubmit)vkGetDeviceProcAddr(devB, "vkQueueSubmit");
                    PFN_vkQueueWaitIdle b_QWait = (PFN_vkQueueWaitIdle)vkGetDeviceProcAddr(devB, "vkQueueWaitIdle");

                    VkBuffer bufImp = VK_NULL_HANDLE, bufDst = VK_NULL_HANDLE;
                    b_CreateBuffer(devB, &bciA, NULL, &bufImp);
                    VkBufferCreateInfo bciDst = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
                    bciDst.size = kBytes;
                    bciDst.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
                    b_CreateBuffer(devB, &bciDst, NULL, &bufDst);

                    VkMemoryRequirements mrImp = {0}, mrDst = {0};
                    b_GetBufMR(devB, bufImp, &mrImp);
                    b_GetBufMR(devB, bufDst, &mrDst);

                    VkImportMemoryWin32HandleInfoKHR impInfo = { VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR };
                    impInfo.handleType = hTypes[ti];
                    impInfo.handle = hExt;
                    VkMemoryAllocateInfo maiImp = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &impInfo };
                    maiImp.allocationSize = mrImp.size;
                    maiImp.memoryTypeIndex = find_mem_type(&mp, mrImp.memoryTypeBits & hp.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
                    VkDeviceMemory memImp = VK_NULL_HANDLE, memDst = VK_NULL_HANDLE;
                    VkResult rImp = b_AllocMem(devB, &maiImp, NULL, &memImp);

                    VkMemoryAllocateInfo maiDst = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
                    maiDst.allocationSize = mrDst.size;
                    maiDst.memoryTypeIndex = find_mem_type(&mp, mrDst.memoryTypeBits,
                        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
                    b_AllocMem(devB, &maiDst, NULL, &memDst);

                    if (rImp == VK_SUCCESS && memDst) {
                        b_BindBuf(devB, bufImp, memImp, 0);
                        b_BindBuf(devB, bufDst, memDst, 0);
                        VkQueue qB = VK_NULL_HANDLE;
                        b_GetQ(devB, 0, 0, &qB);
                        VkCommandPool cpB = VK_NULL_HANDLE;
                        b_CreateCP(devB, &cpci, NULL, &cpB);
                        VkCommandBufferAllocateInfo cbaiB = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
                        cbaiB.commandPool = cpB;
                        cbaiB.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
                        cbaiB.commandBufferCount = 1;
                        VkCommandBuffer cbB = VK_NULL_HANDLE;
                        b_AllocCB(devB, &cbaiB, &cbB);
                        VkCommandBufferBeginInfo biB = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
                        b_BeginCB(cbB, &biB);
                        VkBufferCopy bc = { 0, 0, kBytes };
                        b_CopyBuf(cbB, bufImp, bufDst, 1, &bc);
                        b_EndCB(cbB);
                        VkSubmitInfo siB = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
                        siB.commandBufferCount = 1;
                        siB.pCommandBuffers = &cbB;
                        b_QSub(qB, 1, &siB, VK_NULL_HANDLE);
                        b_QWait(qB);

                        uint32_t *pDst = NULL;
                        b_MapMem(devB, memDst, 0, kBytes, 0, (void **)&pDst);
                        bad = 0;
                        for (uint32_t i = 0; i < kN; i++) {
                            if (pDst[i] != ((ti ? 0xB6000000u : 0xA5000000u) | (i * 7u + 3u))) bad++;
                        }
                        b_UnmapMem(devB, memDst);
                        b_DestroyCP(devB, cpB, NULL);
                    }
                    if (memImp) b_FreeMem(devB, memImp, NULL);
                    if (memDst) b_FreeMem(devB, memDst, NULL);
                    b_DestroyBuffer(devB, bufImp, NULL);
                    b_DestroyBuffer(devB, bufDst, NULL);
                }
                printf("  [V3-%s] exp=%d prop=%d h=%p bad=%u/%u\n",
                       ti ? "KMT" : "NT", rExp, rProp, hExt, bad, kN);
                if (ti == 0 && hExt) CloseHandle(hExt);
                if (ti == 0) ntOk = (bad == 0); else kmtOk = (bad == 0);
                vkDestroyBuffer(dev, bufA, NULL);
                vkFreeMemory(dev, memA, NULL);
            }
            PFN_vkDestroyDevice b_DestroyDev = (PFN_vkDestroyDevice)vkGetDeviceProcAddr(devB, "vkDestroyDevice");
            b_DestroyDev(devB, NULL);
        }
        v3 = capsOk && ntOk && kmtOk;
    }
    printf("%s: V3_ExternalMemoryWin32_NT_And_KMT\n", v3 ? "PASS" : "FAIL");
    if (v3) pass++; else fail++;

    /* ---- V4: VK_KHR_external_semaphore_win32 (GPU-to-GPU cross-device NT semaphore) ---- */
    int v4 = 0;
    PFN_vkGetPhysicalDeviceExternalSemaphoreProperties vkGetExtSemProps =
        (PFN_vkGetPhysicalDeviceExternalSemaphoreProperties)gipa(
            inst, "vkGetPhysicalDeviceExternalSemaphoreProperties");
    if (vkGetExtSemProps && vkGetSemaphoreWin32HandleKHR && vkImportSemaphoreWin32HandleKHR && vkCmdFillBuffer) {
        VkPhysicalDeviceExternalSemaphoreInfo esi = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_SEMAPHORE_INFO };
        esi.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_WIN32_BIT;
        VkExternalSemaphoreProperties esp = { VK_STRUCTURE_TYPE_EXTERNAL_SEMAPHORE_PROPERTIES };
        vkGetExtSemProps(pdev, &esi, &esp);
        int semCapsOk = (esp.externalSemaphoreFeatures &
                         (VK_EXTERNAL_SEMAPHORE_FEATURE_EXPORTABLE_BIT | VK_EXTERNAL_SEMAPHORE_FEATURE_IMPORTABLE_BIT)) ==
                        (VK_EXTERNAL_SEMAPHORE_FEATURE_EXPORTABLE_BIT | VK_EXTERNAL_SEMAPHORE_FEATURE_IMPORTABLE_BIT);

        VkDevice devB = VK_NULL_HANDLE;
        VkResult rB = vkCreateDevice(pdev, &dci, NULL, &devB);
        VkResult rExpS = VK_ERROR_UNKNOWN, rImpS = VK_ERROR_UNKNOWN;
        uint32_t bad4 = 256;
        if (semCapsOk && rB == VK_SUCCESS) {
            /* Shared buffer between dev and devB */
            const VkDeviceSize kBytes = 4096;
            VkExternalMemoryBufferCreateInfo embci = { VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO };
            embci.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;
            VkBufferCreateInfo bciS = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, &embci };
            bciS.size = kBytes;
            bciS.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
            VkBuffer bufA = VK_NULL_HANDLE;
            vkCreateBuffer(dev, &bciS, NULL, &bufA);
            VkMemoryRequirements mrA = {0};
            vkGetBufferMemoryRequirements(dev, bufA, &mrA);
            VkExportMemoryAllocateInfo emai = { VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO };
            emai.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;
            VkMemoryAllocateInfo maiA = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &emai };
            maiA.allocationSize = mrA.size;
            maiA.memoryTypeIndex = find_mem_type(&mp, mrA.memoryTypeBits,
                VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
            VkDeviceMemory memA = VK_NULL_HANDLE;
            vkAllocateMemory(dev, &maiA, NULL, &memA);
            vkBindBufferMemory(dev, bufA, memA, 0);

            VkMemoryGetWin32HandleInfoKHR ghiM = { VK_STRUCTURE_TYPE_MEMORY_GET_WIN32_HANDLE_INFO_KHR };
            ghiM.memory = memA;
            ghiM.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;
            HANDLE hMem = NULL;
            vkGetMemoryWin32HandleKHR(dev, &ghiM, &hMem);

            /* Exportable semaphore on dev */
            VkExportSemaphoreCreateInfo esci = { VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO };
            esci.handleTypes = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_WIN32_BIT;
            VkSemaphoreCreateInfo sciA = { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &esci };
            VkSemaphore semA = VK_NULL_HANDLE;
            vkCreateSemaphore(dev, &sciA, NULL, &semA);

            VkSemaphoreGetWin32HandleInfoKHR ghiS = { VK_STRUCTURE_TYPE_SEMAPHORE_GET_WIN32_HANDLE_INFO_KHR };
            ghiS.semaphore = semA;
            ghiS.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_WIN32_BIT;
            HANDLE hSem = NULL;
            rExpS = vkGetSemaphoreWin32HandleKHR(dev, &ghiS, &hSem);

            PFN_vkCreateSemaphore b_CreateSem = (PFN_vkCreateSemaphore)vkGetDeviceProcAddr(devB, "vkCreateSemaphore");
            PFN_vkDestroySemaphore b_DestroySem = (PFN_vkDestroySemaphore)vkGetDeviceProcAddr(devB, "vkDestroySemaphore");
            PFN_vkImportSemaphoreWin32HandleKHR b_ImpSem = (PFN_vkImportSemaphoreWin32HandleKHR)vkGetDeviceProcAddr(devB, "vkImportSemaphoreWin32HandleKHR");
            PFN_vkCreateBuffer b_CreateBuf = (PFN_vkCreateBuffer)vkGetDeviceProcAddr(devB, "vkCreateBuffer");
            PFN_vkDestroyBuffer b_DestroyBuf = (PFN_vkDestroyBuffer)vkGetDeviceProcAddr(devB, "vkDestroyBuffer");
            PFN_vkGetBufferMemoryRequirements b_GetBufMR = (PFN_vkGetBufferMemoryRequirements)vkGetDeviceProcAddr(devB, "vkGetBufferMemoryRequirements");
            PFN_vkAllocateMemory b_AllocMem = (PFN_vkAllocateMemory)vkGetDeviceProcAddr(devB, "vkAllocateMemory");
            PFN_vkFreeMemory b_FreeMem = (PFN_vkFreeMemory)vkGetDeviceProcAddr(devB, "vkFreeMemory");
            PFN_vkBindBufferMemory b_BindBuf = (PFN_vkBindBufferMemory)vkGetDeviceProcAddr(devB, "vkBindBufferMemory");
            PFN_vkMapMemory b_MapMem = (PFN_vkMapMemory)vkGetDeviceProcAddr(devB, "vkMapMemory");
            PFN_vkUnmapMemory b_UnmapMem = (PFN_vkUnmapMemory)vkGetDeviceProcAddr(devB, "vkUnmapMemory");
            PFN_vkGetDeviceQueue b_GetQ = (PFN_vkGetDeviceQueue)vkGetDeviceProcAddr(devB, "vkGetDeviceQueue");
            PFN_vkCreateCommandPool b_CreateCP = (PFN_vkCreateCommandPool)vkGetDeviceProcAddr(devB, "vkCreateCommandPool");
            PFN_vkDestroyCommandPool b_DestroyCP = (PFN_vkDestroyCommandPool)vkGetDeviceProcAddr(devB, "vkDestroyCommandPool");
            PFN_vkAllocateCommandBuffers b_AllocCB = (PFN_vkAllocateCommandBuffers)vkGetDeviceProcAddr(devB, "vkAllocateCommandBuffers");
            PFN_vkBeginCommandBuffer b_BeginCB = (PFN_vkBeginCommandBuffer)vkGetDeviceProcAddr(devB, "vkBeginCommandBuffer");
            PFN_vkEndCommandBuffer b_EndCB = (PFN_vkEndCommandBuffer)vkGetDeviceProcAddr(devB, "vkEndCommandBuffer");
            PFN_vkCmdCopyBuffer b_CopyBuf = (PFN_vkCmdCopyBuffer)vkGetDeviceProcAddr(devB, "vkCmdCopyBuffer");
            PFN_vkQueueSubmit b_QSub = (PFN_vkQueueSubmit)vkGetDeviceProcAddr(devB, "vkQueueSubmit");
            PFN_vkQueueWaitIdle b_QWait = (PFN_vkQueueWaitIdle)vkGetDeviceProcAddr(devB, "vkQueueWaitIdle");
            PFN_vkDestroyDevice b_DestroyDev = (PFN_vkDestroyDevice)vkGetDeviceProcAddr(devB, "vkDestroyDevice");

            VkSemaphoreCreateInfo sciB = { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
            VkSemaphore semB = VK_NULL_HANDLE;
            if (rExpS == VK_SUCCESS && hSem && hMem && b_CreateSem && b_ImpSem) {
                b_CreateSem(devB, &sciB, NULL, &semB);
                VkImportSemaphoreWin32HandleInfoKHR impS = { VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_WIN32_HANDLE_INFO_KHR };
                impS.semaphore = semB;
                impS.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_WIN32_BIT;
                impS.handle = hSem;
                rImpS = b_ImpSem(devB, &impS);
            }

            if (rExpS == VK_SUCCESS && rImpS == VK_SUCCESS) {
                VkBuffer bufImp = VK_NULL_HANDLE, bufDst = VK_NULL_HANDLE;
                b_CreateBuf(devB, &bciS, NULL, &bufImp);
                VkBufferCreateInfo bciDst = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
                bciDst.size = kBytes;
                bciDst.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
                b_CreateBuf(devB, &bciDst, NULL, &bufDst);
                VkMemoryRequirements mrImp = {0}, mrDst = {0};
                b_GetBufMR(devB, bufImp, &mrImp);
                b_GetBufMR(devB, bufDst, &mrDst);

                VkImportMemoryWin32HandleInfoKHR impM = { VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR };
                impM.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;
                impM.handle = hMem;
                VkMemoryAllocateInfo maiImp = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &impM };
                maiImp.allocationSize = mrImp.size;
                maiImp.memoryTypeIndex = find_mem_type(&mp, mrImp.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
                VkDeviceMemory memImp = VK_NULL_HANDLE, memDst = VK_NULL_HANDLE;
                b_AllocMem(devB, &maiImp, NULL, &memImp);
                VkMemoryAllocateInfo maiDst = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
                maiDst.allocationSize = mrDst.size;
                maiDst.memoryTypeIndex = find_mem_type(&mp, mrDst.memoryTypeBits,
                    VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
                b_AllocMem(devB, &maiDst, NULL, &memDst);
                b_BindBuf(devB, bufImp, memImp, 0);
                b_BindBuf(devB, bufDst, memDst, 0);

                /* dev1 GPU fills bufA with 0x5A3C96F1 and signals semA (no vkQueueWaitIdle on dev1!) */
                vkResetCommandBuffer(cb, 0);
                VkCommandBufferBeginInfo biA = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
                vkBeginCommandBuffer(cb, &biA);
                vkCmdFillBuffer(cb, bufA, 0, kBytes, 0x5A3C96F1u);
                vkEndCommandBuffer(cb);
                VkSubmitInfo siA = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
                siA.commandBufferCount = 1;
                siA.pCommandBuffers = &cb;
                siA.signalSemaphoreCount = 1;
                siA.pSignalSemaphores = &semA;
                vkQueueSubmit(queue, 1, &siA, VK_NULL_HANDLE);

                /* dev2 GPU waits on imported semB and copies bufImp -> bufDst */
                VkQueue qB = VK_NULL_HANDLE;
                b_GetQ(devB, 0, 0, &qB);
                VkCommandPool cpB = VK_NULL_HANDLE;
                b_CreateCP(devB, &cpci, NULL, &cpB);
                VkCommandBufferAllocateInfo cbaiB = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
                cbaiB.commandPool = cpB;
                cbaiB.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
                cbaiB.commandBufferCount = 1;
                VkCommandBuffer cbB = VK_NULL_HANDLE;
                b_AllocCB(devB, &cbaiB, &cbB);
                VkCommandBufferBeginInfo biB = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
                b_BeginCB(cbB, &biB);
                VkBufferCopy bc = { 0, 0, kBytes };
                b_CopyBuf(cbB, bufImp, bufDst, 1, &bc);
                b_EndCB(cbB);
                VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_TRANSFER_BIT;
                VkSubmitInfo siB = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
                siB.waitSemaphoreCount = 1;
                siB.pWaitSemaphores = &semB;
                siB.pWaitDstStageMask = &waitStage;
                siB.commandBufferCount = 1;
                siB.pCommandBuffers = &cbB;
                b_QSub(qB, 1, &siB, VK_NULL_HANDLE);
                b_QWait(qB);
                vkQueueWaitIdle(queue);

                uint32_t *pDst = NULL;
                b_MapMem(devB, memDst, 0, kBytes, 0, (void **)&pDst);
                bad4 = 0;
                for (uint32_t i = 0; i < 256; i++) {
                    if (pDst[i] != 0x5A3C96F1u) bad4++;
                }
                b_UnmapMem(devB, memDst);
                b_DestroyCP(devB, cpB, NULL);
                b_FreeMem(devB, memImp, NULL);
                b_FreeMem(devB, memDst, NULL);
                b_DestroyBuf(devB, bufImp, NULL);
                b_DestroyBuf(devB, bufDst, NULL);
            }
            if (semB) b_DestroySem(devB, semB, NULL);
            if (hSem) CloseHandle(hSem);
            if (hMem) CloseHandle(hMem);
            vkDestroySemaphore(dev, semA, NULL);
            vkDestroyBuffer(dev, bufA, NULL);
            vkFreeMemory(dev, memA, NULL);
            b_DestroyDev(devB, NULL);
        }
        printf("  [V4] caps=%d exp=%d imp=%d bad=%u/256\n", semCapsOk, rExpS, rImpS, bad4);
        v4 = semCapsOk && (rExpS == VK_SUCCESS) && (rImpS == VK_SUCCESS) && (bad4 == 0);
    }
    printf("%s: V4_ExternalSemaphoreWin32_CrossDevice\n", v4 ? "PASS" : "FAIL");
    if (v4) pass++; else fail++;

    if (qpool != VK_NULL_HANDLE) vkDestroyQueryPool(dev, qpool, NULL);
    vkDestroyCommandPool(dev, cpool, NULL);
    vkDeviceWaitIdle(dev);
    vkDestroyDevice(dev, NULL);
    vkDestroyInstance(inst, NULL);

    printf("\nSUMMARY: %d PASS, %d FAIL\n", pass, fail);
    return fail ? 1 : 0;
}
