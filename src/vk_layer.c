// Part of unity-openxr-linux. A Vulkan layer that turns on timeline semaphores when the Unity
// editor creates its Vulkan device.
//
// The editor creates its device at startup, long before OpenXR starts in Play mode, so the
// OpenXR plugin never gets to add what the runtime needs. SteamVR's Linux compositor waits on
// timeline semaphores in xrEndFrame; without the extension those functions are NULL and the
// editor crashes on the first submitted frame.
//
// The implicit layer manifest only enables this while UOX_VK_TIMELINE=1, which the editor
// wrapper sets for OpenXR projects. Nothing else is intercepted.
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define VKAPI __attribute__((visibility("default")))

typedef int32_t VkResult;
typedef void (*PFN_vkVoidFunction)(void);
typedef PFN_vkVoidFunction (*PFN_vkGetInstanceProcAddr)(void *instance, const char *name);
typedef PFN_vkVoidFunction (*PFN_vkGetDeviceProcAddr)(void *device, const char *name);

enum {
    VK_SUCCESS = 0,
    VK_ERROR_INITIALIZATION_FAILED = -3,
    VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES = 51,
    VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO = 47,
    VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO = 48,
    VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES = 1000207000,
    VK_LAYER_LINK_INFO = 0,
    LAYER_NEGOTIATE_INTERFACE_STRUCT = 1,
};
// VkPhysicalDeviceVulkan12Features: timelineSemaphore is the 38th VkBool32 after sType/pNext.
#define VK12_TIMELINE_SEMAPHORE_INDEX 37

typedef struct { int32_t sType; const void *pNext; } VkBaseHeader;

typedef struct {
    int32_t sType;
    const void *pNext;
    uint32_t flags;
    uint32_t queueCreateInfoCount;
    const void *pQueueCreateInfos;
    uint32_t enabledLayerCount;
    const char *const *ppEnabledLayerNames;
    uint32_t enabledExtensionCount;
    const char *const *ppEnabledExtensionNames;
    const void *pEnabledFeatures;
} VkDeviceCreateInfo;

typedef struct {
    int32_t sType;
    void *pNext;
    uint32_t timelineSemaphore;
} VkPhysicalDeviceTimelineSemaphoreFeatures;

typedef struct {
    char extensionName[256];
    uint32_t specVersion;
} VkExtensionProperties;

typedef struct VkLayerInstanceLink {
    struct VkLayerInstanceLink *pNext;
    PFN_vkGetInstanceProcAddr pfnNextGetInstanceProcAddr;
    void *pfnNextGetPhysicalDeviceProcAddr;
} VkLayerInstanceLink;

typedef struct VkLayerDeviceLink {
    struct VkLayerDeviceLink *pNext;
    PFN_vkGetInstanceProcAddr pfnNextGetInstanceProcAddr;
    PFN_vkGetDeviceProcAddr pfnNextGetDeviceProcAddr;
} VkLayerDeviceLink;

typedef struct {
    int32_t sType;
    const void *pNext;
    int32_t function;
    union { VkLayerInstanceLink *pLayerInfo; void *other; } u;
} VkLayerInstanceCreateInfo;

typedef struct {
    int32_t sType;
    const void *pNext;
    int32_t function;
    union { VkLayerDeviceLink *pLayerInfo; void *other; } u;
} VkLayerDeviceCreateInfo;

typedef struct {
    int32_t sType;
    void *pNext;
    uint32_t loaderLayerInterfaceVersion;
    PFN_vkGetInstanceProcAddr pfnGetInstanceProcAddr;
    PFN_vkGetDeviceProcAddr pfnGetDeviceProcAddr;
    void *pfnGetPhysicalDeviceProcAddr;
} VkNegotiateLayerInterface;

typedef VkResult (*PFN_vkCreateInstance)(const void *info, const void *alloc, void **instance);
typedef VkResult (*PFN_vkCreateDevice)(void *physical, const VkDeviceCreateInfo *info, const void *alloc,
                                       void **device);
typedef VkResult (*PFN_vkEnumerateDeviceExtensionProperties)(void *physical, const char *layer, uint32_t *count,
                                                             VkExtensionProperties *props);

