/*
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 * All Rights Reserved.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * on the rights to use, copy, modify, merge, publish, distribute, sub
 * license, and/or sell copies of the Software, and to permit persons to whom
 * the Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice (including the next
 * paragraph) shall be included in all copies or substantial portions of the
 * Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NON-INFRINGEMENT.  IN NO EVENT SHALL
 * THE AUTHORS AND/OR THEIR SUPPLIERS BE LIABLE FOR ANY CLAIM, DAMAGES OR
 * OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
 * ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
 * OTHER DEALINGS IN THE SOFTWARE.
 */

/**
 * \file pm2_screen.h
 * Screen private data of the Permedia 2 driver.
 */

#ifndef PM2_SCREEN_H
#define PM2_SCREEN_H

#include <stdint.h>
#include "dri_util.h"
#include "util/xmlconfig.h"
#include "pm2_bo.h"

typedef struct pm2_screen {
   __DRIscreen *driScreen;
   struct pm2_bo_manager bom;

   uint32_t device_id;		/* PCI vendor << 16 | device */
   uint64_t vram_size;		/* bytes of unified video memory */
   unsigned max_cmd;		/* data dwords of one GLINT command */
   GLboolean subpatch;		/* kernel accepts subpatched textures */
   GLboolean pm3;		/* Permedia 3 */

   driOptionCache optionCache;
} pm2ScreenRec, *pm2ScreenPtr;

int pm2GetParam(int fd, uint32_t param, uint64_t *value);
const char *pm2GetRendererString(const pm2ScreenRec *screen);

PUBLIC const __DRIextension **__driDriverGetExtensions_permedia(void);
PUBLIC const __DRIextension **__driDriverGetExtensions_permedia2(void);
PUBLIC const __DRIextension **__driDriverGetExtensions_permedia3(void);

#endif
