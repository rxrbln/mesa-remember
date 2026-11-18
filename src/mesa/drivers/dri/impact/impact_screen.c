/*
 * Copyright 2026 René Rebe <rene@exactco.de>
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
 * \file impact_screen.c
 * Screen, configs, DRI2 window buffers and MakeCurrent of the SGI IMPACT
 * (MGRAS) driver.  Window buffers are the DRI2 board objects of the
 * window's display ID; depth and stencil are planes of the same pixels.
 */

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <xf86drm.h>

#include "drm-uapi/impact_drm.h"
#include "main/context.h"
#include "main/framebuffer.h"
#include "main/renderbuffer.h"
#include "main/fbobject.h"
#include "main/buffers.h"
#include "main/state.h"
#include "swrast/swrast.h"
#include "swrast/s_renderbuffer.h"
#include "util/u_memory.h"
#include "util/debug.h"
#include "util/driconf.h"

#include "impact_context.h"
#include "impact_mc.h"
#include "utils.h"

#include "GL/internal/dri_interface.h"

int IMPACT_DEBUG = 0;

static const struct debug_control debug_control[] = {
   { "fall", IMPACT_DEBUG_FALLBACK },
   { "fallback", IMPACT_DEBUG_FALLBACK },
   { "cmd",  IMPACT_DEBUG_CMD },
   { "dri",  IMPACT_DEBUG_DRI },
   { "swrescale", IMPACT_DEBUG_SW_RESCALE },
   { "rgbatex", IMPACT_DEBUG_RGBA_TEX },
   { "notex3d", IMPACT_DEBUG_NO_TEX3D },
   { "noborder", IMPACT_DEBUG_NO_BORDER },
   { "whitereplace", IMPACT_DEBUG_WHITE_REPLACE },
   { "nopxcache", IMPACT_DEBUG_NO_PP_CACHE },
   { "geeyeplane", IMPACT_DEBUG_GE_EYEPLANE },
   { "metapixels", IMPACT_DEBUG_META_PIXELS },
   { "zoomany", IMPACT_DEBUG_ZOOM_ANY },
   { "sweval", IMPACT_DEBUG_SW_EVAL },
   { "tramown", IMPACT_DEBUG_TRAM_OWN },
   { "nosubmit", IMPACT_DEBUG_NO_SUBMIT },
   { "matops", IMPACT_DEBUG_MAT_OPS },
   { "nosubload", IMPACT_DEBUG_NO_SUBLOAD },
   { "ownsel", IMPACT_DEBUG_OWN_SEL },
   { "substages", IMPACT_DEBUG_SUB_STAGES },
   { "nodeep", IMPACT_DEBUG_NO_DEEP },
   { "oldunits", IMPACT_DEBUG_OLD_UNITS },
   { "hwaastipple", IMPACT_DEBUG_HW_AA_STIPPLE },
   { "tnldraw", IMPACT_DEBUG_TNL_DRAW },
   { "metabitmap", IMPACT_DEBUG_META_BITMAP },
   { "substaging", IMPACT_DEBUG_SUB_STAGING },
   { "noimaging", IMPACT_DEBUG_NO_IMAGING },
   { "texext", IMPACT_DEBUG_TEXEXT },
   { "nolists", IMPACT_DEBUG_NO_LISTS },
   { "noimagingboard", IMPACT_DEBUG_NO_IMAGING_BOARD },
   { "noshrink", IMPACT_DEBUG_NO_SHRINK },
   { "swselect", IMPACT_DEBUG_SW_SELECT },
   { "noswcopy", IMPACT_DEBUG_NO_SW_COPY },
   { NULL,   0 }
};

static const driOptionDescription impact_driconf[] = {
   DRI_CONF_SECTION_QUALITY
      DRI_CONF_OPT_B(aa_line_coverage, true,
                     "Antialiased lines with GL's coverage in alpha by aliased row pieces "
                     "(the GE's AA lines carry none); false: the GE's AA lines as libGLcore")
      DRI_CONF_OPT_B(texture_shrink, true,
                     "Store generic RGB/RGBA textures 4-bit when texture memory is full, "
                     "as libGLcore on small-TRAM boards, instead of evicting and reloading textures")
   DRI_CONF_SECTION_END
   DRI_CONF_SECTION_DEBUG
      DRI_CONF_ALWAYS_FLUSH_BATCH(false)
   DRI_CONF_SECTION_END
};

