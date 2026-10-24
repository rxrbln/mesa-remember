/* Copyright (C) 2026 René Rebe <rene@exactco.de> */

#ifndef _FFB_STATE_H
#define _FFB_STATE_H

#include "ffb_context.h"

extern void ffbDDInitStateFuncs(struct gl_context *);
extern void ffbDDInitContextHwState(struct gl_context *);
extern void ffbCalcViewport(struct gl_context *);
extern void ffbUpdateDrawBuffer(struct gl_context *);
extern void ffbXformAreaPattern(ffbContextPtr, const GLubyte *);
extern void ffbSyncHardware(ffbContextPtr fmesa);

#endif /* !(_FFB_STATE_H) */