// Dispatchable handles start with a pointer to the loader's dispatch table; physical devices
// share their instance's. A handful of entries is plenty for one editor process.
#define MAX_ENTRIES 32
static struct { void *key; void *instance; PFN_vkGetInstanceProcAddr gipa; } g_instances[MAX_ENTRIES];
static struct { void *key; PFN_vkGetDeviceProcAddr gdpa; } g_devices[MAX_ENTRIES];
static unsigned g_instance_next, g_device_next;

static void *key_of(void *handle) { return handle ? *(void **)handle : NULL; }

static int find_instance(void *handle) {
    void *key = key_of(handle);
    for (int i = 0; i < MAX_ENTRIES; i++)
        if (g_instances[i].key && g_instances[i].key == key) return i;
    return -1;
}

static void log_line(const char *msg) { fprintf(stderr, "[unity-openxr-linux] vulkan layer: %s\n", msg); }

static PFN_vkVoidFunction uox_GetInstanceProcAddr(void *instance, const char *name);
static PFN_vkVoidFunction uox_GetDeviceProcAddr(void *device, const char *name);

static VkResult uox_CreateInstance(const void *info, const void *alloc, void **instance) {
    VkLayerInstanceCreateInfo *link = (VkLayerInstanceCreateInfo *)((const VkBaseHeader *)info)->pNext;
    while (link && !(link->sType == VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO && link->function == VK_LAYER_LINK_INFO))
        link = (VkLayerInstanceCreateInfo *)link->pNext;
    if (!link) return VK_ERROR_INITIALIZATION_FAILED;

    PFN_vkGetInstanceProcAddr next_gipa = link->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    link->u.pLayerInfo = link->u.pLayerInfo->pNext;
    PFN_vkCreateInstance next_create = (PFN_vkCreateInstance)next_gipa(NULL, "vkCreateInstance");
    if (!next_create) return VK_ERROR_INITIALIZATION_FAILED;

    VkResult r = next_create(info, alloc, instance);
    if (r == VK_SUCCESS) {
        unsigned slot = g_instance_next++ % MAX_ENTRIES;
        g_instances[slot].key = key_of(*instance);
        g_instances[slot].instance = *instance;
        g_instances[slot].gipa = next_gipa;
    }
    return r;
}

static int device_supports(PFN_vkGetInstanceProcAddr gipa, void *instance, void *physical, const char *ext) {
    PFN_vkEnumerateDeviceExtensionProperties enumerate =
        (PFN_vkEnumerateDeviceExtensionProperties)gipa(instance, "vkEnumerateDeviceExtensionProperties");
    uint32_t count = 0;
    if (!enumerate || enumerate(physical, NULL, &count, NULL) != VK_SUCCESS || !count) return 0;
    VkExtensionProperties *props = calloc(count, sizeof *props);
    int found = 0;
    if (props && enumerate(physical, NULL, &count, props) == VK_SUCCESS)
        for (uint32_t i = 0; i < count && !found; i++) found = !strcmp(props[i].extensionName, ext);
    free(props);
    return found;
}

