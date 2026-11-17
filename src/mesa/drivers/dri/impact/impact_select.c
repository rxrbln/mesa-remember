/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 *
 * SGI IMPACT: selection on the geometry engine as libGLcore does it
 * (__glMgrim_RenderMode, __glMgrGetSelectData; 3D command reference §4.9,
 * irixemu scene-select-1ge, octane-si [T client words]).  RenderMode(SELECT)
 * takes an ERAM block of 0x800 words for the hit stream and starts the GE's
 * selection with its resource index (0xcb04); the name stack goes to the GE
 * (0xc400 / 0xc704 / 0xc504 / 0xc600), primitives take the GE T&L path and
 * draw nothing.  At the end (0xc900) the stream's last word index (query of
 * symbol 254, 0xcec in hq3_revB_HQ4.u) and its words (query {i, -1, index})
 * come back as GE query answers: records {names, zmin, zmax, name...}, one
 * word after each, z as floats.  Mesa's own hits (a raster position's) go
 * to the GE as window points before each name change, so the records keep
 * GL's order.  IMPACT_DEBUG=swselect: Mesa's software selection.
 */

#include <string.h>
#include <xf86drm.h>

#include "main/context.h"
#include "main/dispatch.h"
#include "main/feedback.h"
#include "main/macros.h"
#include "main/mtypes.h"
#include "util/u_math.h"

#include "impact_context.h"

#define SEL_ERAM_WORDS	0x800	/* libGLcore's selection request [T] */
#define SEL_SYM_END	254	/* hit stream end: 0xcec in hq3_revB_HQ4.u [T value] */

static void
sel_write(struct gl_context *ctx, GLuint v)
{
   if (ctx->Select.BufferCount < ctx->Select.BufferSize)
      ctx->Select.Buffer[ctx->Select.BufferCount] = v;
   ctx->Select.BufferCount++;
}

/* a hit Mesa recorded itself (RasterPos, WindowPos) into the GE's names */
static void
sel_soft_hits(struct impact_context *imp)
{
   struct gl_context *ctx = &imp->glCtx;
   struct gl_framebuffer *fb = ctx->DrawBuffer;

   if (!ctx->Select.HitFlag)
      return;
   impact_prim_close(imp);
   impact_select_window_points(imp, fb ? MAX2(fb->Width, 1) * 0.5f : 0.5f,
                               fb ? MAX2(fb->Height, 1) * 0.5f : 0.5f,
                               ctx->Select.HitMinZ, ctx->Select.HitMaxZ);
   ctx->Select.HitFlag = GL_FALSE;
   ctx->Select.HitMinZ = 1.0f;
   ctx->Select.HitMaxZ = 0.0f;
}

/* the words of n GE queries of the hit stream; false: no answers */
static bool
sel_query(struct impact_context *imp, const uint32_t (*q)[3], unsigned n,
          uint32_t *a)
{
   unsigned i;

   for (i = 0; i < n; i++)
      impact_opv(&imp->cmd, IMP_OP_GE_FENCE, 3, q[i]);
   imp->cmd.answers = a;
   imp->cmd.nr_answers = n;
   impact_flush_cmds(imp);
   return imp->cmd.nanswers == n;
}

static void
sel_begin(struct impact_context *imp)
{
   struct gl_context *ctx = &imp->glCtx;
   const struct impact_screen *screen = imp->screen;
   struct drm_impact_eram_alloc req;

   if ((IMPACT_DEBUG & IMPACT_DEBUG_SW_SELECT) || !imp->hw_ctx ||
       screen->ge_sym[SEL_SYM_END] == IMPACT_HQSYM_UNUSED)
      return;
   impact_prim_close(imp);
   impact_op0(&imp->cmd, IMP_OP_FLUSH);
   impact_flush_cmds(imp);
   memset(&req, 0, sizeof(req));
   req.ctx = imp->hw_ctx;
   req.size = SEL_ERAM_WORDS;
   if (drmIoctl(screen->sPriv->fd, DRM_IOCTL_IMPACT_ERAM_ALLOC, &req))
      return;
   imp->sel_index = req.index;
   imp->sel_on = true;
   impact_op1(&imp->cmd, IMP_OP_SEL_BEGIN, req.index);
   /* Mesa's software selection state stays empty */
   ctx->Select.HitFlag = GL_FALSE;
   ctx->Select.HitMinZ = 1.0f;
   ctx->Select.HitMaxZ = 0.0f;
}

