/**************************************************************************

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
ERIC ANHOLT BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN
AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN
CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.

**************************************************************************/

/*
 * Authors:
 *    Eric Anholt <anholt@FreeBSD.org>
 */

#ifndef __SIS_STATE_H__
#define __SIS_STATE_H__

#include "sis_context.h"

extern void sisUpdateFog( struct gl_context *ctx );
extern void sisUpdateStencil( struct gl_context *ctx );
extern void sisUpdateDepthMask( struct gl_context *ctx );

extern void sisDDInitState( sisContextPtr smesa );
extern void sisDDInitStateFuncs( struct gl_context *ctx );
extern void sisUpdateClipping( struct gl_context *ctx );
extern void sisCalcViewport( struct gl_context *ctx );
extern void sisUpdateDrawBuffer( struct gl_context *ctx );
extern void sisValidateState( struct gl_context *ctx );
extern const GLuint sis_rop[16];
extern void sis6326UpdateHWState( struct gl_context *ctx );
extern void sis6326SetupContextPacket( sisContextPtr smesa,
				       struct drm_sis_pkt_context_6326 *c );
extern void sisSetupContextPacket( sisContextPtr smesa,
                                   struct drm_sis_pkt_context *c );
extern GLboolean sisEmitHwState( sisContextPtr smesa, unsigned ndw );

#endif