static char *
impact_driconf_get_xml(const char *driver_name)
{
   return driGetOptionsXml(impact_driconf, ARRAY_SIZE(impact_driconf));
}

static const __DRIconfigOptionsExtension impact_config_options = {
   .base = { __DRI_CONFIG_OPTIONS, 2 },
   .xml = NULL,
   .getXml = impact_driconf_get_xml,
};

static int
impact_getparam(int fd, uint32_t param, uint64_t *value)
{
   struct drm_impact_getparam gp;

   memset(&gp, 0, sizeof(gp));
   gp.param = param;
   if (drmIoctl(fd, DRM_IOCTL_IMPACT_GETPARAM, &gp))
      return -errno;
   *value = gp.value;
   return 0;
}

/*
 * Tokens of the make-current stream that depend on the context's visual:
 * op 0x9a {PP1 read mode x2} and the buffer selects 0xed08 + 0x440c /
 * 0x490c (traced from a 24-bit double-buffered DB32 window).  Token
 * lengths: raw blocks bit 31, byte count 19:0 plus an odd pad; else the
 * byte count in bits 7:0.
 */
static void
impact_mc_find_tokens(struct impact_screen *screen)
{
   const uint32_t *w = screen->mc_words;
   unsigned i = 0, n;

   screen->mc_pp1read = 0;
   screen->mc_nbufsel = 0;
   while (i < screen->mc_len) {
      if (w[i] & 0x80000000u) {
         n = (w[i] & 0xfffff) / 4;
         n += n & 1;
      } else {
         n = ((w[i] & 0xff) + 3) / 4;
      }
      if (w[i] == 0x00009a08)
         screen->mc_pp1read = i;
      else if (w[i] == 0x0000ed08 && i + 3 < screen->mc_len &&
               (w[i + 3] == 0x0000440c || w[i + 3] == 0x0000490c) &&
               screen->mc_nbufsel < ARRAY_SIZE(screen->mc_bufsel))
         screen->mc_bufsel[screen->mc_nbufsel++] = i;
      i += 1 + n;
   }
}

/* The .u symbol table of the loaded microcode and what is taken from it,
 * including the pixel-path tile geometry; without it no 3D
 */
static bool
impact_init_symbols(struct impact_screen *screen, int fd)
{
   uint32_t sym[IMPACT_GE_SYMBOLS];
   uint64_t v = 0;
   unsigned set, n;

   if (impact_getparam(fd, IMPACT_PARAM_GE_UCODE_SET, &v) ||
       v == IMPACT_UCODE_NONE) {
      fprintf(stderr, "impact: kernel reports no microcode set\n");
      return false;
   }
   set = v;
   for (n = 0; n < IMPACT_GE_SYMBOLS; n++) {
      if (impact_getparam(fd, IMPACT_PARAM_GE_SYMBOL(n), &v)) {
         fprintf(stderr, "impact: GE symbol %u not readable\n", n);
         return false;
      }
      sym[n] = v;
   }
   memcpy(screen->ge_sym, sym, sizeof(sym));
   if (!impact_hq_resolve(&screen->hq, sym, set)) {
      fprintf(stderr, "impact: symbol table of microcode set %u incomplete\n",
              set);
      return false;
   }
   screen->mc_words = malloc(sizeof(impact_mc_words));
   if (!screen->mc_words)
      return false;
   impact_mc_relocate(screen->mc_words, sym);
   screen->mc_len = ARRAY_SIZE(impact_mc_words);
   screen->mc_viewport = IMPACT_MC_VIEWPORT;
   screen->mc_scissor = IMPACT_MC_SCISSOR;
   impact_mc_find_tokens(screen);
   return true;
}

/* 24-bit TrueColor, single and double buffered, without and with the
 * 24-bit depth / 8-bit stencil planes; accumulation in host memory.  Double
 * buffered only with DB32: without it (1 RSS at 1280x1024) IRIX offers the
 * 24-bit visuals single buffered (0x20000d/e, irixemu octane-si GLX list).
 * The layout's Z flag only names a bank slot (vfc_drb): depth is offered in
 * every layout, as on the MXI's PROM mode with DB32 and no Z bank [I]
 */