static void
sel_end(struct impact_context *imp)
{
   struct gl_context *ctx = &imp->glCtx;
   const struct impact_screen *screen = imp->screen;
   const uint32_t qend[1][3] = { { screen->ge_sym[SEL_SYM_END], 1, 1 } };
   struct drm_impact_eram_free fr = { .ctx = imp->hw_ctx, .index = imp->sel_index };
   uint32_t (*q)[3] = NULL, *w = NULL, end = 0, names;
   const GLfloat zscale = (GLfloat) ~0u;
   unsigned i, k;

   sel_soft_hits(imp);
   impact_prim_close(imp);
   impact_op0(&imp->cmd, IMP_OP_SEL_END);
   if (!sel_query(imp, qend, 1, &end)) {
      fprintf(stderr, "impact: selection hit count not read back\n");
      end = 0;
   }
   end = MIN2(end, SEL_ERAM_WORDS);
   /* as __glMgrGetSelectData: per record its name count, then zmin, zmax and
    * the names; the word after a record is not read [T] */
   q = malloc((SEL_ERAM_WORDS + 2) * sizeof(*q));
   w = malloc((SEL_ERAM_WORDS + 2) * sizeof(*w));
   for (i = 1; q && w && i < end; i += 4 + names) {
      const uint32_t q1[1][3] = { { i, ~0u, imp->sel_index } };

      if (!sel_query(imp, q1, 1, &names) || i + 3 + names > end)
         break;
      for (k = 0; k < 2 + names; k++) {
         q[k][0] = i + 1 + k;
         q[k][1] = ~0u;
         q[k][2] = imp->sel_index;
      }
      if (!sel_query(imp, (const uint32_t (*)[3]) q, 2 + names, w)) {
         fprintf(stderr, "impact: selection hit record not read back\n");
         break;
      }
      sel_write(ctx, names);
      sel_write(ctx, (GLuint) (zscale * uif(w[0])));
      sel_write(ctx, (GLuint) (zscale * uif(w[1])));
      for (k = 0; k < names; k++)
         sel_write(ctx, w[2 + k]);
      ctx->Select.Hits++;
   }
   free(q);
   free(w);
   impact_op0(&imp->cmd, IMP_OP_SEL_DONE);
   impact_op0(&imp->cmd, IMP_OP_FLUSH);
   impact_flush_cmds(imp);
   drmIoctl(screen->sPriv->fd, DRM_IOCTL_IMPACT_ERAM_FREE, &fr);
   imp->sel_on = false;
}

static GLint GLAPIENTRY
impact_RenderMode(GLenum mode)
{
   GET_CURRENT_CONTEXT(ctx);
   struct impact_context *imp = IMPACT_CONTEXT(ctx);
   GLint r;

   if (imp->sel_on && ctx->RenderMode == GL_SELECT && !_mesa_inside_begin_end(ctx) &&
       (mode == GL_RENDER || mode == GL_SELECT || mode == GL_FEEDBACK)) {
      FLUSH_VERTICES(ctx, 0, 0);
      sel_end(imp);
   }
   r = _mesa_RenderMode(mode);
   if (ctx->RenderMode == GL_SELECT && !imp->sel_on)
      sel_begin(imp);
   return r;
}

/* the name stack on the GE where Mesa's own changes it (no error) */
static bool
sel_name_op(struct gl_context *ctx)
{
   struct impact_context *imp = IMPACT_CONTEXT(ctx);

   if (!imp->sel_on || ctx->RenderMode != GL_SELECT)
      return false;
   FLUSH_VERTICES(ctx, 0, 0);
   sel_soft_hits(imp);
   impact_prim_close(imp);
   return true;
}

static void GLAPIENTRY
impact_InitNames(void)
{
   GET_CURRENT_CONTEXT(ctx);

   if (sel_name_op(ctx))
      impact_op0(&IMPACT_CONTEXT(ctx)->cmd, IMP_OP_INIT_NAMES);
   _mesa_InitNames();
}

static void GLAPIENTRY
impact_PushName(GLuint name)
{
   GET_CURRENT_CONTEXT(ctx);

   if (sel_name_op(ctx) && ctx->Select.NameStackDepth < MAX_NAME_STACK_DEPTH)
      impact_op1(&IMPACT_CONTEXT(ctx)->cmd, IMP_OP_PUSH_NAME, name);
   _mesa_PushName(name);
}

static void GLAPIENTRY
impact_LoadName(GLuint name)
{
   GET_CURRENT_CONTEXT(ctx);

   if (sel_name_op(ctx) && ctx->Select.NameStackDepth)
      impact_op1(&IMPACT_CONTEXT(ctx)->cmd, IMP_OP_LOAD_NAME, name);
   _mesa_LoadName(name);
}

static void GLAPIENTRY
impact_PopName(void)
{
   GET_CURRENT_CONTEXT(ctx);

   if (sel_name_op(ctx) && ctx->Select.NameStackDepth)
      impact_op0(&IMPACT_CONTEXT(ctx)->cmd, IMP_OP_POP_NAME);
   _mesa_PopName();
}

/* GE selection active: draws stay on the GE T&L path, fragments do not matter */
bool
impact_select_on(const struct impact_context *imp)
{
   return imp->sel_on && imp->glCtx.RenderMode == GL_SELECT;
}

/* glRenderMode is not compiled into lists: the save table calls it too */
void
impact_select_init(struct gl_context *ctx)
{
   SET_RenderMode(ctx->Exec, impact_RenderMode);
   if (ctx->Save)
      SET_RenderMode(ctx->Save, impact_RenderMode);
   SET_InitNames(ctx->Exec, impact_InitNames);
   SET_PushName(ctx->Exec, impact_PushName);
   SET_LoadName(ctx->Exec, impact_LoadName);
   SET_PopName(ctx->Exec, impact_PopName);
}

/* a context going away inside selection: its ERAM block back */
void
impact_select_fini(struct impact_context *imp)
{
   struct drm_impact_eram_free fr = { .ctx = imp->hw_ctx, .index = imp->sel_index };

   if (imp->sel_on) {
      drmIoctl(imp->screen->sPriv->fd, DRM_IOCTL_IMPACT_ERAM_FREE, &fr);
      imp->sel_on = false;
   }
}
