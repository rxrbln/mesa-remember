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
 * \file impact_context.c
 * GE context (CTX_CREATE/BIND/DESTROY), the MakeCurrent initial state
 * stream, flush/finish and the DMA staging objects.
 */

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <xf86drm.h>

#include "drm-uapi/impact_drm.h"
#include "main/api_exec.h"
#include "main/context.h"
#include "main/extensions.h"
#include "main/framebuffer.h"
#include "main/fbobject.h"
#include "main/version.h"
#include "main/vtxfmt.h"
#include "swrast/swrast.h"
#include "swrast_setup/swrast_setup.h"
#include "tnl/tnl.h"
#include "vbo/vbo.h"
#include "drivers/common/driverfuncs.h"
#include "drivers/common/meta.h"
#include "util/u_memory.h"
#include "util/driconf.h"

#include "impact_context.h"

void
impact_flush_cmds(struct impact_context *imp)
{
   struct gl_framebuffer *fb = imp->glCtx.DrawBuffer;
   unsigned i;

   impact_prim_close(imp);
   if (!imp->cmd.used)
      return;

   /* Board objects order the rendering against swaps and scanout */
   if (fb && _mesa_is_winsys_fbo(fb) && fb != _mesa_get_incomplete_framebuffer()) {
      struct impact_framebuffer *ifb = (struct impact_framebuffer *) fb;

      for (i = 0; i < 2; i++)
         if (ifb->color_rb[i] && ifb->color_rb[i]->bo)
            impact_cmd_add_bo(&imp->cmd, ifb->color_rb[i]->bo,
                              IMPACT_SUBMIT_BO_WRITE);
   }

   if (IMPACT_DEBUG & IMPACT_DEBUG_CMD) {
      fprintf(stderr, "impact: submit %u words, %u objects\n",
              imp->cmd.used, imp->cmd.nr_bos);
      for (i = 0; i < imp->cmd.used; i++)
         fprintf(stderr, "%08x%c", imp->cmd.words[i], (i & 7) == 7 ? '\n' : ' ');
      fprintf(stderr, "\n");
   }

   if (IMPACT_DEBUG & IMPACT_DEBUG_NO_SUBMIT)
      imp->cmd.no_submit = true;
   /* a rejected stream leaves the board state unknown */
   if (impact_cmd_submit(&imp->cmd)) {
      impact_pp_invalidate(&imp->cmd);
      impact_state_clobber(imp, IMPACT_ST_ALL);
      imp->bm.valid = false;
   }
}

void
impact_finish(struct impact_context *imp)
{
   impact_flush_cmds(imp);
   impact_cmd_wait_seq(&imp->cmd, imp->cmd.last_seq, false);
}

static const GLubyte *
impactGetString(struct gl_context *ctx, GLenum name)
{
   switch (name) {
   case GL_VENDOR:
      return (const GLubyte *) "SGI";
   case GL_RENDERER:
      return (const GLubyte *) IMPACT_CONTEXT(ctx)->screen->renderer;
   case GL_EXTENSIONS:
      if (IMPACT_CONTEXT(ctx)->tx)
         return (const GLubyte *) impact_texext_extensions(IMPACT_CONTEXT(ctx));
      return (const GLubyte *) dri_imaging_extensions(ctx);
   default:
      return NULL;
   }
}

/* glFlush: 0x3600 [T]; IMPACT_SUBMIT_FLUSH has the kernel write the
 * 0x20010 flag of the vendor client after the stream
 */
static void
impactFlush(struct gl_context *ctx, unsigned gallium_flush_flags)
{
   struct impact_context *imp = IMPACT_CONTEXT(ctx);

   FLUSH_VERTICES(ctx, 0, 0);
   /* colour on the host reaches the board (swap, other clients); depth and
    * stencil stay host-side until a board operation needs them
    */
   impact_sw_release(imp, BUFFER_BITS_COLOR, true);
   if (imp->cmd.used) {
      impact_op0(&imp->cmd, IMP_OP_FLUSH);
      imp->cmd.flags |= IMPACT_SUBMIT_FLUSH;
   }
   impact_flush_cmds(imp);
   imp->front_buffer_dirty = GL_FALSE;
}

static void
impactFinish(struct gl_context *ctx)
{
   struct impact_context *imp = IMPACT_CONTEXT(ctx);

   impactFlush(ctx, 0);
   impact_cmd_wait_seq(&imp->cmd, imp->cmd.last_seq, false);
}