static const __DRIconfig **
impact_fill_in_modes(unsigned layout, unsigned screen_mode)
{
   static const GLenum back_buffer_modes[] = {
      __DRI_ATTRIB_SWAP_NONE, __DRI_ATTRIB_SWAP_UNDEFINED
   };
   static const uint8_t depth_bits[] = { 0, 24, 24 };
   static const uint8_t stencil_bits[] = { 0, 0, 8 };
   uint8_t msaa_samples[1] = { 0 };
   __DRIconfig **configs;
   const unsigned px = screen_mode & 0x1f;

   /*
    * A 15/12-bit screen (DID 0 pixel mode 0x07 / 0x05): IRIX's 5/5/5/1 and
    * 4/4/4/4 visuals, double buffered in the pixel only (octane-si /
    * octane-mxi GLX lists 0x20000b, 0x200009); the X visuals of that depth
    * are the only ones with windows there
    */
   if (px == 0x07 || px == 0x05)
      configs = driCreateConfigs(px == 0x07 ? MESA_FORMAT_R5G5B5A1_UNORM :
                                 MESA_FORMAT_R4G4B4A4_UNORM,
                                 depth_bits, stencil_bits,
                                 ARRAY_SIZE(depth_bits),
                                 back_buffer_modes + 1, 1,
                                 msaa_samples, ARRAY_SIZE(msaa_samples),
                                 GL_TRUE, GL_FALSE);
   else
      configs = driCreateConfigs(MESA_FORMAT_B8G8R8X8_UNORM,
                                 depth_bits, stencil_bits,
                                 ARRAY_SIZE(depth_bits),
                                 back_buffer_modes,
                                 layout & IMPACT_LAYOUT_DB32 ? ARRAY_SIZE(back_buffer_modes) : 1,
                                 msaa_samples, ARRAY_SIZE(msaa_samples),
                                 GL_TRUE, GL_FALSE);
   if (!configs)
      fprintf(stderr, "impact: no FBConfigs\n");
   return (const __DRIconfig **) configs;
}

static void
impact_dri2_flush(__DRIdrawable *drawable)
{
   struct impact_context *imp;

   if (!drawable->driContextPriv || !drawable->driContextPriv->driverPrivate)
      return;

   imp = drawable->driContextPriv->driverPrivate;
   imp->glCtx.Driver.Flush(&imp->glCtx, 0);
}

/* The X driver exchanges front and back at every swap and asynchronous
 * flips send no invalidate: the buffers are fetched again after a swap
 */
static void
impact_dri2_flush_with_flags(__DRIcontext *cPriv, __DRIdrawable *dPriv,
                             unsigned flags,
                             enum __DRI2throttleReason reason)
{
   struct impact_context *imp = cPriv ? cPriv->driverPrivate : NULL;

   if (!imp)
      return;
   if (flags & (__DRI2_FLUSH_DRAWABLE | __DRI2_FLUSH_CONTEXT))
      imp->glCtx.Driver.Flush(&imp->glCtx, 0);
   if (dPriv && reason == __DRI2_THROTTLE_SWAPBUFFER)
      dri2InvalidateDrawable(dPriv);
}

static const struct __DRI2flushExtensionRec impact_flush_extension = {
   .base = { __DRI2_FLUSH, 4 },
   .flush = impact_dri2_flush,
   .invalidate = dri2InvalidateDrawable,
   .flush_with_flags = impact_dri2_flush_with_flags,
};

static int
impact_query_renderer_integer(__DRIscreen *psp, int param,
                              unsigned int *value)
{
   struct impact_screen *screen = psp->driverPrivate;

   switch (param) {
   case __DRI2_RENDERER_VENDOR_ID:
      value[0] = 0x10a9;	/* Silicon Graphics */
      return 0;
   case __DRI2_RENDERER_DEVICE_ID:
      value[0] = screen->chip;
      return 0;
   case __DRI2_RENDERER_ACCELERATED:
      value[0] = 1;
      return 0;
   case __DRI2_RENDERER_VIDEO_MEMORY:
      value[0] = screen->tex_mem >> 20;
      return 0;
   case __DRI2_RENDERER_UNIFIED_MEMORY_ARCHITECTURE:
      value[0] = 0;
      return 0;
   default:
      return driQueryRendererIntegerCommon(psp, param, value);
   }
}

