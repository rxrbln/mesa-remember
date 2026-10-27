/* Copyright (C) 2026 René Rebe <rene@exactco.de> */

#ifndef _FFB_POINTS_H
#define _FFB_POINTS_H

extern void ffbDDPointfuncInit(void);

#define _FFB_NEW_POINT (_NEW_POINT | _NEW_COLOR)

extern void ffbChoosePointState(struct gl_context *);
extern void ffb_fallback_point( struct gl_context *ctx, ffb_vertex *v0 );
extern void ffb_wide_point(struct gl_context *ctx, ffb_vertex *v0);

#endif /* !(_FFB_POINTS_H) */