/* Lists a host object for DMA in the current submission and returns its
 * selector; a full selector set flushes first.
 */
int
impact_dma_bo(struct impact_context *imp, struct impact_bo *bo, uint32_t flags)
{
   int sel = impact_cmd_add_bo(&imp->cmd, bo, flags);

   if (sel < 0) {
      impact_flush_cmds(imp);
      sel = impact_cmd_add_bo(&imp->cmd, bo, flags);
   }
   return sel;
}

static bool
impact_staging_busy(struct impact_context *imp, struct impact_bo *bo)
{
   unsigned i;

   for (i = 0; i < imp->cmd.nr_bos; i++)
      if (imp->cmd.bo_refs[i] == bo)
         return true;
   return impact_cmd_wait_seq(&imp->cmd, bo->last_seq, true) == -EBUSY;
}

/* An idle host object of at least size bytes, mapped */
struct impact_bo *
impact_staging_get(struct impact_context *imp, uint64_t size)
{
   struct impact_bo *bo;
   unsigned i;

   for (i = 0; i < imp->nr_staging; i++) {
      bo = imp->staging[i];
      if (bo->size >= size && !impact_staging_busy(imp, bo)) {
         imp->staging[i] = imp->staging[--imp->nr_staging];
         return bo;
      }
   }

   size = MAX2(util_next_power_of_two64(size), 64 * 1024);
   bo = impact_bo_create_host(&imp->screen->bom, size);
   if (bo && !impact_bo_map(bo)) {
      impact_bo_unref(bo);
      bo = NULL;
   }
   return bo;
}

void
impact_staging_put(struct impact_context *imp, struct impact_bo *bo)
{
   if (imp->nr_staging == imp->max_staging) {
      unsigned max = imp->max_staging ? imp->max_staging * 2 : 8;
      struct impact_bo **s = realloc(imp->staging, max * sizeof(*s));

      if (!s) {
         impact_bo_unref(bo);
         return;
      }
      imp->staging = s;
      imp->max_staging = max;
   }
   imp->staging[imp->nr_staging++] = bo;
}

#define IMPACT_STREAM_SIZE	(1024 * 1024)

/*
 * A range for a small upload in one host object used in turn, so its DMA
 * table stays installed (a new object per upload: a table install behind a
 * GE fence); at the end the object is reused once the board read it.
 * NULL: too large, the caller takes a staging object.
 */
struct impact_bo *
impact_stream_get(struct impact_context *imp, uint64_t size, uint32_t *off)
{
   size = ALIGN(size, 64);
   if (size > IMPACT_STREAM_SIZE / 4)
      return NULL;
   if (!imp->stream_bo) {
      imp->stream_bo = impact_bo_create_host(&imp->screen->bom, IMPACT_STREAM_SIZE);
      if (imp->stream_bo && !impact_bo_map(imp->stream_bo)) {
         impact_bo_unref(imp->stream_bo);
         imp->stream_bo = NULL;
      }
      if (!imp->stream_bo)
         return NULL;
      imp->stream_head = 0;
   }
   if (imp->stream_head + size > IMPACT_STREAM_SIZE) {
      if (impact_staging_busy(imp, imp->stream_bo)) {
         impact_flush_cmds(imp);
         impact_cmd_wait_seq(&imp->cmd, imp->stream_bo->last_seq, false);
      }
      imp->stream_head = 0;
   }
   *off = imp->stream_head;
   imp->stream_head += size;
   return imp->stream_bo;
}

static struct impact_bo *
drawable_bo(__DRIdrawable *d)
{
   struct impact_framebuffer *ifb = d ? d->driverPrivate : NULL;
   struct impact_renderbuffer *rb;

   if (!ifb)
      return NULL;
   rb = ifb->color_rb[1] && ifb->color_rb[1]->bo ? ifb->color_rb[1] :
                                                   ifb->color_rb[0];
   return rb ? rb->bo : NULL;
}

/* The context renders into the display ID of the draw drawable's board
 * objects (origin, clip and banks from the kernel's display ID state);
 * a different read drawable (glXMakeContextCurrent) is named as the
 * read object of the bind
 */
