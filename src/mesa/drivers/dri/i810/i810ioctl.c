/*
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 */

#include <errno.h>
#include <string.h>

#include "main/glheader.h"
#include "main/mtypes.h"
#include "main/macros.h"
#include "main/framebuffer.h"
#include "main/image.h"
#include "main/state.h"
#include "main/stencil.h"
#include "main/fbobject.h"
#include "swrast/swrast.h"

#include "i810context.h"
#include "i810ioctl.h"
#include "i810state.h"

/* Share of the aperture referenced by one submission */
#define I810_BATCH_TT_PERCENT	70

static void
i810Submit( i810ContextPtr imesa )
{
   if (imesa->cmdbuf.used == 0)
      return;

   /* Every submission references the sync buffer, see i810Finish */
   if (imesa->sync_bo)
      i810_cmdbuf_add_bo(&imesa->cmdbuf, imesa->sync_bo, I810_SUBMIT_BO_READ);

   if (I810_DEBUG & DEBUG_IOCTL)
      fprintf(stderr, "%s: %u dwords, %u bos\n", __func__,
	      imesa->cmdbuf.used, imesa->cmdbuf.nr_bos);

   i810_cmdbuf_submit(&imesa->cmdbuf, imesa->i810Screen->driScrnPriv->fd);

   /* The kernel does not preserve hardware state across submissions. */
   imesa->dirty |= I810_UPLOAD_ALL;
}

/**
 * Make room for ndw dwords referencing the given buffers in the current
 * batch, submitting it first if it would exceed the limits.  Returns
 * GL_FALSE if the buffers can never be bound together.
 */
GLboolean
i810ReserveBatch( i810ContextPtr imesa, struct i810_bo *const *bos,
		  unsigned nr_bos, unsigned ndw )
{
   const uint64_t limit = imesa->i810Screen->tt_size *
			  I810_BATCH_TT_PERCENT / 100;
   struct i810_cmdbuf *cb = &imesa->cmdbuf;

   if (cb->bo_size + i810_cmdbuf_extra_size(cb, bos, nr_bos) > limit ||
       cb->used + ndw > I810_CMDBUF_FLUSH_DWORDS)
      i810Submit(imesa);

   return i810_cmdbuf_extra_size(cb, bos, nr_bos) <= limit;
}

/**
 * Turn the pending vertices into a vertex packet, preceded by any
 * state changes.
 */
void
i810FlushVertices( i810ContextPtr imesa )
{
   uint32_t *pkt;
   GLuint ndw = imesa->vert_used / 4;

   if (!ndw)
      return;

   imesa->vert_used = 0;

   if (!imesa->draw_rb || !imesa->draw_rb->bo)
      return;

   if (!i810EmitHwState(imesa, ndw + 2))
      return;

   pkt = i810_cmdbuf_packet(&imesa->cmdbuf, I810_PKT_VERTEX, ndw + 1);
   if (pkt) {
      pkt[0] = imesa->vert_prim;
      memcpy(pkt + 1, imesa->vert_buf, ndw * 4);
   }

   if (I810_DEBUG & DEBUG_SYNC)
      i810FlushCmdBuf(imesa);
}

/**
 * Flush everything queued so far to the kernel.
 */
void
i810FlushCmdBuf( i810ContextPtr imesa )
{
   FLUSH_BATCH(imesa);
   i810Submit(imesa);
}

/**
 * Submit at the end of a frame and wait for the previous frame, so the
 * application can not queue up an unbounded number of frames.
 */
void
i810FlushFrame( i810ContextPtr imesa )
{
   struct i810_bo **bo = &imesa->throttle_bo[imesa->frame & 1];
   struct i810_bo *prev = imesa->throttle_bo[(imesa->frame + 1) & 1];

   FLUSH_BATCH(imesa);

   if (imesa->cmdbuf.used) {
      if (!*bo)
	 *bo = i810_bo_create(&imesa->i810Screen->bom, 4096);
      if (*bo)
	 i810_cmdbuf_add_bo(&imesa->cmdbuf, *bo, I810_SUBMIT_BO_READ);
      i810Submit(imesa);
      imesa->frame++;
   }

   if (prev && !(I810_DEBUG & DEBUG_NOWAIT))
      i810_bo_wait(prev, 0);
}

