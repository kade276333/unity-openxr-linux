// Bionic (Android libc) -> glibc shim for Unity's Android x86_64 libUnityOpenXR.so.
//
// The patched plugin's DT_NEEDED entries (libc.so, libm.so, libdl.so) all point at this
// library, which exports every symbol the plugin imports under the bionic "LIBC" version.
// Symbols whose ABI matches glibc are forwarded by generated trampolines (trampolines.S)
// that jump through uox_real_table, filled from glibc with dlvsym() before the plugin's own
// constructors run. The ones below differ between bionic and glibc and are translated here.
// Code in this file must not call a glibc function it also exports (the call would bind to
// the export); it uses the real_<name> pointers instead.
//
// It also sits between the plugin and the OpenXR loader (dlopen/dlsym), so it can:
//   * find the desktop loader no matter what path the C# side passes down,
//   * drop Android-only extensions and structs from xrCreateInstance,
//   * accept the Android flavour of xrInitializeLoaderKHR,
//   * enable Vulkan timeline semaphores on the device the runtime creates (SteamVR needs them).

#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <locale.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <wchar.h>

// Generated: UOX_REAL_COUNT, UOX_REAL_<name> indices, uox_real_names[], uox_real_versions[].
#include "glibc_real.h"

#define EXPORT(name) __asm__(".symver bx_" #name ", " #name "@@@LIBC")

__attribute__((visibility("hidden"))) void *uox_real_table[UOX_REAL_COUNT];

#define REAL(name, type) ((type)uox_real_table[UOX_REAL_##name])
#define real_fputc REAL(fputc, int (*)(int, FILE *))
#define real_putc REAL(putc, int (*)(int, FILE *))
#define real_fputs REAL(fputs, int (*)(const char *, FILE *))
#define real_fflush REAL(fflush, int (*)(FILE *))
#define real_fwrite REAL(fwrite, size_t (*)(const void *, size_t, size_t, FILE *))
#define real_vfprintf REAL(vfprintf, int (*)(FILE *, const char *, va_list))
#define real_fileno REAL(fileno, int (*)(FILE *))
#define real_sysconf REAL(sysconf, long (*)(int))
#define real_strtold REAL(strtold, long double (*)(const char *, char **))
#define real_strtold_l REAL(strtold_l, long double (*)(const char *, char **, locale_t))
#define real_wcstold REAL(wcstold, long double (*)(const wchar_t *, wchar_t **))
#define real_dlopen REAL(dlopen, void *(*)(const char *, int))
#define real_dlsym REAL(dlsym, void *(*)(void *, const char *))

extern int __xpg_strerror_r(int, char *, size_t);

__attribute__((constructor)) static void uox_resolve_glibc(void) {
    void *(*glibc_dlopen)(const char *, int) =
        (void *(*)(const char *, int))dlvsym(RTLD_DEFAULT, "dlopen", uox_real_versions[UOX_REAL_dlopen]);
    void *libs[2] = {
        glibc_dlopen ? glibc_dlopen("libc.so.6", RTLD_NOW | RTLD_NOLOAD) : NULL,
        glibc_dlopen ? glibc_dlopen("libm.so.6", RTLD_NOW | RTLD_NOLOAD) : NULL,
    };
    for (int i = 0; i < UOX_REAL_COUNT; i++) {
        for (int l = 0; l < 2 && !uox_real_table[i]; l++)
            if (libs[l]) uox_real_table[i] = dlvsym(libs[l], uox_real_names[i], uox_real_versions[i]);
        if (!uox_real_table[i]) { // the table isn't complete, so only raw syscalls here
            static const char msg[] = "[unity-openxr-linux] glibc symbol missing: ";
            size_t n = 0;
            while (uox_real_names[i][n]) n++;
            write(2, msg, sizeof msg - 1);
            write(2, uox_real_names[i], n);
            write(2, "\n", 1);
        }
    }
}

// ---------------------------------------------------------------------------------------
// Logging