void
impact_bind_drawables(struct impact_context *imp)
{
   struct impact_bo *draw = drawable_bo(imp->driContext->driDrawablePriv);
   struct impact_bo *read = drawable_bo(imp->driContext->driReadablePriv);
   struct drm_impact_ctx_bind req;

   if (!draw)
      return;
   if (read == draw)
      read = NULL;
   if (draw == imp->bound_bo && read == imp->bound_read_bo)
      return;

   impact_flush_cmds(imp);
   memset(&req, 0, sizeof(req));
   req.ctx = imp->hw_ctx;
   req.handle = draw->handle;
   req.read_handle = read ? read->handle : 0;
   if (drmIoctl(imp->screen->sPriv->fd, DRM_IOCTL_IMPACT_CTX_BIND, &req)) {
      fprintf(stderr, "impact: CTX_BIND failed: %s\n", strerror(errno));
      return;
   }
   impact_bo_reference(&imp->bound_bo, draw);
   impact_bo_reference(&imp->bound_read_bo, read);
}

/* The MakeCurrent stream of the vendor client with this window's viewport
 * and scissor box [T]; the window size registers are kernel state
 */
void
impact_emit_initial_state(struct impact_context *imp, unsigned width,
                          unsigned height)
{
   const struct impact_screen *screen = imp->screen;
   uint32_t *p = impact_cmd_space(&imp->cmd, screen->mc_len);

   width = MAX2(width, 1);
   height = MAX2(height, 1);
   memcpy(p, screen->mc_words, 4 * screen->mc_len);
   p[screen->mc_viewport + 2] = width;
   p[screen->mc_viewport + 3] = height;
   p[screen->mc_scissor + 1] = width - 1;
   p[screen->mc_scissor + 3] = height - 1;
   /* op 0x9a {PP1 read mode x2} of the visual: 24-bit 0x2200, 15-bit 0x100,
    * 12-bit 0 [T irixemu octane-si 0x20000d / 0x20000b / 0x200009] */
   if (screen->mc_pp1read) {
      const unsigned rbits = imp->glCtx.Visual.redBits;
      const uint32_t rd = rbits >= 8 ? 0x2200 : rbits == 5 ? 0x100 : 0;

      p[screen->mc_pp1read + 1] = rd;
      p[screen->mc_pp1read + 2] = rd;
   }
   /* the buffer selects of this context's visual: back drawn and read when double buffered */
   for (unsigned i = 0; i < screen->mc_nbufsel; i++) {
      uint32_t *t = p + screen->mc_bufsel[i];
      const unsigned back = impact_back_code(&imp->glCtx.Visual);
      const GLenum buf = back ? GL_BACK : GL_FRONT;

      t[2] = buf;
      if (t[3] == 0x0000490c)
         impact_draw_buffer_words(back, buf, t + 4);
      else
         impact_read_buffer_words(back, buf, t + 4);
   }
   impact_state_clobber(imp, IMPACT_ST_ALL);
   impact_pp_invalidate(&imp->cmd);
   imp->bm.valid = false;
}