/**
 * Prepare a renderbuffer for CPU access.
 */
void
i810WaitRenderbuffer( i810ContextPtr imesa, struct i810_renderbuffer *rb,
		      GLbitfield mode )
{
   if (!rb->bo)
      return;

   if (i810_cmdbuf_references(&imesa->cmdbuf, rb->bo) ||
       (imesa->vert_used && (rb == imesa->draw_rb || rb == imesa->depth_rb)))
      i810FlushCmdBuf(imesa);

   i810_bo_wait(rb->bo, (mode & GL_MAP_WRITE_BIT) ? 0 : I810_GEM_WAIT_READ);
}

/* Surfaces the blitter can address, see the kernel limits */
static GLboolean
i810BlitSurfaceOk( const struct i810_renderbuffer *rb )
{
   return rb->bo && (rb->cpp == 1 || rb->cpp == 2 || rb->cpp == 4) &&
	  rb->pitch && rb->pitch <= 8192 &&
	  rb->base.Base.Width * rb->cpp <= rb->pitch;
}

/**
 * Copy between two renderbuffers of the same format by the blitter.
 * Coordinates are buffer relative.
 */
GLboolean
i810Blit( i810ContextPtr imesa,
	  struct i810_renderbuffer *src, GLint srcx, GLint srcy,
	  struct i810_renderbuffer *dst, GLint dstx, GLint dsty,
	  GLsizei width, GLsizei height )
{
   struct drm_i810_pkt_blit *blit;
   struct i810_bo *bos[2] = { src->bo, dst->bo };

   if (!i810BlitSurfaceOk(src) || !i810BlitSurfaceOk(dst) ||
       src->cpp != dst->cpp)
      return GL_FALSE;

   FLUSH_BATCH(imesa);

   if (!i810ReserveBatch(imesa, bos, 2, 1 + sizeof(*blit) / 4))
      return GL_FALSE;

   blit = (struct drm_i810_pkt_blit *)
      i810_cmdbuf_packet(&imesa->cmdbuf, I810_PKT_BLIT, sizeof(*blit) / 4);
   if (!blit)
      return GL_FALSE;

   blit->src_bo = i810_cmdbuf_add_bo(&imesa->cmdbuf, src->bo,
				     I810_SUBMIT_BO_READ);
   blit->src_offset = 0;
   blit->src_pitch = src->pitch;
   blit->dst_bo = i810_cmdbuf_add_bo(&imesa->cmdbuf, dst->bo,
				     I810_SUBMIT_BO_WRITE);
   blit->dst_offset = 0;
   blit->dst_pitch = dst->pitch;
   blit->cpp = dst->cpp;
   blit->src_x = srcx;
   blit->src_y = srcy;
   blit->dst_x = dstx;
   blit->dst_y = dsty;
   blit->width = width;
   blit->height = height;
   return GL_TRUE;
}

static GLboolean
i810ClearBuffer( i810ContextPtr imesa, struct i810_renderbuffer *rb,
		 GLint x, GLint y, GLint w, GLint h, GLuint value )
{
   struct drm_i810_pkt_clear *clear;

   if (!rb->bo || rb->cpp != 2 || !rb->pitch ||
       rb->base.Base.Width * 2 > rb->pitch)
      return GL_FALSE;

   if (!i810ReserveBatch(imesa, &rb->bo, 1, 1 + sizeof(*clear) / 4))
      return GL_FALSE;

   clear = (struct drm_i810_pkt_clear *)
      i810_cmdbuf_packet(&imesa->cmdbuf, I810_PKT_CLEAR, sizeof(*clear) / 4);
   if (!clear)
      return GL_FALSE;

   clear->bo = i810_cmdbuf_add_bo(&imesa->cmdbuf, rb->bo,
				  I810_SUBMIT_BO_WRITE);
   clear->offset = 0;
   clear->pitch = rb->pitch;
   clear->x = x;
   clear->y = y;
   clear->width = w;
   clear->height = h;
   clear->value = value;
   return GL_TRUE;
}