static void uox_log(const char *fmt, ...) {
    char msg[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    fprintf(stderr, "[unity-openxr-linux] %s\n", msg);

    const char *home = getenv("HOME");
    if (!home) return;
    char path[4096];
    snprintf(path, sizeof path, "%s/.local/share/unity-openxr-linux/runtime.log", home);
    FILE *f = fopen(path, "a");
    if (!f) return;
    fprintf(f, "[%d] %s\n", (int)getpid(), msg);
    fclose(f);
}

// ---------------------------------------------------------------------------------------
// errno and stdio. Bionic exposes stdin/stdout/stderr as &__sF[0..2] (sizeof(FILE) == 152
// on LP64), so FILE* arguments pointing into __sF are mapped to glibc's streams.

int *bx___errno(void) { return __errno_location(); }
EXPORT(__errno);

#define BIONIC_FILE_SIZE 152
char bx___sF[3 * BIONIC_FILE_SIZE] __attribute__((aligned(16)));
EXPORT(__sF);

static FILE *map_file(void *fp) {
    char *p = fp;
    if (p >= bx___sF && p < bx___sF + sizeof bx___sF) {
        switch ((p - bx___sF) / BIONIC_FILE_SIZE) {
        case 0: return stdin;
        case 1: return stdout;
        default: return stderr;
        }
    }
    return fp;
}

int bx_fputc(int c, void *fp) { return real_fputc(c, map_file(fp)); }
EXPORT(fputc);
int bx_putc(int c, void *fp) { return real_putc(c, map_file(fp)); }
EXPORT(putc);
int bx_fputs(const char *s, void *fp) { return real_fputs(s, map_file(fp)); }
EXPORT(fputs);
int bx_fflush(void *fp) { return real_fflush(fp ? map_file(fp) : NULL); }
EXPORT(fflush);
size_t bx_fwrite(const void *p, size_t size, size_t n, void *fp) { return real_fwrite(p, size, n, map_file(fp)); }
EXPORT(fwrite);
int bx_vfprintf(void *fp, const char *fmt, va_list ap) { return real_vfprintf(map_file(fp), fmt, ap); }
EXPORT(vfprintf);
int bx_fileno(void *fp) { return real_fileno(map_file(fp)); }
EXPORT(fileno);

int bx_fprintf(void *fp, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int r = real_vfprintf(map_file(fp), fmt, ap);
    va_end(ap);
    return r;
}
EXPORT(fprintf);

// ---------------------------------------------------------------------------------------
// Bionic-only fortify entry points and other small differences.

int bx___open_2(const char *path, int flags) { return open(path, flags); }
EXPORT(__open_2);

ssize_t bx___read_chk(int fd, void *buf, size_t count, size_t buf_size) {
    if (count > buf_size) abort();
    return read(fd, buf, count);
}
EXPORT(__read_chk);

size_t bx___strlen_chk(const char *s, size_t s_len) {
    size_t n = strlen(s);
    if (n >= s_len) abort();
    return n;
}
EXPORT(__strlen_chk);

void bx_android_set_abort_message(const char *msg) {
    if (msg) uox_log("abort: %s", msg);
}
EXPORT(android_set_abort_message);

// Bionic numbers the _SC_* constants differently from glibc.
long bx_sysconf(int name) {
    switch (name) {
    case 0x06: return real_sysconf(_SC_CLK_TCK);
    case 0x0b: return real_sysconf(_SC_OPEN_MAX);
    case 0x27: return real_sysconf(_SC_PAGESIZE);
    case 0x28: return real_sysconf(_SC_PAGE_SIZE);
    case 0x60: return real_sysconf(_SC_NPROCESSORS_CONF);
    case 0x61: return real_sysconf(_SC_NPROCESSORS_ONLN);
    case 0x62: return real_sysconf(_SC_PHYS_PAGES);
    case 0x63: return real_sysconf(_SC_AVPHYS_PAGES);
    }
    uox_log("sysconf: unmapped bionic constant 0x%x", name);
    errno = EINVAL;
    return -1;
}
EXPORT(sysconf);

// Bionic's strerror_r is the POSIX one; glibc's default symbol is the GNU one.
int bx_strerror_r(int err, char *buf, size_t len) { return __xpg_strerror_r(err, buf, len); }
EXPORT(strerror_r);

// long double is IEEE binary128 on Android x86_64 but x87 80-bit on glibc.
__float128 bx_strtold(const char *s, char **end) { return (__float128)real_strtold(s, end); }
EXPORT(strtold);
__float128 bx_strtold_l(const char *s, char **end, locale_t loc) { return (__float128)real_strtold_l(s, end, loc); }
EXPORT(strtold_l);
__float128 bx_wcstold(const wchar_t *s, wchar_t **end) { return (__float128)real_wcstold(s, end); }
EXPORT(wcstold);

// ---------------------------------------------------------------------------------------
// Minimal OpenXR / Vulkan declarations (no SDK headers needed).

typedef int32_t XrResult;
typedef void (*PFN_xrVoidFunction)(void);
typedef struct { int32_t type; const void *next; } XrBaseHeader;

#define XR_SUCCESS 0
#define XR_TYPE_EXTENSION_PROPERTIES 2
#define XR_TYPE_INSTANCE_CREATE_INFO_ANDROID_KHR 1000008000
#define XR_TYPE_LOADER_INIT_INFO_ANDROID_KHR 1000089000
#define XR_MAX_EXTENSION_NAME_SIZE 128

typedef struct {
    char applicationName[128];
    uint32_t applicationVersion;
    char engineName[128];
    uint32_t engineVersion;
    uint64_t apiVersion;
} XrApplicationInfo;

typedef struct {
    int32_t type;
    const void *next;
    uint64_t createFlags;
    XrApplicationInfo applicationInfo;
    uint32_t enabledApiLayerCount;
    const char *const *enabledApiLayerNames;
    uint32_t enabledExtensionCount;
    const char *const *enabledExtensionNames;
} XrInstanceCreateInfo;

typedef struct {
    int32_t type;
    void *next;
    char extensionName[XR_MAX_EXTENSION_NAME_SIZE];
    uint32_t extensionVersion;
} XrExtensionProperties;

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
    int32_t type;
    const void *next;
    uint64_t systemId;
    uint64_t createFlags;
    void *pfnGetInstanceProcAddr;
    void *vulkanPhysicalDevice;
    const VkDeviceCreateInfo *vulkanCreateInfo;
    const void *vulkanAllocator;
} XrVulkanDeviceCreateInfoKHR;

