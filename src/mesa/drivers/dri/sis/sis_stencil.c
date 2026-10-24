/**************************************************************************

Copyright 2000 Silicon Integrated Systems Corp, Inc., HsinChu, Taiwan.
Copyright 2003 Eric Anholt
Copyright 2026 René Rebe <rene@exactco.de>
All Rights Reserved.

Permission is hereby granted, free of charge, to any person obtaining a
copy of this software and associated documentation files (the "Software"),
to deal in the Software without restriction, including without limitation
on the rights to use, copy, modify, merge, publish, distribute, sub
license, and/or sell copies of the Software, and to permit persons to whom
the Software is furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice (including the next
paragraph) shall be included in all copies or substantial portions of the
Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NON-INFRINGEMENT. IN NO EVENT SHALL
ERIC ANHOLT OR SILICON INTEGRATED SYSTEMS CORP BE LIABLE FOR ANY CLAIM,
DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR
OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE
USE OR OTHER DEALINGS IN THE SOFTWARE.

**************************************************************************/

/*
 * Authors:
 *   Sung-Ching Lin <sclin@sis.com.tw>
 *   Eric Anholt <anholt@FreeBSD.org>
 */

#include "sis_context.h"
#include "sis_state.h"

#include "main/stencil.h"

static GLuint
sis_stencil_func( GLenum func )
{
   switch (func) {
   case GL_NEVER:    return SiS_STENCIL_NEVER;
   case GL_LESS:     return SiS_STENCIL_LESS;
   case GL_EQUAL:    return SiS_STENCIL_EQUAL;
   case GL_LEQUAL:   return SiS_STENCIL_LEQUAL;
   case GL_GREATER:  return SiS_STENCIL_GREATER;
   case GL_NOTEQUAL: return SiS_STENCIL_NOTEQUAL;
   case GL_GEQUAL:   return SiS_STENCIL_GEQUAL;
   default:          return SiS_STENCIL_ALWAYS;
   }
}

/* The operation codes share one encoding at shifts 20, 16 and 12 */
static GLuint
sis_stencil_op( GLenum op )
{
   switch (op) {
   case GL_ZERO:      return SiS_SFAIL_ZERO >> 20;
   case GL_REPLACE:   return SiS_SFAIL_REPLACE >> 20;
   case GL_INVERT:    return SiS_SFAIL_INVERT >> 20;
   case GL_INCR:      return SiS_SFAIL_INCR >> 20;
   case GL_DECR:      return SiS_SFAIL_DECR >> 20;
   case GL_INCR_WRAP: return SiS_SFAIL_INCR_WRAP >> 20;
   case GL_DECR_WRAP: return SiS_SFAIL_DECR_WRAP >> 20;
   default:           return SiS_SFAIL_KEEP >> 20;
   }
}

/* Front face stencil state, the hardware has no two sided stencil */
void
sisUpdateStencil( struct gl_context *ctx )
{
   sisContextPtr smesa = SIS_CONTEXT(ctx);
   __GLSiSHardware *hw = &smesa->hw;

   hw->hwStSetting = STENCIL_FORMAT_8 |
		     ((_mesa_get_stencil_ref(ctx, 0) & 0xff) << 8) |
		     (ctx->Stencil.ValueMask[0] & 0xff) |
		     sis_stencil_func( ctx->Stencil.Function[0] );

   hw->hwStSetting2 = (sis_stencil_op( ctx->Stencil.FailFunc[0] ) << 20) |
		      (sis_stencil_op( ctx->Stencil.ZFailFunc[0] ) << 16) |
		      (sis_stencil_op( ctx->Stencil.ZPassFunc[0] ) << 12) |
		      ((ctx->Stencil.WriteMask[0] & 0xff) << 24);
}