/* ================================================================
 * Buffer clear
 */

static void
i810Clear( struct gl_context *ctx, GLbitfield mask )
{
   i810ContextPtr imesa = I810_CONTEXT( ctx );
   struct gl_framebuffer *fb = ctx->DrawBuffer;
   GLint cx, cy, cw, ch;
   GLuint i;

   i810PrepareRender( imesa );
   FLUSH_BATCH( imesa );

   if (!_mesa_is_winsys_fbo(fb) || (imesa->Fallback & I810_FALLBACK_DISABLE)) {
      _swrast_Clear( ctx, mask );
      return;
   }

   cx = fb->_Xmin;
   cy = fb->_Ymin;
   cw = fb->_Xmax - cx;
   ch = fb->_Ymax - cy;
   if (cw <= 0 || ch <= 0)
      return;

   /* Flip top to bottom */
   cy = fb->Height - cy - ch;

   /* The blitter writes all bits, only full color masks are done here */
   for (i = 0; i < fb->_NumColorDrawBuffers; i++) {
      gl_buffer_index idx = fb->_ColorDrawBufferIndexes[i];
      struct gl_renderbuffer *rb = fb->_ColorDrawBuffers[i];
      const GLfloat *c = ctx->Color.ClearColor.f;
      GLubyte ub[3];

      if (idx == BUFFER_NONE || !rb || !(mask & BITFIELD_BIT(idx)))
	 continue;

      if ((GET_COLORMASK(ctx->Color.ColorMask, i) & 0x7) != 0x7)
	 continue;

      UNCLAMPED_FLOAT_TO_UBYTE(ub[0], c[0]);
      UNCLAMPED_FLOAT_TO_UBYTE(ub[1], c[1]);
      UNCLAMPED_FLOAT_TO_UBYTE(ub[2], c[2]);

      if (i810ClearBuffer(imesa, i810_renderbuffer(rb), cx, cy, cw, ch,
			  PACK_COLOR_565(ub[0], ub[1], ub[2]))) {
	 mask &= ~BITFIELD_BIT(idx);
	 if (idx == BUFFER_FRONT_LEFT)
	    imesa->front_buffer_dirty = GL_TRUE;
      }
   }

   if ((mask & BUFFER_BIT_DEPTH) && imesa->depth_rb) {
      if (!ctx->Depth.Mask ||
	  i810ClearBuffer(imesa, imesa->depth_rb, cx, cy, cw, ch,
			  (GLuint) (ctx->Depth.Clear * 0xffff)))
	 mask &= ~BUFFER_BIT_DEPTH;
   }

   if (mask)
      _swrast_Clear( ctx, mask );
}

static void
i810Finish( struct gl_context *ctx )
{
   i810ContextPtr imesa = I810_CONTEXT(ctx);

   ctx->Driver.Flush(ctx, 0);

   if (imesa->sync_bo)
      i810_bo_wait(imesa->sync_bo, 0);
}

static void
i810Flush( struct gl_context *ctx, unsigned gallium_flush_flags )
{
   i810ContextPtr imesa = I810_CONTEXT(ctx);
   __DRIcontext *driContext = imesa->driContext;

   i810FlushCmdBuf( imesa );

   /* Teardown binds the context without a drawable */
   if (imesa->front_buffer_dirty && ctx->DrawBuffer &&
       _mesa_is_winsys_fbo(ctx->DrawBuffer)) {
      __DRIscreen *const screen = imesa->i810Screen->driScrnPriv;

      if (screen->dri2.loader && screen->dri2.loader->base.version >= 2 &&
	  screen->dri2.loader->flushFrontBuffer &&
	  driContext->driDrawablePriv &&
	  driContext->driDrawablePriv->loaderPrivate) {
	 /* The loader flushes this context again while copying, rendering
	  * to the front buffer sets the flag again
	  */
	 imesa->front_buffer_dirty = GL_FALSE;
	 (*screen->dri2.loader->flushFrontBuffer)(driContext->driDrawablePriv,
		       driContext->driDrawablePriv->loaderPrivate);
      }
   }
}