typedef struct {
    int32_t sType;
    void *pNext;
    uint32_t timelineSemaphore;
} VkPhysicalDeviceTimelineSemaphoreFeatures;

#define VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES 51
#define VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES 1000207000
#define VK12_TIMELINE_SEMAPHORE_INDEX 37 // field index inside VkPhysicalDeviceVulkan12Features

typedef XrResult (*PFN_xrGetInstanceProcAddr)(void *, const char *, PFN_xrVoidFunction *);
typedef XrResult (*PFN_xrInitializeLoaderKHR)(const XrBaseHeader *);
typedef XrResult (*PFN_xrCreateInstance)(const XrInstanceCreateInfo *, void **);
typedef XrResult (*PFN_xrEnumerateInstanceExtensionProperties)(const char *, uint32_t, uint32_t *, XrExtensionProperties *);
typedef XrResult (*PFN_xrCreateVulkanDeviceKHR)(void *, const XrVulkanDeviceCreateInfoKHR *, void **, int32_t *);

static void *g_loader;
static PFN_xrGetInstanceProcAddr real_gipa;
static PFN_xrInitializeLoaderKHR real_initialize_loader;
static PFN_xrCreateInstance real_create_instance;
static PFN_xrCreateVulkanDeviceKHR real_create_vulkan_device;

// ---------------------------------------------------------------------------------------
// OpenXR call wrappers

static XrResult wrap_initialize_loader(const XrBaseHeader *info) {
    // The Android build always passes XrLoaderInitInfoAndroidKHR (JavaVM + Activity);
    // desktop loaders need no initialization.
    if (info && info->type == XR_TYPE_LOADER_INIT_INFO_ANDROID_KHR) return XR_SUCCESS;
    return real_initialize_loader ? real_initialize_loader(info) : XR_SUCCESS;
}

static int runtime_has_extension(XrExtensionProperties *props, uint32_t count, const char *name) {
    for (uint32_t i = 0; i < count; i++)
        if (!strcmp(props[i].extensionName, name)) return 1;
    return 0;
}

