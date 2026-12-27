// SPDX-FileCopyrightText: Copyright 2026 ReCasted Project
// SPDX-License-Identifier: MIT
//
// Universal C-ABI interface for external Vulkan temporal upscaler plugins.
// Keep this header pure C11 + <vulkan/vulkan.h> with zero C++/vendor dependencies so plugins
// can be built with any compiler (GCC, Clang, MinGW, MSVC, Rust, etc.) on Linux and Windows.

#ifndef RC_UPSCALER_PLUGIN_H
#define RC_UPSCALER_PLUGIN_H

#include <stdint.h>
#include <vulkan/vulkan.h>

#ifdef __cplusplus
extern "C" {
#endif

#define RC_UPSCALER_PLUGIN_ABI_VERSION 3u
#define RC_UPSCALER_PLUGIN_ENTRY_NAME  "RC_UpscalerGetApi"

/* Log severity passed to RcUpscalerLogFn. */
enum RcUpscalerLogLevel {
    RC_UPSCALER_LOG_INFO = 0,
    RC_UPSCALER_LOG_WARNING = 1,
    RC_UPSCALER_LOG_ERROR = 2,
};

/* Capability bits returned in RcUpscalerCaps.flags. */
enum RcUpscalerCapFlags {
    RC_UPSCALER_CAP_SUPPORTS_HDR = 1u << 0,
    RC_UPSCALER_CAP_SUPPORTS_SHARPENING = 1u << 1,
    RC_UPSCALER_CAP_WANTS_REACTIVE_MASK = 1u << 2,
    /* Host converts color/output between R11G11B10_FLOAT and R16G16B16A16_SFLOAT around dispatch. */
    RC_UPSCALER_CAP_NEEDS_RGBA16F_IO = 1u << 3,
    RC_UPSCALER_CAP_SUPPORTS_DEBUG_VIEW = 1u << 4,
    /* Plugin implements optional fg_create_context / fg_dispatch / fg_destroy_context callbacks. */
    RC_UPSCALER_CAP_SUPPORTS_FRAME_GEN = 1u << 5,
};

/* Context creation flags in RcUpscalerCreateDesc.flags. */
enum RcUpscalerCreateFlags {
    RC_UPSCALER_CREATE_HDR = 1u << 0,
    RC_UPSCALER_CREATE_DEPTH_INVERTED = 1u << 1,
    RC_UPSCALER_CREATE_LOW_RES_MV = 1u << 2,
};

/* Per-frame dispatch flags in RcUpscalerFrame.flags. */
enum RcUpscalerFrameFlags {
    RC_UPSCALER_FRAME_RESET = 1u << 0,
    RC_UPSCALER_FRAME_DEBUG_VIEW = 1u << 1,
};

typedef void (*RcUpscalerLogFn)(int32_t level, const char* message);

typedef struct RcUpscalerCaps {
    uint32_t struct_size;
    uint32_t flags;      /* RcUpscalerCapFlags bitmask */
    const char* name;    /* Static UTF-8 display name, e.g. "DLSS Super Resolution" */
    const char* vendor;  /* Static UTF-8 vendor/author tag, e.g. "NVIDIA" */
} RcUpscalerCaps;

typedef struct RcUpscalerRequirements {
    uint32_t struct_size;
    uint32_t min_vulkan_api;         /* 0 = host default */
    uint32_t extension_count;
    const char* const* extensions;   /* Static or plugin-owned strings valid until shutdown */
} RcUpscalerRequirements;

typedef struct RcUpscalerImage {
    VkImage image;
    VkImageView view;
    VkImageSubresourceRange range;
    VkFormat format;
    uint32_t width;
    uint32_t height;
} RcUpscalerImage;

typedef struct RcUpscalerCreateDesc {
    uint32_t struct_size;
    uint32_t render_width;
    uint32_t render_height;
    uint32_t upscale_width;
    uint32_t upscale_height;
    uint32_t max_render_width;
    uint32_t max_render_height;
    uint32_t max_upscale_width;
    uint32_t max_upscale_height;
    uint32_t flags; /* RcUpscalerCreateFlags bitmask */
} RcUpscalerCreateDesc;

typedef struct RcUpscalerFrame {
    uint32_t struct_size;
    VkCommandBuffer cmd;
    /* Color, motion_vectors, and reactive are in VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
     * depth is in VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
     * output is in VK_IMAGE_LAYOUT_GENERAL (storage/transfer capable). */
    RcUpscalerImage color;
    RcUpscalerImage depth;          /* Hardware depth view (aspect = VK_IMAGE_ASPECT_DEPTH_BIT) */
    RcUpscalerImage motion_vectors; /* RG16F, render resolution */
    RcUpscalerImage reactive;       /* Optional R8_UNORM (image == VK_NULL_HANDLE when absent) */
    /* Output image is guaranteed in VK_IMAGE_LAYOUT_GENERAL (storage/transfer capable). */
    RcUpscalerImage output;
    float jitter_x;
    float jitter_y;
    float mv_scale_x; /* Luna Engine passes -1.0f */
    float mv_scale_y; /* Luna Engine passes -1.0f */
    float pre_exposure;
    float frame_delta_ms;
    float camera_near;
    float camera_far;
    float fov_y_rad;
    float sharpness; /* [0.0 .. 1.0] */
    uint32_t render_width;
    uint32_t render_height;
    uint32_t upscale_width;
    uint32_t upscale_height;
    uint32_t flags; /* RcUpscalerFrameFlags bitmask */
    /* ABI v3: monotonically increasing GPU tick for this dispatch and the highest tick
     * guaranteed completed on the GPU (0 if unknown / none yet). */
    uint64_t frame_id;
    uint64_t completed_frame_id;
} RcUpscalerFrame;

/* ABI v2 optional Frame Generation structures. */
typedef struct RcUpscalerFgCreateDesc {
    uint32_t struct_size;
    uint32_t display_width;
    uint32_t display_height;
    uint32_t render_width;
    uint32_t render_height;
    VkFormat backbuffer_format;
    uint32_t flags; /* RcUpscalerCreateFlags subset: HDR, DEPTH_INVERTED */
} RcUpscalerFgCreateDesc;

typedef struct RcUpscalerFgFrame {
    uint32_t struct_size;
    VkCommandBuffer cmd;
    /* backbuffer, hudless, motion_vectors are in VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
     * depth is in VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL (aspect = DEPTH_BIT);
     * output is in VK_IMAGE_LAYOUT_GENERAL (storage/transfer capable). */
    RcUpscalerImage backbuffer;
    RcUpscalerImage hudless;        /* Optional (image == VK_NULL_HANDLE when absent) */
    RcUpscalerImage depth;
    RcUpscalerImage motion_vectors;
    RcUpscalerImage output;
    float jitter_x;
    float jitter_y;
    float mv_scale_x;
    float mv_scale_y;
    float camera_near;
    float camera_far;
    float fov_y_rad;
    float frame_delta_ms;
    uint32_t multi_frame_count; /* 1 for 2x interpolation */
    uint32_t multi_frame_index; /* 1 .. multi_frame_count */
    uint32_t flags;             /* RcUpscalerFrameFlags: RESET */
} RcUpscalerFgFrame;

typedef struct RcUpscalerApi {
    uint32_t struct_size;
    uint32_t abi_version; /* Must equal RC_UPSCALER_PLUGIN_ABI_VERSION */

    /* Optional: called once immediately after load, before any Vulkan query. */
    void (*set_logger)(RcUpscalerLogFn log_fn);

    /* Required: reports plugin identity and capability flags. */
    int32_t (*get_caps)(RcUpscalerCaps* out_caps);

    /* Optional: called before vkCreateInstance. Return 1 on success, 0 to disable plugin. */
    int32_t (*query_instance_extensions)(RcUpscalerRequirements* out_reqs);

    /* Optional: called before vkCreateDevice. Return 1 on success, 0 to disable plugin. */
    int32_t (*query_device_extensions)(VkInstance instance, VkPhysicalDevice physical_device,
                                       RcUpscalerRequirements* out_reqs);

    /* Required: called after vkCreateDevice. Return 1 on success, 0 to disable plugin. */
    int32_t (*init)(VkInstance instance, VkPhysicalDevice physical_device, VkDevice device,
                    PFN_vkGetInstanceProcAddr get_instance_proc,
                    PFN_vkGetDeviceProcAddr get_device_proc,
                    uint32_t graphics_queue_family);

    /* Required: creates or recreates the upscaler context (host ensures GPU idle). */
    int32_t (*create_context)(VkCommandBuffer cmd, const RcUpscalerCreateDesc* desc);

    /* Required: records one upscale frame into frame->cmd. Return 1 on success, 0 on error. */
    int32_t (*dispatch)(const RcUpscalerFrame* frame);

    /* Required: destroys the upscaler context (host ensures GPU idle). */
    void (*destroy_context)(void);

    /* Required: shuts down plugin resources before vkDestroyDevice. */
    void (*shutdown)(void);

    /* Optional ABI v2 Frame Generation callbacks (may be NULL). */
    int32_t (*fg_create_context)(VkCommandBuffer cmd, const RcUpscalerFgCreateDesc* desc);
    int32_t (*fg_dispatch)(const RcUpscalerFgFrame* frame);
    void (*fg_destroy_context)(void);
} RcUpscalerApi;

typedef int32_t (*PFN_RC_UpscalerGetApi)(uint32_t host_abi, RcUpscalerApi* out_api);

#ifdef _WIN32
#define RC_UPSCALER_EXPORT __declspec(dllexport)
#else
#define RC_UPSCALER_EXPORT __attribute__((visibility("default")))
#endif

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* RC_UPSCALER_PLUGIN_H */