static int
impact_query_renderer_string(__DRIscreen *psp, int param, const char **value)
{
   struct impact_screen *screen = psp->driverPrivate;

   switch (param) {
   case __DRI2_RENDERER_VENDOR_ID:
      value[0] = "SGI";
      return 0;
   case __DRI2_RENDERER_DEVICE_ID:
      value[0] = screen->chip == IMPACT_CHIP_HQ4 ? "IMPACTSR (HQ4)" :
                                                   "IMPACT (HQ3)";
      return 0;
   default:
      return -1;
   }
}

static const __DRI2rendererQueryExtension impact_renderer_query = {
   .base = { __DRI2_RENDERER_QUERY, 1 },
   .queryInteger = impact_query_renderer_integer,
   .queryString = impact_query_renderer_string,
};

static const __DRIextension *impact_screen_extensions[] = {
   &dri2ConfigQueryExtension.base,
   &impact_flush_extension.base,
   &impact_renderer_query.base,
   &dri2NoErrorExtension.base,
   NULL
};

static void
impactDestroyScreen(__DRIscreen *sPriv)
{
   struct impact_screen *screen = sPriv->driverPrivate;

   if (!screen)
      return;

   impact_tram_fini(screen);
   free(screen->mc_words);
   impact_bo_manager_fini(&screen->bom);
   driDestroyOptionInfo(&screen->optionCache);
   free(screen);
   sPriv->driverPrivate = NULL;
}

static const __DRIconfig **
impactInitScreen(__DRIscreen *sPriv)
{
   struct impact_screen *screen;
   uint64_t v = 0;

   IMPACT_DEBUG = parse_debug_string(getenv("IMPACT_DEBUG"), debug_control);

   screen = calloc(1, sizeof(*screen));
   if (!screen)
      return NULL;
   screen->sPriv = sPriv;
   sPriv->driverPrivate = screen;

   if (impact_getparam(sPriv->fd, IMPACT_PARAM_CHIP, &v)) {
      fprintf(stderr, "impact: kernel driver without GETPARAM\n");
      goto fail;
   }
   screen->chip = v;

   /* Without GE11 microcode there is no 3D: no hardware visuals */
   if (impact_getparam(sPriv->fd, IMPACT_PARAM_GE_UCODE, &v) || !v) {
      if (IMPACT_DEBUG & IMPACT_DEBUG_DRI)
         fprintf(stderr, "impact: GE11 microcode not loaded\n");
      goto fail;
   }
   screen->ge_ucode = true;
   if (!impact_init_symbols(screen, sPriv->fd))
      goto fail;

   if (impact_getparam(sPriv->fd, IMPACT_PARAM_NUM_GE, &v) == 0)
      screen->num_ge = v;
   if (impact_getparam(sPriv->fd, IMPACT_PARAM_NUM_RSS, &v) == 0)
      screen->num_rss = v;
   screen->mc_words[IMPACT_MC_RSS] = screen->num_rss >> 1;
   if (impact_getparam(sPriv->fd, IMPACT_PARAM_FB_WIDTH, &v) == 0)
      screen->fb_width = v;
   if (impact_getparam(sPriv->fd, IMPACT_PARAM_FB_HEIGHT, &v) == 0)
      screen->fb_height = v;
   if (impact_getparam(sPriv->fd, IMPACT_PARAM_FB_BANKS, &v) == 0)
      screen->fb_banks = v;
   /* kernels without the parameter: the 2-RSS layout */
   screen->fb_layout = 2 | IMPACT_LAYOUT_DB32 | IMPACT_LAYOUT_Z;
   if (impact_getparam(sPriv->fd, IMPACT_PARAM_FB_LAYOUT, &v) == 0)
      screen->fb_layout = v;
   /* kernels without it: the 24-bit screen */
   screen->screen_mode = 0x7a4;
   if (impact_getparam(sPriv->fd, IMPACT_PARAM_SCREEN_MODE, &v) == 0)
      screen->screen_mode = v;
   if (IMPACT_DEBUG & IMPACT_DEBUG_DRI)
      fprintf(stderr, "impact: layout %u visible banks%s%s\n", IMPACT_LAYOUT_VISIBLE(screen->fb_layout),
              screen->fb_layout & IMPACT_LAYOUT_DB32 ? ", DB32" : "",
              screen->fb_layout & IMPACT_LAYOUT_Z ? ", Z" : "");
   if (impact_getparam(sPriv->fd, IMPACT_PARAM_TEX_MEM, &v) == 0)
      screen->tex_mem = v;
   screen->cmd_lists = impact_getparam(sPriv->fd, IMPACT_PARAM_CMD_LISTS, &v) == 0 && v;
   screen->tram_big = screen->tex_mem >= (2u << 20);
   /* RSS 0x111 TRAM bits 6:5: 0 on 1 MiB, 2 on 2 MiB and more (3D §4.6.1
    * rule 1 [S]); the traced word 0x40440 is of a 4 MiB board
    */
   for (unsigned i = 0; i + 1 < screen->mc_len; i++)
      if (screen->mc_words[i] == 0x111 && screen->mc_words[i + 1] == 0x40440) {
         screen->mc_words[i + 1] = (0x40440 & ~0x60u) | (screen->tram_big ? 0x40 : 0);
         break;
      }
   if (impact_getparam(sPriv->fd, IMPACT_PARAM_MAX_SELECTORS, &v) || !v)
      goto fail;
   screen->max_sel = MIN2(v, 3);
   /* libGLcore: IMPACT/<GEs>/<RSSs>/<TRAM MiB per RSS> */
   snprintf(screen->renderer, sizeof(screen->renderer), "IMPACT/%u/%u/%u",
            screen->num_ge, screen->num_rss, (unsigned) (screen->tex_mem >> 20));

   if (!impact_bo_manager_init(&screen->bom, sPriv->fd))
      goto fail;

   driParseOptionInfo(&screen->optionCache, impact_driconf,
                      ARRAY_SIZE(impact_driconf));

   sPriv->extensions = impact_screen_extensions;
   sPriv->max_gl_compat_version = 13;

   return impact_fill_in_modes(screen->fb_layout, screen->screen_mode);

fail:
   free(screen->mc_words);
   free(screen);
   sPriv->driverPrivate = NULL;
   return NULL;
}

