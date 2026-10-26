/* 
 *
 * GLX Hardware Device Driver for Sun Creator/Creator3D
 * Copyright (C) 2001 David S. Miller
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
 *
 *
 *    David S. Miller <davem@redhat.com>
 */

#include "main/mtypes.h"
#include "main/macros.h"
#include "main/framebuffer.h"
#include "main/fbobject.h"
#include "swrast/swrast.h"

#include "ffb_context.h"
#include "ffb_state.h"
#include "ffb_tris.h"
#include "ffb_bitmap.h"

/* Compute ceiling of integer quotient of A divided by B: */
#define CEILING( A, B )  ( (A) % (B) == 0 ? (A)/(B) : (A)/(B)+1 )

#undef FFB_BITMAP_TRACE

/* Bitmaps are drawn with the font registers in screen coordinates */
void
ffbDDBitmap(struct gl_context *ctx, GLint px, GLint py,
	    GLsizei width, GLsizei height,
	    const struct gl_pixelstore_attrib *unpack,
	    const GLubyte *bitmap)
{
	ffbContextPtr fmesa = FFB_CONTEXT(ctx);
	struct gl_framebuffer *fb = ctx->DrawBuffer;
	unsigned int ppc, pixel;
	GLint row, col, row_stride;
	const GLubyte *src;
	GLubyte c[4];
	int i;

	ffbPrepareRender(fmesa);

	if (fmesa->bad_fragment_attrs != 0 || !_mesa_is_winsys_fbo(fb) ||
	    unpack->BufferObj || width <= 0 || height <= 0) {
		_swrast_Bitmap(ctx, px, py, width, height, unpack, bitmap);
		return;
	}

	for (i = 0; i < 4; i++)
		UNCLAMPED_FLOAT_TO_UBYTE(c[i], ctx->Current.RasterColor[i]);
	pixel = (c[0] << 0) | (c[1] << 8) | (c[2] << 16) | (c[3] << 24);

#ifdef FFB_BITMAP_TRACE
	fprintf(stderr, "ffb_bitmap: ppc(%08x) fbc(%08x) cmp(%08x) pixel(%08x)\n",
		fmesa->ppc, fmesa->fbc, fmesa->cmp, pixel);
#endif

	ffbPrimBegin(fmesa, 4 + height * (1 + 2 * CEILING(width, 32)));

	ppc = fmesa->ppc;
	FFB_WRITE(fmesa, PPC, ((ppc &
		     ~(FFB_PPC_TBE_MASK | FFB_PPC_ZS_MASK | FFB_PPC_CS_MASK | FFB_PPC_XS_MASK))
		    | (FFB_PPC_TBE_TRANSPARENT | FFB_PPC_ZS_CONST | FFB_PPC_CS_CONST |
		       ((ctx->Color.BlendEnabled & 1) ? FFB_PPC_XS_CONST : FFB_PPC_XS_WID))));
	FFB_WRITE(fmesa, CONSTZ, ((GLuint) (CLAMP(ctx->Current.RasterPos[2], 0.0f, 1.0f) * 0x0fffffff)));
	FFB_WRITE(fmesa, FG, pixel);
	FFB_WRITE(fmesa, FONTINC, (0 << 16) | 32);

	row_stride = (unpack->Alignment * CEILING(width, 8 * unpack->Alignment));
	src = (const GLubyte *) (bitmap +
				 (unpack->SkipRows * row_stride) +
				 (unpack->SkipPixels / 8));
	for (row = 0; row < height; row++, src += row_stride) {
		const GLubyte *row_src = src;
		GLint base_x, base_y;

		base_x = fmesa->draw_x + px;
		base_y = fmesa->draw_y + ((GLint) fb->Height - 1 - (py + row));
		if (base_x < 0 || base_y < 0)
			continue;

		FFB_WRITE(fmesa, FONTXY, (base_y << 16) | base_x);

		for (col = 0; col < width; col += 32, row_src += 4) {
			GLint bitnum, font_w = (width - col);
			GLuint font_data = 0;

			if (font_w > 32)
				font_w = 32;

			/* Only the bytes of this row are valid */
			if (unpack->LsbFirst == GL_TRUE) {
				for (bitnum = 0; bitnum < font_w; bitnum++) {
					const GLubyte val = row_src[bitnum >> 3];

					if (val & (1 << (bitnum & (8 - 1))))
						font_data |= (1u << (31 - bitnum));
				}
			} else {
				for (bitnum = 0; bitnum < font_w; bitnum += 8)
					font_data |= ((GLuint) row_src[bitnum >> 3]) <<
						     (24 - bitnum);
			}

			FFB_WRITE(fmesa, FONTW, font_w);
			FFB_WRITE(fmesa, FONT, font_data);
		}
	}

	/* The PPC is restored with the next state update */
	FFB_MAKE_DIRTY(fmesa, FFB_STATE_PPC | FFB_STATE_FG);

	if (_mesa_is_front_buffer_drawing(fb))
		fmesa->front_buffer_dirty = GL_TRUE;
}
