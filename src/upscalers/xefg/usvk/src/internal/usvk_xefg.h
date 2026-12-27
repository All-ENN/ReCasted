/*
 * Copyright (C) 2026 Q2RTX contributors
 * SPDX-License-Identifier: MIT
 *
 * Intel XeSS Frame Generation, run natively through Vulkan. The weights and
 * shaders are converted locally from the user's own libxess_fg.dll (see
 * tools/xefg) and loaded from xefg_models; none are part of this library.
 */

#ifndef USVK_XEFG_H
#define USVK_XEFG_H

#include "usvk_framegen.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct UsVkXefgContext UsVkXefgContext;

#define USVK_XEFG_ASSET_DIR "xefg_models/"
#define USVK_XEFG_WEIGHT_BYTES 3467008u

UsVkResult usvkXefgCreate(const UsVkFrameGenCreateInfo *info, UsVkXefgContext **outContext);
UsVkResult usvkXefgPrepare(UsVkXefgContext *context, const UsVkFrameGenPrepareDesc *desc);
UsVkResult usvkXefgDispatch(UsVkXefgContext *context, const UsVkFrameGenDispatchDesc *desc);
uint64_t usvkXefgGetDeviceBytes(const UsVkXefgContext *context);
void usvkXefgDestroy(UsVkXefgContext *context);

/* Sizes of the grids each stage works on, exposed for the unit test. */
typedef struct UsVkXefgLayout {
    UsVkExtent2D flow;      /* half the display size in multiples of 8; what motion is estimated from */
    uint32_t padding[2];    /* display pixels added left and above to reach that */
    UsVkExtent2D fine[3];   /* flow / 2, / 4 and / 8 */
    UsVkExtent2D coarse[2]; /* the last of those halved to an even size, and halved again */
    uint32_t coarsePadding[2];
    UsVkExtent2D blend[5];  /* half the display size, rounded up, and four halvings of it */
} UsVkXefgLayout;

bool usvkXefgGetLayout(uint32_t displayWidth, uint32_t displayHeight, UsVkXefgLayout *outLayout);

#ifdef __cplusplus
}
#endif

#endif /* USVK_XEFG_H */