static void
impact_delete_renderbuffer(struct gl_context *ctx, struct gl_renderbuffer *rb)
{
   struct impact_renderbuffer *irb = (struct impact_renderbuffer *) rb;

   impact_bo_unref(irb->map_bo);
   impact_sw_drop(irb);
   impact_bo_unref(irb->bo);
   _mesa_delete_renderbuffer(ctx, rb);
}

static GLboolean
impact_alloc_window_storage(struct gl_context *ctx, struct gl_renderbuffer *rb,
                            GLenum internalFormat, GLuint width, GLuint height)
{
   rb->Width = width;
   rb->Height = height;
   rb->InternalFormat = internalFormat;
   return GL_TRUE;
}

static struct impact_renderbuffer *
impact_create_renderbuffer(mesa_format format, GLenum buffer,
                           __DRIdrawable *dPriv)
{
   struct impact_renderbuffer *irb = CALLOC_STRUCT(impact_renderbuffer);
   struct gl_renderbuffer *rb;

   if (!irb)
      return NULL;

   rb = &irb->base.Base;
   _mesa_init_renderbuffer(rb, 0);
   rb->ClassID = IMPACT_RB_CLASS;
   rb->Format = format;
   rb->_BaseFormat = _mesa_get_format_base_format(format);
   rb->InternalFormat = rb->_BaseFormat;
   rb->Delete = impact_delete_renderbuffer;
   rb->AllocStorage = impact_alloc_window_storage;
   irb->buffer = buffer;
   irb->dPriv = dPriv;
   return irb;
}

/* Colour rows as the RGBA unsigned byte readback writes them: R,G,B,X / R,G,B,A */
#if UTIL_ARCH_LITTLE_ENDIAN
#define IMPACT_FORMAT_RGBX MESA_FORMAT_R8G8B8X8_UNORM
#define IMPACT_FORMAT_RGBA MESA_FORMAT_R8G8B8A8_UNORM
#else
#define IMPACT_FORMAT_RGBX MESA_FORMAT_X8B8G8R8_UNORM
#define IMPACT_FORMAT_RGBA MESA_FORMAT_A8B8G8R8_UNORM
#endif

