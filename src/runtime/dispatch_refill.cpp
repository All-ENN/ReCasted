// rcps4: keep Vulkan EXT dispatch entries filled.
//
// Background (see docs/STATIC_ASSETS_SPEC_PLAN.md frontier): on this host
// (Intel ANV) the boot-time DispatchLoaderDynamic::init(Device) leaves NULL
// for EXT procs (vkCmdSetVertexInputEXT, vkCmdWriteBufferMarkerAMD, ...),
// and the first recorded draw crashes the VkRecorder thread with RIP nil.
// Re-querying the SAME names later returns valid ICD pointers, and a later
// init pass NULLs the slots again — so a one-shot refill is not enough: a
// small poller thread re-fills any NULL EXT slot every 100ms. The wipe always
// precedes first use by seconds, so the poller wins comfortably; each fill is
// idempotent (only NULL slots are touched).
//
// Deliberately pure C (no Vulkan-Hpp dispatcher object of our own: the Hpp
// default dispatcher is an inline variable, so our TU would get a SEPARATE
// copy. We write libbbgpu's object, located via dlsym, using member offsets
// from the SAME headers libbbgpu was built with (/usr/include v341 — NOT
// /usr/local v365; mismatched layouts fill the wrong slots).
#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#include <vulkan/vulkan.h>
// Member offsets need the Hpp struct layout only (no dispatcher use).
#include <vulkan/vulkan.hpp>

#ifdef _WIN32
#include <windows.h>
#else
#include <dlfcn.h>
#include <unistd.h>
#endif
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

static const char* kNames[] = {
    "vkCmdSetVertexInputEXT",
    "vkCmdSetColorWriteMaskEXT",
    "vkCmdSetAttachmentFeedbackLoopEnableEXT",
};
static const size_t kOffsets[] = {
    // GROUND TRUTH from libbbgpu's own code (NOT from headers: this build
    // mixes Hpp layouts across TUs, so header offsetof() fills wrong slots).
    // Each offset verified by disassembling the crashing call (call *off(%rax)
    // with rax == &global verified in-run).
    0x12b0, // vk_rasterizer.cpp:2534 setVertexInputEXT
    0x14c0, // setColorWriteMaskEXT
    0x1738, // setAttachmentFeedbackLoopEnableEXT (scheduler.h:348)
};
#define N_SLOTS (sizeof(kNames) / sizeof(*kNames))

static void sleep_ms(int ms) {
#ifdef _WIN32
    Sleep(ms);
#else
    struct timespec t;
    t.tv_sec = ms / 1000;
    t.tv_nsec = (long)(ms % 1000) * 1000000L;
    nanosleep(&t, NULL);
#endif
}

static unsigned fill_once(PFN_vkGetDeviceProcAddr get_proc, VkDevice dev,
                          unsigned char* disp, int log) {
    unsigned missing = 0;
    for (unsigned i = 0; i < N_SLOTS; ++i) {
        PFN_vkVoidFunction* slot = (PFN_vkVoidFunction*)(disp + kOffsets[i]);
        if (!*slot) {
            *slot = get_proc(dev, kNames[i]);
        }
        if (!*slot) {
            ++missing;
        } else if (log) {
            fprintf(stderr, "RC dispatch refill: %-34s %p\n", kNames[i],
                    (void*)*slot);
        }
    }
    return missing;
}

struct PollerState {
    PFN_vkGetDeviceProcAddr get_proc;
    VkDevice dev;
    unsigned char* disp;
};

static void* poller(void* p) {
    PollerState* s = (PollerState*)p;
    for (;;) {
        sleep_ms(100);
        fill_once(s->get_proc, s->dev, s->disp, 0);
    }
    return NULL;
}

static void* resolve_symbol(const char* name) {
#ifdef _WIN32
    void* sym = (void*)GetProcAddress(GetModuleHandleA("vulkan-1.dll"), name);
    if (!sym) sym = (void*)GetProcAddress(GetModuleHandleA("librcgpu.dll"), name);
    if (!sym) sym = (void*)GetProcAddress(GetModuleHandleA(NULL), name);
    return sym;
#else
    return dlsym(RTLD_DEFAULT, name);
#endif
}

