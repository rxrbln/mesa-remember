/**************************************************************************

Copyright 1998-1999 Precision Insight, Inc., Cedar Park, Texas.
Copyright (C) 2026 René Rebe <rene@exactco.de>
All Rights Reserved.

Permission is hereby granted, free of charge, to any person obtaining a
copy of this software and associated documentation files (the
"Software"), to deal in the Software without restriction, including
without limitation the rights to use, copy, modify, merge, publish,
distribute, sub license, and/or sell copies of the Software, and to
permit persons to whom the Software is furnished to do so, subject to
the following conditions:

The above copyright notice and this permission notice (including the
next paragraph) shall be included in all copies or substantial portions
of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS
OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NON-INFRINGEMENT.
IN NO EVENT SHALL PRECISION INSIGHT AND/OR ITS SUPPLIERS BE LIABLE FOR
ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,
TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE
SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.

**************************************************************************/

/*
 * Authors:
 *   Keith Whitwell <keith@tungstengraphics.com>
 *
 */

#ifndef _I810_INIT_H_
#define _I810_INIT_H_

#include <stdint.h>
#include "dri_util.h"
#include "util/xmlconfig.h"
#include "i810_bo.h"

typedef struct {
   int deviceID;			/* PCI device ID */
   uint64_t tt_size;		/* aperture space for buffer objects */
   unsigned int vertex_max;	/* max vertex bytes of one vertex packet */

   __DRIscreen *driScrnPriv;
   struct i810_bo_manager bom;

   driOptionCache optionCache;
} i810ScreenPrivate;

const char *i810GetRendererString( const i810ScreenPrivate *screen );
const __DRIextension **__driDriverGetExtensions_i810(void);

#endif
