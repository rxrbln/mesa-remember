/*
 * Copyright (C) 2000, 2001 David S. Miller
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included
 * in all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS
 * OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * DAVID MILLER, OR ANY OTHER CONTRIBUTORS BE LIABLE FOR ANY CLAIM,
 * DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR
 * OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE
 * OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
 */

#ifndef _FFB_XMESA_H_
#define _FFB_XMESA_H_

#include <stdint.h>
#include "dri_util.h"
#include "main/mtypes.h"
#include "util/xmlconfig.h"
#include "ffb_regs.h"
#include "ffb_bo.h"

struct afb_tile_caches;

typedef struct {
	__DRIscreen		*sPriv;
	struct ffb_bo_manager	bom;
	driOptionCache		optionCache;

	uint32_t		board;		/* FFB_BOARD_* */
	uint32_t		caps;		/* FFB_CAP_* */
	uint32_t		width, height;
	struct afb_tile_caches	*tilecaches;	/* Elite3D tiles per texture */
} ffbScreenPrivate;

/* FFB2 and later chips have the extended depth cue registers */
#define FFB_IS_FFB2(scrn)	((scrn)->board != FFB_BOARD_FFB1)
#define FFB_IS_AFB(scrn)	((scrn)->board == FFB_BOARD_AFB)

struct ffb_context_t;

extern void ffb_update_renderbuffers(__DRIcontext *context,
				     __DRIdrawable *drawable);
extern void ffbPrepareRender(struct ffb_context_t *fmesa);

const __DRIextension **__driDriverGetExtensions_ffb(void);

#endif /* !(_FFB_XMESA_H) */
