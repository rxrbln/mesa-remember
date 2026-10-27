/* Copyright (C) 2026 René Rebe <rene@exactco.de> */

#ifndef _FFB_LINES_H
#define _FFB_LINES_H

#include "ffb_context.h"

#define _FFB_NEW_LINE (_NEW_LIGHT | _NEW_LINE | _NEW_COLOR)

extern void ffbDDLinefuncInit(void);
extern void ffbChooseLineState(struct gl_context *);
extern void ffb_fallback_line( struct gl_context *ctx, ffb_vertex *v0, ffb_vertex *v1 );
extern void ffb_wide_line(struct gl_context *ctx, ffb_vertex *v0, ffb_vertex *v1);

#endif /* !(_FFB_LINES_H) */