extern "C" void rcps4_refill_dispatch(void) {
    // VK_NO_PROTOTYPES: resolve the C entry points via the linked libvulkan.
    PFN_vkCreateInstance pCreateInstance =
        (PFN_vkCreateInstance)resolve_symbol("vkCreateInstance");
    PFN_vkEnumeratePhysicalDevices pEnumPhys =
        (PFN_vkEnumeratePhysicalDevices)resolve_symbol("vkEnumeratePhysicalDevices");
    PFN_vkGetPhysicalDeviceProperties pGetProps =
        (PFN_vkGetPhysicalDeviceProperties)resolve_symbol("vkGetPhysicalDeviceProperties");
    PFN_vkEnumerateDeviceExtensionProperties pEnumExt =
        (PFN_vkEnumerateDeviceExtensionProperties)resolve_symbol("vkEnumerateDeviceExtensionProperties");
    PFN_vkCreateDevice pCreateDevice =
        (PFN_vkCreateDevice)resolve_symbol("vkCreateDevice");
    PFN_vkGetDeviceProcAddr pGetProc =
        (PFN_vkGetDeviceProcAddr)resolve_symbol("vkGetDeviceProcAddr");
    if (!pCreateInstance || !pEnumPhys || !pGetProps || !pEnumExt ||
        !pCreateDevice || !pGetProc) {
        fprintf(stderr, "RC dispatch refill: loader symbols missing\n");
        return;
    }
    unsigned char* disp = (unsigned char*)resolve_symbol(
        "_ZN2vk6detail28defaultDispatchLoaderDynamicE");
    if (!disp) {
        fprintf(stderr, "RC dispatch refill: no dispatcher object\n");
        return;
    }
    VkApplicationInfo app;
    memset(&app, 0, sizeof(app));
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo ici;
    memset(&ici, 0, sizeof(ici));
    ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ici.pApplicationInfo = &app;
    VkInstance inst = NULL;
    if (pCreateInstance(&ici, NULL, &inst) != VK_SUCCESS || !inst) {
        fprintf(stderr, "RC dispatch refill: instance failed\n");
        return;
    }
    uint32_t ng = 0;
    pEnumPhys(inst, &ng, NULL);
    VkPhysicalDevice gpus[8];
    if (ng > 8) ng = 8;
    pEnumPhys(inst, &ng, gpus);
    VkPhysicalDevice gpu = NULL;
    for (uint32_t i = 0; i < ng; ++i) {
        VkPhysicalDeviceProperties pr;
        pGetProps(gpus[i], &pr);
        if (pr.deviceType != VK_PHYSICAL_DEVICE_TYPE_CPU) {
            gpu = gpus[i];
            break;
        }
    }
    if (!gpu) {
        fprintf(stderr, "RC dispatch refill: no non-CPU GPU\n");
        return;
    }
    static const char* kExts[] = {
        VK_EXT_VERTEX_INPUT_DYNAMIC_STATE_EXTENSION_NAME,
        VK_AMD_BUFFER_MARKER_EXTENSION_NAME,
        VK_EXT_EXTENDED_DYNAMIC_STATE_3_EXTENSION_NAME,
        VK_EXT_ATTACHMENT_FEEDBACK_LOOP_LAYOUT_EXTENSION_NAME,
        VK_EXT_ATTACHMENT_FEEDBACK_LOOP_DYNAMIC_STATE_EXTENSION_NAME,
    };
    const char* want[8];
    uint32_t nw = 0;
    uint32_t ne = 0;
    pEnumExt(gpu, NULL, &ne, NULL);
    VkExtensionProperties ep[512];
    if (ne > 512) ne = 512;
    pEnumExt(gpu, NULL, &ne, ep);
    for (unsigned e = 0; e < sizeof(kExts) / sizeof(*kExts); ++e) {
        for (uint32_t i = 0; i < ne; ++i) {
            if (!strcmp(ep[i].extensionName, kExts[e])) {
                want[nw++] = kExts[e];
                break;
            }
        }
    }
    float prio = 1.0f;
    VkDeviceQueueCreateInfo qi;
    memset(&qi, 0, sizeof(qi));
    qi.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    qi.queueFamilyIndex = 0;
    qi.queueCount = 1;
    qi.pQueuePriorities = &prio;
    VkDeviceCreateInfo dci;
    memset(&dci, 0, sizeof(dci));
    dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qi;
    dci.enabledExtensionCount = nw;
    dci.ppEnabledExtensionNames = want;
    VkDevice dev = NULL;
    if (pCreateDevice(gpu, &dci, NULL, &dev) != VK_SUCCESS || !dev) {
        fprintf(stderr, "RC dispatch refill: device failed\n");
        return;
    }
    unsigned missing = fill_once(pGetProc, dev, disp, 1);
    fprintf(stderr, "RC dispatch refill: boot fill %s\n",
            missing ? "INCOMPLETE" : "complete");
    static PollerState state;
    state.get_proc = pGetProc;
    state.dev = dev;
    state.disp = disp;
    pthread_t th;
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    // The device/instance intentionally leak: the poller queries through them
    // for the life of the process.
    pthread_create(&th, &at, poller, &state);
    pthread_attr_destroy(&at);
}