static GLboolean
impactCreateBuffer(__DRIscreen *driScrnPriv, __DRIdrawable *driDrawPriv,
                   const struct gl_config *mesaVis, GLboolean isPixmap)
{
   struct impact_framebuffer *ifb;
   struct impact_renderbuffer *irb;

   if (isPixmap)
      return GL_FALSE;

   ifb = CALLOC_STRUCT(impact_framebuffer);
   if (!ifb)
      return GL_FALSE;

   _mesa_initialize_window_framebuffer(&ifb->base, mesaVis);

   /* host copies of the window pixels are RGBA8 as the GE pixel path reads
    * them; the visual's bits are the board's (5/5/5/1, 4/4/4/4: alpha kept) */
   const mesa_format cfmt = mesaVis->alphaBits ? IMPACT_FORMAT_RGBA : IMPACT_FORMAT_RGBX;

   ifb->color_rb[0] = impact_create_renderbuffer(cfmt, GL_FRONT, driDrawPriv);
   _mesa_attach_and_own_rb(&ifb->base, BUFFER_FRONT_LEFT,
                           &ifb->color_rb[0]->base.Base);

   if (mesaVis->doubleBufferMode) {
      ifb->color_rb[1] = impact_create_renderbuffer(cfmt, GL_BACK, driDrawPriv);
      _mesa_attach_and_own_rb(&ifb->base, BUFFER_BACK_LEFT,
                              &ifb->color_rb[1]->base.Base);
   }

   /* Depth and stencil planes of the window pixels, read by DMA [I]; the
    * 32-bit depth words carry the 24-bit Z in bits 31:8 (writes clamp to
    * 0xffffff00 [T]), as the 24-bit visual swrast scales its fragments to
    */
   if (mesaVis->depthBits) {
      irb = impact_create_renderbuffer(MESA_FORMAT_X8_UINT_Z24_UNORM, GL_NONE,
                                       driDrawPriv);
      _mesa_attach_and_own_rb(&ifb->base, BUFFER_DEPTH, &irb->base.Base);
   }
   if (mesaVis->stencilBits) {
      irb = impact_create_renderbuffer(MESA_FORMAT_S_UINT8, GL_NONE,
                                       driDrawPriv);
      _mesa_attach_and_own_rb(&ifb->base, BUFFER_STENCIL, &irb->base.Base);
   }

   _swrast_add_soft_renderbuffers(&ifb->base, GL_FALSE, GL_FALSE, GL_FALSE,
                                  mesaVis->accumRedBits > 0, GL_FALSE);

   driDrawPriv->driverPrivate = ifb;
   return GL_TRUE;
}

static void
impactDestroyBuffer(__DRIdrawable *driDrawPriv)
{
   _mesa_reference_framebuffer(
      (struct gl_framebuffer **)(&driDrawPriv->driverPrivate), NULL);
}

/* Fetches the board objects of the window from the X server and binds
 * the context to them.
 */