GLboolean
impactCreateContext(gl_api api, const struct gl_config *mesaVis,
                    __DRIcontext *driContextPriv,
                    const struct __DriverContextConfig *ctx_config,
                    unsigned *error, void *sharedContextPrivate)
{
   __DRIscreen *sPriv = driContextPriv->driScreenPriv;
   struct impact_screen *screen = sPriv->driverPrivate;
   struct dd_function_table functions;
   struct drm_impact_ctx_create creq;
   struct impact_context *imp;
   struct gl_context *ctx, *shareCtx;
   unsigned levels;

   if (ctx_config->flags & ~(__DRI_CTX_FLAG_DEBUG | __DRI_CTX_FLAG_NO_ERROR)) {
      *error = __DRI_CTX_ERROR_UNKNOWN_FLAG;
      return GL_FALSE;
   }
   if (ctx_config->attribute_mask) {
      *error = __DRI_CTX_ERROR_UNKNOWN_ATTRIBUTE;
      return GL_FALSE;
   }

   imp = align_calloc(sizeof(*imp), 16);
   if (!imp) {
      *error = __DRI_CTX_ERROR_NO_MEMORY;
      return GL_FALSE;
   }
   imp->screen = screen;
   imp->hq = &screen->hq;
   imp->driContext = driContextPriv;

   memset(&creq, 0, sizeof(creq));
   if (drmIoctl(sPriv->fd, DRM_IOCTL_IMPACT_CTX_CREATE, &creq)) {
      fprintf(stderr, "impact: CTX_CREATE failed: %s\n", strerror(errno));
      align_free(imp);
      *error = __DRI_CTX_ERROR_NO_MEMORY;
      return GL_FALSE;
   }
   imp->hw_ctx = creq.ctx;

   if (!impact_cmd_init(&imp->cmd, sPriv->fd, screen->max_sel,
                        screen->num_ge)) {
      *error = __DRI_CTX_ERROR_NO_MEMORY;
      goto fail_hw;
   }
   imp->cmd.hw_ctx = imp->hw_ctx;
   imp->cmd.pp_off = IMPACT_DEBUG & IMPACT_DEBUG_NO_PP_CACHE;
   imp->prim_mode = -1;
   {
      driOptionCache opts;

      driParseConfigFiles(&opts, &screen->optionCache, sPriv->myNum, "impact",
                          NULL, NULL, NULL, 0, NULL, 0);
      imp->aa_line_coverage = driQueryOptionb(&opts, "aa_line_coverage");
      imp->tex_shrink = driQueryOptionb(&opts, "texture_shrink") &&
                        !(IMPACT_DEBUG & IMPACT_DEBUG_NO_SHRINK);
      driDestroyOptionCache(&opts);
   }

   _mesa_init_driver_functions(&functions);
   _tnl_init_driver_draw_function(&functions);
   functions.Draw = impact_draw;
   functions.GetString = impactGetString;
   functions.Flush = impactFlush;
   functions.Finish = impactFinish;
   impactInitStateFuncs(&functions);
   impactInitRenderFuncs(&functions);
   impactInitTextureFuncs(&functions);
   impactInitPixelFuncs(&functions);

   shareCtx = sharedContextPrivate ?
      &((struct impact_context *) sharedContextPrivate)->glCtx : NULL;

   ctx = &imp->glCtx;
   if (!_mesa_initialize_context(ctx, api, mesaVis, shareCtx, &functions)) {
      *error = __DRI_CTX_ERROR_NO_MEMORY;
      goto fail_cmd;
   }
   driContextPriv->driverPrivate = imp;
   driContextSetFlags(ctx, ctx_config->flags);

   _mesa_meta_init(ctx);

   /* One texture unit; 512 with texture memory, 1024 without, as libGLcore
    * [T: irixemu GL_MAX_TEXTURE_SIZE octane-mxi/-sit, 1ge-1rss-t1,
    * 1ge-2rss-t2 512, octane-si/-ssi 1024]; level 0 fits the memory [I]
    */
   levels = screen->tex_mem ? 10 : 11;
   while (levels > 7 && screen->tex_mem &&
          (4ull << (2 * (levels - 1))) > screen->tex_mem)
      levels--;
   ctx->Const.MaxTextureUnits = 1;
   ctx->Const.Program[MESA_SHADER_FRAGMENT].MaxTextureImageUnits = 1;
   ctx->Const.MaxTextureCoordUnits = 1;
   ctx->Const.MaxCombinedTextureImageUnits = 1;
   ctx->Const.MaxTextureSize = 1 << (levels - 1);
   /* 3D textures up to 64 (t3-size-64x64x4); depth above 16 in swrast */
   ctx->Const.Max3DTextureLevels =
      (IMPACT_DEBUG & IMPACT_DEBUG_NO_TEX3D) ? 1 : 7;
   ctx->Const.MaxCubeTextureLevels = 1;
   ctx->Const.StripTextureBorder = GL_TRUE;
   ctx->Const.MaxLights = 8;
   ctx->Const.MaxClipPlanes = 6;
   ctx->Const.MaxDrawBuffers = 1;
   ctx->Const.MaxColorAttachments = 1;
   ctx->Const.MaxViewportWidth = 2048;
   ctx->Const.MaxViewportHeight = 2048;
   ctx->Const.MaxRenderbufferSize = 2048;

   _swrast_CreateContext(ctx);
   _vbo_CreateContext(ctx, false);
   _tnl_CreateContext(ctx);
   _swsetup_CreateContext(ctx);
   _swsetup_Wakeup(ctx);

   /* The GE computes fog itself; tnl fog only feeds feedback/swrast */
   _tnl_allow_vertex_fog(ctx, GL_TRUE);
   _tnl_allow_pixel_fog(ctx, GL_FALSE);
   _swrast_allow_vertex_fog(ctx, GL_TRUE);
   _swrast_allow_pixel_fog(ctx, GL_FALSE);

   /* Traced blend tokens take raw enums (0x6004, 0xd910) [T] */
   ctx->Extensions.EXT_blend_color = true;
   ctx->Extensions.EXT_blend_minmax = true;
   /* SGIS_texture_border_clamp of the vendor list: 0x180 bits, 0x184/0x185 */
   ctx->Extensions.ARB_texture_border_clamp =
      !(IMPACT_DEBUG & IMPACT_DEBUG_NO_BORDER);

   impact_init_pipeline(ctx);
   impact_init_span_funcs(ctx);

   impact_state_clobber(imp, IMPACT_ST_ALL);
   imp->new_gl_state = ~0;
   imp->tcl_mode = IMPACT_TCL_HW;

   _mesa_override_extensions(ctx);
   _mesa_compute_version(ctx);
   if (ctx->Version < ctx_config->major_version * 10 +
                      ctx_config->minor_version) {
      *error = __DRI_CTX_ERROR_BAD_VERSION;
      goto fail_mesa;
   }

   _mesa_initialize_dispatch_tables(ctx);
   _mesa_initialize_vbo_vtxfmt(ctx);
   impact_init_matrix_dispatch(imp);
   impact_select_init(ctx);
   impact_imaging_init(imp);
   impact_texext_init(imp);
   impact_init_eval(ctx);

   *error = __DRI_CTX_ERROR_SUCCESS;
   return GL_TRUE;

fail_mesa:
   driContextPriv->driverPrivate = NULL;
   ctx->Driver.Flush = NULL;
   _swsetup_DestroyContext(ctx);
   _tnl_DestroyContext(ctx);
   _vbo_DestroyContext(ctx);
   _swrast_DestroyContext(ctx);
   _mesa_meta_free(ctx);
   _mesa_free_context_data(ctx, true);
fail_cmd:
   impact_cmd_fini(&imp->cmd);
   for (unsigned a = 0; a < IMPACT_ST_NUM; a++)
      free(imp->atom_cache[a].words);
fail_hw:
   {
      struct drm_impact_ctx_destroy dreq = { .ctx = imp->hw_ctx };
      drmIoctl(sPriv->fd, DRM_IOCTL_IMPACT_CTX_DESTROY, &dreq);
   }
   align_free(imp);
   return GL_FALSE;
}

