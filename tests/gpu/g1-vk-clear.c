/* SPDX-License-Identifier: GPL-2.0-or-later */
// Build with a Windows C compiler and Mesa/Khronos Vulkan headers.
// argv[1] must be the absolute path of the installed trusted SwiftShader DLL.
#include <windows.h>
#include <stdio.h>
#include <string.h>
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#define OK(call) do { VkResult result=(call); if(result!=VK_SUCCESS){fprintf(stderr,"%s: %d\n",#call,result);return 1;} } while(0)
#define FN(n) PFN_vk##n n=(PFN_vk##n)proc(instance,"vk"#n);if(!n)return 2
int wmain(int argc,wchar_t **argv) {
    if(argc!=2 || wcsncmp(argv[1],L"C:\\Program Files (x86)\\Microsoft\\Edge\\Application\\",wcslen(L"C:\\Program Files (x86)\\Microsoft\\Edge\\Application\\")) ||
       wcschr(argv[1],L'/') || wcsstr(argv[1],L"..") || !wcsrchr(argv[1],L'\\') ||
       wcscmp(wcsrchr(argv[1],L'\\'),L"\\vk_swiftshader.dll"))return 3;
    HMODULE loader=LoadLibraryExW(L"vulkan-1.dll",NULL,LOAD_LIBRARY_SEARCH_SYSTEM32);
    if(!loader)return 4;
    PFN_vkGetInstanceProcAddr proc=(PFN_vkGetInstanceProcAddr)(void*)GetProcAddress(loader,"vkGetInstanceProcAddr");
    VkInstance instance=NULL;
    FN(EnumerateInstanceExtensionProperties); FN(CreateInstance);
    VkExtensionProperties ext[128];uint32_t count=128;int supported=0;
    OK(EnumerateInstanceExtensionProperties(NULL,&count,ext));
    const char *name=VK_LUNARG_DIRECT_DRIVER_LOADING_EXTENSION_NAME;
    for(uint32_t i=0;i<count;i++)if(!strcmp(ext[i].extensionName,name))supported=1;
    if(!supported)return 5;
    HMODULE icd=LoadLibraryExW(argv[1],NULL,LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR|LOAD_LIBRARY_SEARCH_SYSTEM32);
    if(!icd){fprintf(stderr,"LoadLibrary: %lu\n",GetLastError());return 6;}
    VkDirectDriverLoadingInfoLUNARG info={VK_STRUCTURE_TYPE_DIRECT_DRIVER_LOADING_INFO_LUNARG};
    info.pfnGetInstanceProcAddr=(PFN_vkGetInstanceProcAddrLUNARG)(void*)GetProcAddress(icd,"vk_icdGetInstanceProcAddr");
    if(!info.pfnGetInstanceProcAddr)return 7;
    VkDirectDriverLoadingListLUNARG list={VK_STRUCTURE_TYPE_DIRECT_DRIVER_LOADING_LIST_LUNARG};
    list.mode=VK_DIRECT_DRIVER_LOADING_MODE_EXCLUSIVE_LUNARG;list.driverCount=1;list.pDrivers=&info;
    VkInstanceCreateInfo ci={VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};ci.pNext=&list;
    ci.enabledExtensionCount=1;ci.ppEnabledExtensionNames=&name;
    OK(CreateInstance(&ci,NULL,&instance));
    FN(EnumeratePhysicalDevices);FN(GetPhysicalDeviceProperties);FN(GetPhysicalDeviceQueueFamilyProperties);
    FN(CreateDevice);FN(GetPhysicalDeviceMemoryProperties);FN(CreateImage);FN(GetImageMemoryRequirements);
    FN(AllocateMemory);FN(BindImageMemory);FN(CreateCommandPool);FN(AllocateCommandBuffers);
    FN(BeginCommandBuffer);FN(CmdPipelineBarrier);FN(CmdClearColorImage);FN(EndCommandBuffer);
    FN(GetDeviceQueue);FN(CreateFence);FN(QueueSubmit);FN(WaitForFences);FN(MapMemory);
    FN(InvalidateMappedMemoryRanges);FN(GetImageSubresourceLayout);FN(UnmapMemory);FN(DestroyFence);
    FN(DestroyCommandPool);FN(DestroyImage);FN(FreeMemory);FN(DestroyDevice);FN(DestroyInstance);
    VkPhysicalDevice ph;count=1;OK(EnumeratePhysicalDevices(instance,&count,&ph));if(count!=1)return 8;
    VkPhysicalDeviceProperties props;GetPhysicalDeviceProperties(ph,&props);
    printf("device=%s type=%u\n",props.deviceName,props.deviceType);
    if(props.deviceType!=VK_PHYSICAL_DEVICE_TYPE_CPU)return 9;
    VkQueueFamilyProperties families[32];count=32;GetPhysicalDeviceQueueFamilyProperties(ph,&count,families);
    uint32_t q=0;while(q<count && !(families[q].queueFlags&VK_QUEUE_GRAPHICS_BIT))++q;if(q==count)return 10;
    float priority=1;VkDeviceQueueCreateInfo qc={VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};qc.queueFamilyIndex=q;qc.queueCount=1;qc.pQueuePriorities=&priority;
    VkDeviceCreateInfo dc={VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};dc.queueCreateInfoCount=1;dc.pQueueCreateInfos=&qc;
    VkDevice dev;OK(CreateDevice(ph,&dc,NULL,&dev));
    VkImageCreateInfo im={VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};im.imageType=VK_IMAGE_TYPE_2D;im.format=VK_FORMAT_R8G8B8A8_UNORM;
    im.extent=(VkExtent3D){16,16,1};im.mipLevels=1;im.arrayLayers=1;im.samples=VK_SAMPLE_COUNT_1_BIT;
    im.tiling=VK_IMAGE_TILING_LINEAR;im.usage=VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    VkImage image;OK(CreateImage(dev,&im,NULL,&image));
    VkMemoryRequirements req;GetImageMemoryRequirements(dev,image,&req);
    VkPhysicalDeviceMemoryProperties mp;GetPhysicalDeviceMemoryProperties(ph,&mp);
    uint32_t mi=0;while(mi<mp.memoryTypeCount && (!(req.memoryTypeBits&(1u<<mi)) || !(mp.memoryTypes[mi].propertyFlags&VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)))++mi;
    if(mi==mp.memoryTypeCount)return 11;
    VkMemoryAllocateInfo ma={VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};ma.allocationSize=req.size;ma.memoryTypeIndex=mi;
    VkDeviceMemory memory;OK(AllocateMemory(dev,&ma,NULL,&memory));OK(BindImageMemory(dev,image,memory,0));
    VkCommandPoolCreateInfo pc={VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};pc.queueFamilyIndex=q;
    VkCommandPool pool;OK(CreateCommandPool(dev,&pc,NULL,&pool));
    VkCommandBufferAllocateInfo ca={VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};ca.commandPool=pool;ca.commandBufferCount=1;
    VkCommandBuffer cmd;OK(AllocateCommandBuffers(dev,&ca,&cmd));
    VkCommandBufferBeginInfo begin={VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};OK(BeginCommandBuffer(cmd,&begin));
    VkImageMemoryBarrier barrier={VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};barrier.oldLayout=VK_IMAGE_LAYOUT_UNDEFINED;barrier.newLayout=VK_IMAGE_LAYOUT_GENERAL;
    barrier.srcQueueFamilyIndex=barrier.dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED;barrier.image=image;
    barrier.subresourceRange=(VkImageSubresourceRange){VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1};barrier.dstAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT;
    CmdPipelineBarrier(cmd,VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,VK_PIPELINE_STAGE_TRANSFER_BIT,0,0,NULL,0,NULL,1,&barrier);
    VkClearColorValue magenta={.float32={1,0,1,1}};CmdClearColorImage(cmd,image,VK_IMAGE_LAYOUT_GENERAL,&magenta,1,&barrier.subresourceRange);
    barrier.oldLayout=VK_IMAGE_LAYOUT_GENERAL;barrier.srcAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT;barrier.dstAccessMask=VK_ACCESS_HOST_READ_BIT;
    CmdPipelineBarrier(cmd,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_HOST_BIT,0,0,NULL,0,NULL,1,&barrier);
    OK(EndCommandBuffer(cmd));VkQueue queue;GetDeviceQueue(dev,q,0,&queue);VkFenceCreateInfo fc={VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkFence fence;OK(CreateFence(dev,&fc,NULL,&fence));VkSubmitInfo submit={VK_STRUCTURE_TYPE_SUBMIT_INFO};submit.commandBufferCount=1;submit.pCommandBuffers=&cmd;
    OK(QueueSubmit(queue,1,&submit,fence));OK(WaitForFences(dev,1,&fence,VK_TRUE,5000000000ull));
    void *mapped;OK(MapMemory(dev,memory,0,VK_WHOLE_SIZE,0,&mapped));VkMappedMemoryRange mr={VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};mr.memory=memory;mr.size=VK_WHOLE_SIZE;
    OK(InvalidateMappedMemoryRanges(dev,1,&mr));VkImageSubresource sub={VK_IMAGE_ASPECT_COLOR_BIT,0,0};
    VkSubresourceLayout layout;GetImageSubresourceLayout(dev,image,&sub,&layout);unsigned bad=0;
    for(unsigned y=0;y<16;y++)for(unsigned x=0;x<16;x++) {
        unsigned char *p=(unsigned char*)mapped+layout.offset+y*layout.rowPitch+x*4;
        bad+=(p[0]!=255||p[1]!=0||p[2]!=255||p[3]!=255);
    }
    printf("RGBA8 16x16 expected FF00FFFF mismatches=%u/256\n",bad);
    UnmapMemory(dev,memory);DestroyFence(dev,fence,NULL);DestroyCommandPool(dev,pool,NULL);DestroyImage(dev,image,NULL);
    FreeMemory(dev,memory,NULL);DestroyDevice(dev,NULL);DestroyInstance(instance,NULL);FreeLibrary(icd);FreeLibrary(loader);
    return bad!=0;
}