static XrResult wrap_create_instance(const XrInstanceCreateInfo *info, void **instance) {
    if (!info) return real_create_instance(info, instance);

    // Ask the runtime what it supports so nothing Android-only (or otherwise missing) is requested.
    XrExtensionProperties *props = NULL;
    uint32_t prop_count = 0;
    PFN_xrEnumerateInstanceExtensionProperties enumerate = NULL;
    real_gipa(NULL, "xrEnumerateInstanceExtensionProperties", (PFN_xrVoidFunction *)&enumerate);
    if (enumerate && enumerate(NULL, 0, &prop_count, NULL) == XR_SUCCESS && prop_count) {
        props = calloc(prop_count, sizeof *props);
        for (uint32_t i = 0; i < prop_count; i++) props[i].type = XR_TYPE_EXTENSION_PROPERTIES;
        if (enumerate(NULL, prop_count, &prop_count, props) != XR_SUCCESS) prop_count = 0;
    }

    XrInstanceCreateInfo copy = *info;
    const char **exts = calloc(info->enabledExtensionCount + 1, sizeof *exts);
    copy.enabledExtensionCount = 0;
    for (uint32_t i = 0; i < info->enabledExtensionCount; i++) {
        const char *name = info->enabledExtensionNames[i];
        int android = strstr(name, "android") != NULL;
        if (android || (prop_count && !runtime_has_extension(props, prop_count, name))) {
            uox_log("xrCreateInstance: dropping unsupported extension %s", name);
            continue;
        }
        exts[copy.enabledExtensionCount++] = name;
    }
    copy.enabledExtensionNames = exts;

    // Unlink XrInstanceCreateInfoAndroidKHR from the next chain (restored after the call).
    const void **link = &copy.next;
    XrBaseHeader *patched_node = NULL;
    const void *patched_old = NULL;
    while (*link) {
        const XrBaseHeader *node = *link;
        if (node->type == XR_TYPE_INSTANCE_CREATE_INFO_ANDROID_KHR) {
            if (link != &copy.next) {
                patched_node = (XrBaseHeader *)((char *)link - offsetof(XrBaseHeader, next));
                patched_old = *link;
            }
            *link = node->next;
            continue;
        }
        link = (const void **)&((XrBaseHeader *)node)->next;
    }

    XrResult r = real_create_instance(&copy, instance);
    uox_log("xrCreateInstance -> %d", r);

    if (patched_node) patched_node->next = patched_old;
    free(exts);
    free(props);
    return r;
}

static XrResult wrap_create_vulkan_device(void *instance, const XrVulkanDeviceCreateInfoKHR *info,
                                          void **device, int32_t *vk_result) {
    if (!info || !info->vulkanCreateInfo || getenv("UOX_NO_TIMELINE_SEMAPHORE"))
        return real_create_vulkan_device(instance, info, device, vk_result);

    XrVulkanDeviceCreateInfoKHR xr_info = *info;
    VkDeviceCreateInfo vk_info = *info->vulkanCreateInfo;
    xr_info.vulkanCreateInfo = &vk_info;

    uint32_t *flag = NULL, saved = 0;
    for (const VkBaseHeader *s = vk_info.pNext; s; s = s->pNext) {
        if (s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES) {
            flag = (uint32_t *)((char *)s + sizeof(VkBaseHeader)) + VK12_TIMELINE_SEMAPHORE_INDEX;
            break;
        }
        if (s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES) {
            flag = &((VkPhysicalDeviceTimelineSemaphoreFeatures *)s)->timelineSemaphore;
            break;
        }
    }

    VkPhysicalDeviceTimelineSemaphoreFeatures timeline = {
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES, (void *)vk_info.pNext, 1};
    const char **exts = NULL;
    if (flag) {
        saved = *flag;
        *flag = 1;
    } else {
        vk_info.pNext = &timeline;
        exts = calloc(vk_info.enabledExtensionCount + 1, sizeof *exts);
        int present = 0;
        for (uint32_t i = 0; i < vk_info.enabledExtensionCount; i++) {
            exts[i] = vk_info.ppEnabledExtensionNames[i];
            if (!strcmp(exts[i], "VK_KHR_timeline_semaphore")) present = 1;
        }
        if (!present) exts[vk_info.enabledExtensionCount++] = "VK_KHR_timeline_semaphore";
        vk_info.ppEnabledExtensionNames = exts;
    }

    XrResult r = real_create_vulkan_device(instance, &xr_info, device, vk_result);
    uox_log("xrCreateVulkanDeviceKHR (timeline semaphores on) -> %d, vk %d", r, vk_result ? *vk_result : 0);

    if (flag) *flag = saved;
    free(exts);
    return r;
}