static VkResult uox_CreateDevice(void *physical, const VkDeviceCreateInfo *info, const void *alloc, void **device) {
    VkLayerDeviceCreateInfo *link = (VkLayerDeviceCreateInfo *)info->pNext;
    while (link && !(link->sType == VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO && link->function == VK_LAYER_LINK_INFO))
        link = (VkLayerDeviceCreateInfo *)link->pNext;
    if (!link) return VK_ERROR_INITIALIZATION_FAILED;

    PFN_vkGetInstanceProcAddr next_gipa = link->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    PFN_vkGetDeviceProcAddr next_gdpa = link->u.pLayerInfo->pfnNextGetDeviceProcAddr;
    link->u.pLayerInfo = link->u.pLayerInfo->pNext;

    int idx = find_instance(physical);
    void *instance = idx >= 0 ? g_instances[idx].instance : NULL;
    PFN_vkCreateDevice next_create = (PFN_vkCreateDevice)next_gipa(instance, "vkCreateDevice");
    if (!next_create) return VK_ERROR_INITIALIZATION_FAILED;

    VkDeviceCreateInfo copy = *info;
    const char **exts = NULL;
    uint32_t *flag = NULL, saved = 0;
    VkPhysicalDeviceTimelineSemaphoreFeatures timeline = {
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES, (void *)copy.pNext, 1};

    if (device_supports(next_gipa, instance, physical, "VK_KHR_timeline_semaphore")) {
        for (const VkBaseHeader *s = copy.pNext; s; s = s->pNext) {
            if (s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES) {
                flag = (uint32_t *)((char *)s + sizeof(VkBaseHeader)) + VK12_TIMELINE_SEMAPHORE_INDEX;
                break;
            }
            if (s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES) {
                flag = &((VkPhysicalDeviceTimelineSemaphoreFeatures *)s)->timelineSemaphore;
                break;
            }
        }
        if (flag) {
            saved = *flag;
            *flag = 1;
        } else {
            copy.pNext = &timeline;
        }

        int present = 0;
        for (uint32_t i = 0; i < copy.enabledExtensionCount; i++)
            if (!strcmp(copy.ppEnabledExtensionNames[i], "VK_KHR_timeline_semaphore")) present = 1;
        if (!present) {
            exts = calloc(copy.enabledExtensionCount + 1, sizeof *exts);
            if (exts) {
                for (uint32_t i = 0; i < copy.enabledExtensionCount; i++) exts[i] = copy.ppEnabledExtensionNames[i];
                exts[copy.enabledExtensionCount++] = "VK_KHR_timeline_semaphore";
                copy.ppEnabledExtensionNames = exts;
            }
        }
    }

    VkResult r = next_create(physical, &copy, alloc, device);
    if (r != VK_SUCCESS && copy.pNext == &timeline) {
        // Never stop the editor from starting: retry exactly as requested.
        log_line("device creation with timeline semaphores failed, retrying without");
        r = next_create(physical, info, alloc, device);
    } else if (r == VK_SUCCESS && (flag || copy.pNext == &timeline)) {
        log_line("timeline semaphores enabled on the editor's device");
    }
    if (flag) *flag = saved;
    free(exts);

    if (r == VK_SUCCESS) {
        unsigned slot = g_device_next++ % MAX_ENTRIES;
        g_devices[slot].key = key_of(*device);
        g_devices[slot].gdpa = next_gdpa;
    }
    return r;
}

static PFN_vkVoidFunction uox_GetDeviceProcAddr(void *device, const char *name) {
    if (!strcmp(name, "vkGetDeviceProcAddr")) return (PFN_vkVoidFunction)uox_GetDeviceProcAddr;
    void *key = key_of(device);
    for (int i = 0; i < MAX_ENTRIES; i++)
        if (g_devices[i].key && g_devices[i].key == key) return g_devices[i].gdpa(device, name);
    return NULL;
}

static PFN_vkVoidFunction uox_GetInstanceProcAddr(void *instance, const char *name) {
    if (!strcmp(name, "vkGetInstanceProcAddr")) return (PFN_vkVoidFunction)uox_GetInstanceProcAddr;
    if (!strcmp(name, "vkCreateInstance")) return (PFN_vkVoidFunction)uox_CreateInstance;
    if (!strcmp(name, "vkCreateDevice")) return (PFN_vkVoidFunction)uox_CreateDevice;
    if (!strcmp(name, "vkGetDeviceProcAddr")) return (PFN_vkVoidFunction)uox_GetDeviceProcAddr;
    int idx = find_instance(instance);
    return idx >= 0 ? g_instances[idx].gipa(instance, name) : NULL;
}

VKAPI VkResult vkNegotiateLoaderLayerInterfaceVersion(VkNegotiateLayerInterface *v) {
    if (!v || v->sType != LAYER_NEGOTIATE_INTERFACE_STRUCT || v->loaderLayerInterfaceVersion < 2)
        return VK_ERROR_INITIALIZATION_FAILED;
    v->loaderLayerInterfaceVersion = 2;
    v->pfnGetInstanceProcAddr = uox_GetInstanceProcAddr;
    v->pfnGetDeviceProcAddr = uox_GetDeviceProcAddr;
    v->pfnGetPhysicalDeviceProcAddr = NULL;
    return VK_SUCCESS;
}