void
impact_update_renderbuffers(__DRIcontext *context, __DRIdrawable *drawable)
{
   __DRIscreen *sPriv = context->driScreenPriv;
   struct impact_context *imp = context->driverPrivate;
   struct impact_framebuffer *ifb = drawable->driverPrivate;
   unsigned attachments[4];
   __DRIbuffer *buffers;
   int i = 0, count;

   drawable->lastStamp = drawable->dri2.stamp;

   if (!sPriv->dri2.loader || sPriv->dri2.loader->base.version < 3 ||
       !sPriv->dri2.loader->getBuffersWithFormat)
      return;

   impact_flush_cmds(imp);

   if (_mesa_is_front_buffer_drawing(&ifb->base) ||
       _mesa_is_front_buffer_reading(&ifb->base) || !ifb->color_rb[1]) {
      attachments[i++] = __DRI_BUFFER_FRONT_LEFT;
      attachments[i++] = 32;
   }
   if (ifb->color_rb[1]) {
      attachments[i++] = __DRI_BUFFER_BACK_LEFT;
      attachments[i++] = 32;
   }

   buffers = sPriv->dri2.loader->getBuffersWithFormat(drawable,
                                                      &drawable->w,
                                                      &drawable->h,
                                                      attachments, i / 2,
                                                      &count,
                                                      drawable->loaderPrivate);
   if (!buffers)
      return;

   for (i = 0; i < count; i++) {
      struct impact_renderbuffer *rb;
      struct impact_bo *bo;

      switch (buffers[i].attachment) {
      case __DRI_BUFFER_FRONT_LEFT:
      case __DRI_BUFFER_FAKE_FRONT_LEFT:
         /* a window's real front never reaches the client (xserver
          * dri2ext.c send_buffers_reply), its fake front is the window's
          * front bank (xf86-video-impact); the GE picks the bank drawn
          * from the display ID's state, not from this object
          */
         rb = ifb->color_rb[0];
         break;
      case __DRI_BUFFER_BACK_LEFT:
         rb = ifb->color_rb[1];
         break;
      default:
         fprintf(stderr, "impact: unhandled buffer attachment %d\n",
                 buffers[i].attachment);
         continue;
      }
      if (!rb || (rb->bo && rb->bo->name == buffers[i].name))
         continue;

      if (IMPACT_DEBUG & IMPACT_DEBUG_DRI)
         fprintf(stderr, "impact: buffer %u at attachment %d\n",
                 buffers[i].name, buffers[i].attachment);

      /* another bank behind the buffer (swap): its host copy is stale */
      rb->sh_valid = rb->sh_dirty = false;
      bo = impact_bo_open_name(&imp->screen->bom, buffers[i].name);
      impact_bo_reference(&rb->bo, bo);
      impact_bo_unref(bo);
   }

   impact_bind_drawables(imp);
   driUpdateFramebufferSize(&imp->glCtx, drawable);
   impact_state_clobber(imp, IMPACT_ST_VIEWPORT | IMPACT_ST_SCISSOR | IMPACT_ST_BUFFERS);
}

/*
 * The part of the read drawable on the screen, window coordinates from the
 * bottom, x1/y1 exclusive: libGLcore reads only the pixels the board has
 * (window origin from the GE, __glMgrDoReadPixels [S, T irixemu offscreen]);
 * false: no window (pbuffer, no board object), nothing to clip
 */
bool
impact_read_visible(struct impact_context *imp, int *x0, int *y0, int *x1, int *y1)
{
   struct gl_framebuffer *fb = imp->glCtx.ReadBuffer;
   struct impact_framebuffer *ifb = (struct impact_framebuffer *) fb;
   struct drm_impact_bo_window win;
   struct impact_bo *bo;
   int by;

   if (!fb || !_mesa_is_winsys_fbo(fb) || fb == _mesa_get_incomplete_framebuffer())
      return false;
   bo = ifb->color_rb[1] && ifb->color_rb[1]->bo ? ifb->color_rb[1]->bo :
        ifb->color_rb[0] ? ifb->color_rb[0]->bo : NULL;
   if (!bo)
      return false;
   memset(&win, 0, sizeof(win));
   win.handle = bo->handle;
   if (drmIoctl(bo->bom->fd, DRM_IOCTL_IMPACT_BO_WINDOW, &win))
      return false;
   by = (int) win.screen_height - (win.y + (int) win.height);
   *x0 = MAX2(-win.x, 0);
   *x1 = MIN2((int) win.width, (int) win.screen_width - win.x);
   *y0 = MAX2(-by, 0);
   *y1 = MIN2((int) win.height, (int) win.screen_height - by);
   return true;
}

void
impact_prepare_render(struct impact_context *imp)
{
   __DRIcontext *driContext = imp->driContext;
   __DRIdrawable *drawable;

   if (!driContext->driScreenPriv->dri2.loader)
      return;

   drawable = driContext->driDrawablePriv;
   if (drawable && drawable->dri2.stamp != driContext->dri2.draw_stamp) {
      if (drawable->lastStamp != drawable->dri2.stamp)
         impact_update_renderbuffers(driContext, drawable);
      driContext->dri2.draw_stamp = drawable->dri2.stamp;
   }

   drawable = driContext->driReadablePriv;
   if (drawable && drawable->dri2.stamp != driContext->dri2.read_stamp) {
      if (drawable->lastStamp != drawable->dri2.stamp)
         impact_update_renderbuffers(driContext, drawable);
      driContext->dri2.read_stamp = drawable->dri2.stamp;
   }
}

