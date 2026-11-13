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
/* Render the open scene (partial: the frame goes on in a new scene) */
void pcxRenderScene(struct pcx_context *pmesa, bool partial);
/* A parameter memory ran full: true when the primitive can be retried */
bool pcxSceneFull(struct pcx_context *pmesa);
void pcxSceneRefBo(struct pcx_context *pmesa, struct pcx_bo *bo);

void pcxWaitRenderbuffer(struct pcx_context *pmesa,
                         struct pcx_renderbuffer *rb, GLbitfield mode);
void pcxInitIoctlFuncs(struct dd_function_table *functions);

static inline bool
pcx_scene_ready(struct pcx_context *pmesa)
{
   return pmesa->scene_open || pcxSceneOpen(pmesa);
}

#endif
