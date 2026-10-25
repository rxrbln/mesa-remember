/*
 * Copyright 2001 by Alan Hourihane.
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 *
 * Permission to use, copy, modify, distribute, and sell this software and its
 * documentation for any purpose is hereby granted without fee, provided that
 * the above copyright notice appear in all copies and that both that
 * copyright notice and this permission notice appear in supporting
 * documentation, and that the name of Alan Hourihane not be used in
 * advertising or publicity pertaining to distribution of the software without
 * specific, written prior permission.  Alan Hourihane makes no representations
 * about the suitability of this software for any purpose.  It is provided
 * "as is" without express or implied warranty.
 *
 * ALAN HOURIHANE DISCLAIMS ALL WARRANTIES WITH REGARD TO THIS SOFTWARE,
 * INCLUDING ALL IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS, IN NO
 * EVENT SHALL ALAN HOURIHANE BE LIABLE FOR ANY SPECIAL, INDIRECT OR
 * CONSEQUENTIAL DAMAGES OR ANY DAMAGES WHATSOEVER RESULTING FROM LOSS OF USE,
 * DATA OR PROFITS, WHETHER IN AN ACTION OF CONTRACT, NEGLIGENCE OR OTHER
 * TORTIOUS ACTION, ARISING OUT OF OR IN CONNECTION WITH THE USE OR
 * PERFORMANCE OF THIS SOFTWARE.
 *
 * Authors:  Alan Hourihane, <alanh@tungstengraphics.com>
 *
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <xf86drm.h>

#include "drm-uapi/glint_drm.h"
#include "gamma_context.h"

int
gammaGetParam(int fd, uint32_t param, uint64_t *value)
{
   struct drm_glint_getparam gp;
   int ret;

   memset(&gp, 0, sizeof(gp));
   gp.param = param;
   ret = drmCommandWriteRead(fd, DRM_GLINT_GETPARAM, &gp, sizeof(gp));
   if (ret == 0)
      *value = gp.value;
   return ret;
}

gammaScreenPtr
gammaCreateScreen(__DRIscreen *sPriv)
{
   gammaScreenPtr gammaScreen;
   uint64_t value;

   if (gammaGetParam(sPriv->fd, GLINT_PARAM_CHIP, &value) ||
       value != GLINT_CHIP_GAMMA_MX) {
      fprintf(stderr, "glint: no GLINT Gamma kernel driver\n");
      return NULL;
   }

   gammaScreen = calloc(1, sizeof(*gammaScreen));
   if (!gammaScreen)
      return NULL;

   gammaScreen->driScreen = sPriv;

   if (gammaGetParam(sPriv->fd, GLINT_PARAM_RASTERIZERS, &value) ||
       (value != 1 && value != 2))
      goto fail;
   gammaScreen->rasterizers = value;

   if (gammaGetParam(sPriv->fd, GLINT_PARAM_FB_SIZE, &gammaScreen->fb_size) ||
       gammaGetParam(sPriv->fd, GLINT_PARAM_LB_SIZE, &gammaScreen->lb_size) ||
       gammaGetParam(sPriv->fd, GLINT_PARAM_MAX_CMD, &value))
      goto fail;
   gammaScreen->max_cmd = value;

   if (gammaGetParam(sPriv->fd, GLINT_PARAM_FB_AVAIL, &gammaScreen->fb_avail) ||
       !gammaScreen->fb_avail)
      gammaScreen->fb_avail = gammaScreen->fb_size;

   if (gammaGetParam(sPriv->fd, GLINT_PARAM_FB_STRIDE, &value) == 0)
      gammaScreen->fb_stride = value;
   if (gammaGetParam(sPriv->fd, GLINT_PARAM_FB_PITCH, &value) == 0)
      gammaScreen->fb_pitch = value;
   if (gammaGetParam(sPriv->fd, GLINT_PARAM_AGP, &value) == 0)
      gammaScreen->agp = value != 0;

   if (gammaScreen->rasterizers == 2 &&
       (!gammaScreen->fb_stride || !gammaScreen->fb_pitch))
      fprintf(stderr, "glint: interleaved aperture not set up, "
              "rendering in software\n");

   if (!gamma_bo_manager_init(&gammaScreen->bom, sPriv->fd))
      goto fail;

   simple_mtx_init(&gammaScreen->tex_lock, mtx_plain);
   list_inithead(&gammaScreen->tex_lru);

   return gammaScreen;

fail:
   free(gammaScreen);
   return NULL;
}

void
gammaDestroyScreen(__DRIscreen *sPriv)
{
   gammaScreenPtr gammaScreen = (gammaScreenPtr) sPriv->driverPrivate;

   if (!gammaScreen)
      return;

   gamma_bo_manager_fini(&gammaScreen->bom);
   simple_mtx_destroy(&gammaScreen->tex_lock);
   driDestroyOptionInfo(&gammaScreen->optionCache);
   free(gammaScreen);
   sPriv->driverPrivate = NULL;
}