static XrResult wrap_get_instance_proc_addr(void *instance, const char *name, PFN_xrVoidFunction *fn) {
    XrResult r = real_gipa(instance, name, fn);
    if (!name || !fn) return r;

    if (!strcmp(name, "xrGetInstanceProcAddr")) {
        if (r == XR_SUCCESS) *fn = (PFN_xrVoidFunction)wrap_get_instance_proc_addr;
    } else if (!strcmp(name, "xrInitializeLoaderKHR")) {
        real_initialize_loader = r == XR_SUCCESS ? (PFN_xrInitializeLoaderKHR)*fn : NULL;
        *fn = (PFN_xrVoidFunction)wrap_initialize_loader;
        return XR_SUCCESS;
    } else if (!strcmp(name, "xrCreateInstance")) {
        if (r == XR_SUCCESS) {
            real_create_instance = (PFN_xrCreateInstance)*fn;
            *fn = (PFN_xrVoidFunction)wrap_create_instance;
        }
    } else if (!strcmp(name, "xrCreateVulkanDeviceKHR")) {
        if (r == XR_SUCCESS) {
            real_create_vulkan_device = (PFN_xrCreateVulkanDeviceKHR)*fn;
            *fn = (PFN_xrVoidFunction)wrap_create_vulkan_device;
        }
    }
    return r;
}

// ---------------------------------------------------------------------------------------
// dlopen / dlsym. RTLD_* flag values are identical on bionic and glibc x86_64.

static void *open_openxr_loader(int flags) {
    void *h = NULL;
    const char *env = getenv("UOX_OPENXR_LOADER");
    if (env && *env) h = real_dlopen(env, flags);

    // Next to this shim (the per-version directory), then the system loader.
    Dl_info self;
    if (!h && dladdr((void *)open_openxr_loader, &self) && self.dli_fname) {
        char path[4096];
        snprintf(path, sizeof path, "%s", self.dli_fname);
        char *slash = strrchr(path, '/');
        if (slash) {
            snprintf(slash + 1, sizeof path - (slash + 1 - path), "libopenxr_loader.so.1");
            h = real_dlopen(path, flags);
        }
    }
    if (!h) h = real_dlopen("libopenxr_loader.so.1", flags);
    if (!h) h = real_dlopen("libopenxr_loader.so", flags);
    return h;
}

void *bx_dlopen(const char *name, int flags) {
    if (name && strstr(name, "openxr_loader")) {
        void *h = open_openxr_loader(flags);
        uox_log("dlopen(%s) -> %s", name, h ? "desktop OpenXR loader" : "FAILED, no libopenxr_loader.so.1 found");
        if (h) g_loader = h;
        return h;
    }

    void *h = real_dlopen(name, flags);
    // Android names unversioned sonames (libEGL.so, libvulkan.so); desktop ships .so.1/.so.2.
    if (!h && name && !strchr(name, '/')) {
        size_t n = strlen(name);
        if (n > 3 && !strcmp(name + n - 3, ".so")) {
            char alt[512];
            for (int v = 1; v <= 2 && !h; v++) {
                snprintf(alt, sizeof alt, "%s.%d", name, v);
                h = real_dlopen(alt, flags);
            }
        }
    }
    return h;
}
EXPORT(dlopen);

void *bx_dlsym(void *handle, const char *symbol) {
    void *p = real_dlsym(handle, symbol);
    if (handle && handle == g_loader && symbol) {
        if (p && !strcmp(symbol, "xrGetInstanceProcAddr")) {
            real_gipa = (PFN_xrGetInstanceProcAddr)p;
            return (void *)wrap_get_instance_proc_addr;
        }
        if (!strcmp(symbol, "xrInitializeLoaderKHR")) {
            real_initialize_loader = (PFN_xrInitializeLoaderKHR)p;
            return (void *)wrap_initialize_loader;
        }
    }
    return p;
}
EXPORT(dlsym);
