/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 */

#ifndef PCX_IOCTL_H
#define PCX_IOCTL_H

#include "pcx_context.h"

bool pcxInitParamSets(struct pcx_context *pmesa);
void pcxFiniParamSets(struct pcx_context *pmesa);

/* A scene for the current draw buffer */
bool pcxSceneOpen(struct pcx_context *pmesa);
/* Render the open scene; every reason but the swap is a partial render */
void pcxRenderScene(struct pcx_context *pmesa, enum pcx_reason reason);
/* A parameter memory ran full: true when the primitive can be retried */
bool pcxSceneFull(struct pcx_context *pmesa);
void pcxSceneLayer(struct pcx_context *pmesa, float d, bool clip);
void pcxSceneZClear(struct pcx_context *pmesa, const struct pcx_zclear *z, int polarity);
void pcxChainBreak(struct pcx_context *pmesa);
void pcxSceneQuiesce(struct pcx_context *pmesa);

/* Depth value c as D of a depth mapping (0: the far end) */
static inline float
pcx_depth_d(const struct pcx_context *pmesa, float c, int polarity)
{
   if (pmesa->st.wscale != 0.0f)
      return 0.0f;
   return polarity == 2 ? PCX_DEPTH_SCALE * c : PCX_DEPTH_SCALE * (1.0f - c);
}

static inline float
pcx_clear_d(const struct pcx_context *pmesa)
{
   /* without a depth clear in the frame the depth buffer is unknown: the far end */
   if (!pmesa->depth_cleared)
      return 0.0f;
   return pcx_depth_d(pmesa, pmesa->clear_depth, pmesa->polarity);
}
void pcxSceneRefBo(struct pcx_context *pmesa, struct pcx_bo *bo);
int pcxWaitBo(struct pcx_context *pmesa, struct pcx_bo *bo, uint32_t flags);

#define PCX_PERF_FRAMES		64	/* PCX_DEBUG=stats prints per this many swaps */
void pcxPerfFrame(struct pcx_context *pmesa);
void pcxPerfPrint(struct pcx_context *pmesa);

void pcxWaitRenderbuffer(struct pcx_context *pmesa,
                         struct pcx_renderbuffer *rb, GLbitfield mode);
void pcxInitIoctlFuncs(struct dd_function_table *functions);

/* Something the target does not show yet: a clear, objects since the last render */
static inline bool
pcx_render_pending(const struct pcx_context *pmesa)
{
   return pmesa->clear_pending ||
          (pmesa->scene_open && (!pmesa->chain || pmesa->scene.deferred ||
                                 pmesa->scene.nbins != pmesa->chain_nbins));
}

static inline bool
pcx_scene_ready(struct pcx_context *pmesa)
{
   return pmesa->scene_open || pcxSceneOpen(pmesa);
}

#endif
