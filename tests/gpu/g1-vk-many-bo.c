/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * g1-vk-many-bo.c - many Vulkan memory allocations alive at once.
 *
 * Usage: g1-vk-many-bo [count] [driver library]
 *
 * Makes up to `count` (12000 by default) allocations of 4 KiB, writes a value
 * into each, checks all of them, and frees every second one and makes it
 * again. Vulkan promises maxMemoryAllocationCount allocations; fewer is a
 * failure. Times are printed for the first and the last 1000, so a cost that
 * grows with the number of allocations shows.
 */
#define WIN32_LEAN_AND_MEAN
#define VK_NO_PROTOTYPES
#include <windows.h>
#include <vulkan/vulkan.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#define FUNCS(X) \
   X(EnumeratePhysicalDevices) X(GetPhysicalDeviceProperties) X(GetPhysicalDeviceMemoryProperties) \
   X(CreateDevice) X(AllocateMemory) X(FreeMemory) X(MapMemory) X(DestroyDevice) X(DestroyInstance)
#define DECLARE(n) static PFN_vk##n vk##n;
FUNCS(DECLARE)

static double now_ms(void)
{
   LARGE_INTEGER t, f;
   QueryPerformanceCounter(&t);
   QueryPerformanceFrequency(&f);
   return t.QuadPart * 1000.0 / f.QuadPart;
}

int main(int argc, char **argv)
{
   const int count = argc > 1 ? atoi(argv[1]) : 12000;
   HMODULE lib = LoadLibraryA(argc > 2 ? argv[2] : "vulkan-1.dll");
   const char *entry = argc > 2 ? "vk_icdGetInstanceProcAddr" : "vkGetInstanceProcAddr";
   PFN_vkGetInstanceProcAddr gipa = lib ? (PFN_vkGetInstanceProcAddr)(void *)GetProcAddress(lib, entry) : NULL;
   if (!gipa || count < 1) {
      printf("FAIL: no driver library or bad count\n");
      return 1;
   }
   PFN_vkCreateInstance create = (PFN_vkCreateInstance)gipa(NULL, "vkCreateInstance");
   VkApplicationInfo app = { .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_3 };
   VkInstanceCreateInfo ici = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app };
   VkInstance inst;
   if (create(&ici, NULL, &inst) != VK_SUCCESS) {
      printf("FAIL: vkCreateInstance\n");
      return 1;
   }
#define LOAD(n) if (!(vk##n = (PFN_vk##n)gipa(inst, "vk" #n))) { printf("FAIL: no vk" #n "\n"); return 1; }
   FUNCS(LOAD)

   uint32_t n = 1, type = UINT32_MAX;
   VkPhysicalDevice phys;
   VkPhysicalDeviceProperties props;
   VkPhysicalDeviceMemoryProperties mp;
   vkEnumeratePhysicalDevices(inst, &n, &phys);
   if (!n) {
      printf("FAIL: no Vulkan device\n");
      return 1;
   }
   vkGetPhysicalDeviceProperties(phys, &props);
   vkGetPhysicalDeviceMemoryProperties(phys, &mp);
   for (uint32_t i = 0; i < mp.memoryTypeCount && type == UINT32_MAX; i++)
      if (mp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)
         type = i;

   float prio = 1.0f;
   VkDeviceQueueCreateInfo qi = { .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1,
      .pQueuePriorities = &prio };
   VkDeviceCreateInfo di = { .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &qi };
   VkDevice dev;
   if (type == UINT32_MAX || vkCreateDevice(phys, &di, NULL, &dev) != VK_SUCCESS) {
      printf("FAIL: vkCreateDevice\n");
      return 1;
   }

   VkMemoryAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = 4096, .memoryTypeIndex = type };
   VkDeviceMemory *mem = calloc(count, sizeof(*mem));
   uint32_t **map = calloc(count, sizeof(*map));
   if (!mem || !map) {
      printf("FAIL: no memory for the test itself\n");
      return 1;
   }
   int made = 0, bad = 0;
   double first = 0, last = 0, t = now_ms();
   VkResult r = VK_SUCCESS;
   while (made < count) {
      r = vkAllocateMemory(dev, &ai, NULL, &mem[made]);
      if (r != VK_SUCCESS)
         break;
      r = vkMapMemory(dev, mem[made], 0, VK_WHOLE_SIZE, 0, (void **)&map[made]);
      if (r != VK_SUCCESS)
         break;
      *map[made] = 0x5a000000u + made;
      if (++made % 1000 == 0) {
         last = now_ms() - t;
         if (made == 1000)
            first = last;
         t = now_ms();
      }
   }
   printf("%u-bit, %s: %d of %d allocations (promised %u), result %d\n", (unsigned)sizeof(void *) * 8, props.deviceName,
          made, count, props.limits.maxMemoryAllocationCount, (int)r);
   printf("first 1000: %.1f ms, last full 1000: %.1f ms\n", first, last);
   for (int i = 0; i < made; i++)
      bad += *map[i] != 0x5a000000u + i;

   t = now_ms();
   int again = 0;
   for (int i = 0; i < made; i += 2) {
      vkFreeMemory(dev, mem[i], NULL);
      mem[i] = VK_NULL_HANDLE;
   }
   const double freed = now_ms() - t;
   t = now_ms();
   for (int i = 0; i < made; i += 2, again++) {
      if (vkAllocateMemory(dev, &ai, NULL, &mem[i]) != VK_SUCCESS ||
          vkMapMemory(dev, mem[i], 0, VK_WHOLE_SIZE, 0, (void **)&map[i]) != VK_SUCCESS)
         break;
      *map[i] = 0x5a000000u + i;
   }
   printf("%d freed in %.1f ms, %d made again in %.1f ms\n", (made + 1) / 2, freed, again, now_ms() - t);
   if (again == (made + 1) / 2)
      for (int i = 0; i < made; i++)
         bad += *map[i] != 0x5a000000u + i;
   const int ok = !bad && again == (made + 1) / 2 &&
                  (made == count || (uint32_t)made >= props.limits.maxMemoryAllocationCount);
   printf("%s: %d wrong values\n", ok ? "PASS" : "FAIL", bad);

   t = now_ms();
   for (int i = 0; i < made; i++)
      vkFreeMemory(dev, mem[i], NULL);
   printf("all freed in %.1f ms\n", now_ms() - t);
   vkDestroyDevice(dev, NULL);
   vkDestroyInstance(inst, NULL);
   return !ok;
}