void
impactDestroyContext(__DRIcontext *driContextPriv)
{
   struct impact_context *imp = driContextPriv->driverPrivate;
   GET_CURRENT_CONTEXT(cur);
   struct drm_impact_ctx_destroy dreq;
   struct gl_context *ctx;
   unsigned i;

   if (!imp)
      return;
   ctx = &imp->glCtx;

   if (cur == ctx)
      impact_sw_release(imp, ~0u, false);
   impact_finish(imp);
   impact_select_fini(imp);
   impact_dl_fini(imp);
   impact_texext_destroy(imp);
   _mesa_meta_free(ctx);
   if (cur == ctx)
      _mesa_make_current(NULL, NULL, NULL);

   /* _mesa_free_context_data flushes after vbo and swrast are gone */
   ctx->Driver.Flush = NULL;
   _swsetup_DestroyContext(ctx);
   _tnl_DestroyContext(ctx);
   _vbo_DestroyContext(ctx);
   _swrast_DestroyContext(ctx);
   _mesa_free_context_data(ctx, true);

   impact_finish(imp);
   impact_imaging_destroy(imp);
   for (i = 0; i < imp->nr_staging; i++)
      impact_bo_unref(imp->staging[i]);
   impact_bo_unref(imp->stream_bo);
   free(imp->staging);
   free(imp->lut_words);
   free(imp->elts);
   impact_bo_unref(imp->bound_bo);
   impact_bo_unref(imp->bound_read_bo);
   impact_cmd_fini(&imp->cmd);
   for (unsigned a = 0; a < IMPACT_ST_NUM; a++)
      free(imp->atom_cache[a].words);

   memset(&dreq, 0, sizeof(dreq));
   dreq.ctx = imp->hw_ctx;
   drmIoctl(imp->screen->sPriv->fd, DRM_IOCTL_IMPACT_CTX_DESTROY, &dreq);

   align_free(imp);
   driContextPriv->driverPrivate = NULL;
}