/**
 * CopyPixels with the blitter, without zoom, pixel transfer or per
 * fragment operations.
 */
static GLboolean
i810TryCopyPixels( struct gl_context *ctx, GLint srcx, GLint srcy,
		   GLsizei width, GLsizei height,
		   GLint dstx, GLint dsty, GLenum type )
{
   i810ContextPtr imesa = I810_CONTEXT(ctx);
   struct gl_framebuffer *fb = ctx->DrawBuffer;
   struct gl_framebuffer *read_fb = ctx->ReadBuffer;
   struct i810_renderbuffer *src, *dst;
   GLint orig_dstx, orig_dsty, orig_srcx, orig_srcy;

   if (type != GL_COLOR ||
       !_mesa_is_winsys_fbo(fb) || !_mesa_is_winsys_fbo(read_fb) ||
       fb->_NumColorDrawBuffers != 1 || !fb->_ColorDrawBuffers[0] ||
       !read_fb->_ColorReadBuffer ||
       ctx->_ImageTransferState ||
       ctx->Depth.Test || _mesa_stencil_is_enabled(ctx) ||
       ctx->Fog.Enabled || ctx->Texture._MaxEnabledTexImageUnit != -1 ||
       ctx->Color.AlphaEnabled || ctx->Color.BlendEnabled ||
       ctx->Color.ColorLogicOpEnabled ||
       (GET_COLORMASK(ctx->Color.ColorMask, 0) & 0x7) != 0x7 ||
       ctx->Pixel.ZoomX != 1.0F || ctx->Pixel.ZoomY != 1.0F)
      return GL_FALSE;

   dst = i810_renderbuffer(fb->_ColorDrawBuffers[0]);
   src = i810_renderbuffer(read_fb->_ColorReadBuffer);
   if (!src->bo || !dst->bo)
      return GL_FALSE;

   i810PrepareRender( imesa );
   _mesa_update_state( ctx );

   /* Clip to destination buffer. */
   orig_dstx = dstx;
   orig_dsty = dsty;
   if (!_mesa_clip_to_region(fb->_Xmin, fb->_Ymin, fb->_Xmax, fb->_Ymax,
			     &dstx, &dsty, &width, &height))
      return GL_TRUE;
   srcx += dstx - orig_dstx;
   srcy += dsty - orig_dsty;

   /* Clip to source buffer. */
   orig_srcx = srcx;
   orig_srcy = srcy;
   if (!_mesa_clip_to_region(0, 0, read_fb->Width, read_fb->Height,
			     &srcx, &srcy, &width, &height))
      return GL_TRUE;
   dstx += srcx - orig_srcx;
   dsty += srcy - orig_srcy;

   /* Window system buffers are stored top to bottom */
   if (!i810Blit( imesa, src, srcx, read_fb->Height - srcy - height,
		  dst, dstx, fb->Height - dsty - height, width, height ))
      return GL_FALSE;

   if (_mesa_is_front_buffer_drawing(fb))
      imesa->front_buffer_dirty = GL_TRUE;

   return GL_TRUE;
}

static void
i810CopyPixels( struct gl_context *ctx, GLint srcx, GLint srcy,
		GLsizei width, GLsizei height,
		GLint dstx, GLint dsty, GLenum type )
{
   if (!i810TryCopyPixels( ctx, srcx, srcy, width, height, dstx, dsty, type ))
      _swrast_CopyPixels( ctx, srcx, srcy, width, height, dstx, dsty, type );
}

void i810InitIoctlFuncs( struct dd_function_table *functions )
{
   functions->Clear = i810Clear;
   functions->Flush = i810Flush;
   functions->Finish = i810Finish;
   functions->CopyPixels = i810CopyPixels;
}