static GLboolean
impactUnbindContext(__DRIcontext *driContextPriv)
{
   struct impact_context *imp = driContextPriv->driverPrivate;

   /*
    * libGLcore's LoseCurrent: glFlush 0x3600 and 0x20010 = 0x100000 before
    * the switch, also after a swap [T irixemu ctx2]; the GE state stays in
    * the context slot [T]
    */
   if (imp) {
      struct gl_context *ctx = &imp->glCtx;

      FLUSH_VERTICES(ctx, 0, 0);
      /* host copies back: the next context draws on the board's pixels */
      impact_sw_release(imp, ~0u, false);
      impact_op0(&imp->cmd, IMP_OP_FLUSH);
      imp->cmd.flags |= IMPACT_SUBMIT_FLUSH;
      impact_flush_cmds(imp);
   }
   _mesa_make_current(NULL, NULL, NULL);
   return GL_TRUE;
}

static GLboolean
impactMakeCurrent(__DRIcontext *driContextPriv, __DRIdrawable *driDrawPriv,
                  __DRIdrawable *driReadPriv)
{
   GET_CURRENT_CONTEXT(cur);
   struct impact_context *imp =
      driContextPriv ? driContextPriv->driverPrivate : NULL;
   struct gl_framebuffer *drfb, *readfb;

   if (cur && (!imp || cur != &imp->glCtx))
      _mesa_flush(cur);

   if (!imp) {
      _mesa_make_current(NULL, NULL, NULL);
      return GL_TRUE;
   }

   /* host copies of the drawable left go back to its board pixels */
   if (cur == &imp->glCtx && imp->glCtx.DrawBuffer &&
       (!driDrawPriv || imp->glCtx.DrawBuffer != driDrawPriv->driverPrivate))
      impact_sw_release(imp, ~0u, false);

   if (!driDrawPriv && !driReadPriv) {
      drfb = _mesa_get_incomplete_framebuffer();
      readfb = drfb;
   } else {
      drfb = driDrawPriv->driverPrivate;
      readfb = driReadPriv->driverPrivate;
   }

   if (driDrawPriv) {
      impact_update_renderbuffers(driContextPriv, driDrawPriv);
      driContextPriv->dri2.draw_stamp = driDrawPriv->dri2.stamp;
   }
   if (driReadPriv && driReadPriv != driDrawPriv) {
      impact_update_renderbuffers(driContextPriv, driReadPriv);
      driContextPriv->dri2.read_stamp = driReadPriv->dri2.stamp;
   }

   _mesa_make_current(&imp->glCtx, drfb, readfb);
   impact_bind_drawables(imp);

   if (!imp->initial_sent && driDrawPriv) {
      impact_emit_initial_state(imp, driDrawPriv->w, driDrawPriv->h);
      imp->initial_sent = true;
   }
   _mesa_update_state(&imp->glCtx);
   return GL_TRUE;
}

static const struct __DriverAPIRec impact_driver_api = {
   .InitScreen = impactInitScreen,
   .DestroyScreen = impactDestroyScreen,
   .CreateContext = impactCreateContext,
   .DestroyContext = impactDestroyContext,
   .CreateBuffer = impactCreateBuffer,
   .DestroyBuffer = impactDestroyBuffer,
   .MakeCurrent = impactMakeCurrent,
   .UnbindContext = impactUnbindContext,
};

static const struct __DRIDriverVtableExtensionRec impact_vtable = {
   .base = { __DRI_DRIVER_VTABLE, 1 },
   .vtable = &impact_driver_api,
};

static const __DRIextension *impact_driver_extensions[] = {
   &driCoreExtension.base,
   &driDRI2Extension.base,
   &impact_config_options.base,
   &impact_vtable.base,
   NULL
};

PUBLIC const __DRIextension **__driDriverGetExtensions_impact(void)
{
   globalDriverAPI = &impact_driver_api;
   return impact_driver_extensions;
}
