#include "video_memory.h"
#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>
#include <cstring>
#include <vector>
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

// SDL keeps its own Vulkan objects private, so this asks through a second, short-lived instance.
bool video_memory(const char* device_name, Video_memory& memory)
{
    if (!SDL_Vulkan_LoadLibrary(nullptr))
        return false;
    struct Library
    {
        ~Library() { SDL_Vulkan_UnloadLibrary(); }
    } library;
    const auto get = reinterpret_cast<PFN_vkGetInstanceProcAddr>(SDL_Vulkan_GetVkGetInstanceProcAddr());
    const auto create = get ? reinterpret_cast<PFN_vkCreateInstance>(get(nullptr, "vkCreateInstance")) : nullptr;
    if (!create)
        return false;
    VkApplicationInfo application{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    application.apiVersion = VK_API_VERSION_1_1;
    VkInstanceCreateInfo info{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    info.pApplicationInfo = &application;
    VkInstance instance = VK_NULL_HANDLE;
    if (create(&info, nullptr, &instance) != VK_SUCCESS)
        return false;
    const auto destroy = reinterpret_cast<PFN_vkDestroyInstance>(get(instance, "vkDestroyInstance"));
    const auto devices_of = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(get(instance, "vkEnumeratePhysicalDevices"));
    const auto properties_of = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(get(instance, "vkGetPhysicalDeviceProperties"));
    const auto extensions_of = reinterpret_cast<PFN_vkEnumerateDeviceExtensionProperties>(get(instance, "vkEnumerateDeviceExtensionProperties"));
    const auto memory_of = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties2>(get(instance, "vkGetPhysicalDeviceMemoryProperties2"));
    int matches = 0;
    if (devices_of && properties_of && extensions_of && memory_of)
    {
        uint32_t count = 0;
        devices_of(instance, &count, nullptr);
        std::vector<VkPhysicalDevice> devices(count);
        devices_of(instance, &count, devices.data());
        for (const VkPhysicalDevice device : devices)
        {
            VkPhysicalDeviceProperties properties{};
            properties_of(device, &properties);
            if (std::strcmp(properties.deviceName, device_name))
                continue;
            uint32_t extension_count = 0;
            extensions_of(device, nullptr, &extension_count, nullptr);
            std::vector<VkExtensionProperties> extensions(extension_count);
            extensions_of(device, nullptr, &extension_count, extensions.data());
            bool known = false;
            for (const auto& extension : extensions)
                known |= !std::strcmp(extension.extensionName, VK_EXT_MEMORY_BUDGET_EXTENSION_NAME);
            if (!known || properties.apiVersion < VK_API_VERSION_1_1)
                continue;
            VkPhysicalDeviceMemoryBudgetPropertiesEXT budget{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT};
            VkPhysicalDeviceMemoryProperties2 heaps{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2, &budget, {}};
            memory_of(device, &heaps);
            // The largest heap on the device itself; a small one may only be the part the processor can reach.
            uint32_t best = VK_MAX_MEMORY_HEAPS;
            for (uint32_t i = 0; i < heaps.memoryProperties.memoryHeapCount; ++i)
            {
                const VkMemoryHeap& heap = heaps.memoryProperties.memoryHeaps[i];
                if ((heap.flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) && (best == VK_MAX_MEMORY_HEAPS || heap.size > heaps.memoryProperties.memoryHeaps[best].size))
                    best = i;
            }
            if (best == VK_MAX_MEMORY_HEAPS)
                continue;
            memory = {budget.heapBudget[best], budget.heapUsage[best]};
            ++matches;
        }
    }
    if (destroy)
        destroy(instance, nullptr);
    return matches == 1 && memory.Budget;
}
