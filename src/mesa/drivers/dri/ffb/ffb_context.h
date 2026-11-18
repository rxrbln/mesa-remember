/*
 * Copyright (C) 2000, 2001 David S. Miller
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
 */

#ifndef _FFB_CONTEXT_H
#define _FFB_CONTEXT_H

#include "dri_util.h"
#include "main/mtypes.h"

#include "ffb_xmesa.h"
#include "ffb_cmdbuf.h"

typedef struct {
	GLfloat	alpha;
	GLfloat	red;
	GLfloat	green;
	GLfloat	blue;
} ffb_color;

#define FFB_GET_ALPHA(VTX)	\
	FFB_COLOR_FROM_FLOAT((VTX)->color[0].alpha)
#define FFB_GET_RED(VTX)	\
	FFB_COLOR_FROM_FLOAT((VTX)->color[0].red)
#define FFB_GET_GREEN(VTX)	\
	FFB_COLOR_FROM_FLOAT((VTX)->color[0].green)
#define FFB_GET_BLUE(VTX)	\
	FFB_COLOR_FROM_FLOAT((VTX)->color[0].blue)

typedef struct {
	GLfloat x, y, z;
	ffb_color	color[2];
} ffb_vertex;

#define FFB_DELAYED_VIEWPORT_VARS				\
	GLfloat		VP_SX = fmesa->hw_viewport[MAT_SX];	\
	GLfloat		VP_TX = fmesa->hw_viewport[MAT_TX];	\
	GLfloat		VP_SY = fmesa->hw_viewport[MAT_SY];	\
	GLfloat		VP_TY = fmesa->hw_viewport[MAT_TY];	\
	GLfloat		VP_SZ = fmesa->hw_viewport[MAT_SZ];	\
	GLfloat		VP_TZ = fmesa->hw_viewport[MAT_TZ];	\
	(void) VP_SX; (void) VP_SY; (void) VP_SZ; 		\
	(void) VP_TX; (void) VP_TY; (void) VP_TZ

#define FFB_GET_Z(VTX)			\
	FFB_Z_FROM_FLOAT(VP_SZ * (VTX)->z + VP_TZ)
#define FFB_GET_Y(VTX)			\
	FFB_XY_FROM_FLOAT(VP_SY * (VTX)->y + VP_TY)
#define FFB_GET_X(VTX)			\
	FFB_XY_FROM_FLOAT(VP_SX * (VTX)->x + VP_TX)

typedef void (*ffb_point_func)(struct gl_context *, ffb_vertex *);
typedef void (*ffb_line_func)(struct gl_context *, ffb_vertex *, ffb_vertex *);
typedef void (*ffb_tri_func)(struct gl_context *, ffb_vertex *, ffb_vertex *,
			     ffb_vertex *);
typedef void (*ffb_quad_func)(struct gl_context *, ffb_vertex *, ffb_vertex *,
			      ffb_vertex *, ffb_vertex *);

struct ffb_renderbuffer;

struct afb_pending;

typedef struct ffb_context_t {
	struct gl_context	glCtx;		/* first: FFB_CONTEXT casts */
	driOptionCache		optionCache;	/* drirc options of the context */
	__DRIcontext		*driContext;
	ffbScreenPrivate	*ffbScreen;

	/* Kernel context, it keeps our register state between submits */
	uint32_t		kctx;
	struct ffb_cmdbuf	cmdbuf;
	GLboolean		bind_dirty;

	/* Bound render targets: color views 0 and 1, depth view */
	struct ffb_renderbuffer	*color_rb[2];
	struct ffb_renderbuffer	*depth_rb;
	struct ffb_renderbuffer	*stencil_rb;	/* Y of the depth view */
	GLboolean		front_buffer_dirty;

	/* the imaging subset on the host as Sun's library (dri_imaging) */
	GLboolean		imaging;

	/* Software rendering state, see ffb_span.c */
	GLboolean		sw_active;
	GLboolean		have_shadows;
	GLboolean		sw_used;	/* software rendering this frame */
	GLuint			hw_gen;		/* hardware primitive batches begun */

	/* Screen position of the drawable, from its views */
	GLint			draw_x, draw_y;

	/* Viewport matrix. */
	GLfloat			hw_viewport[16];
#define SUBPIXEL_X (-0.5F)
#define SUBPIXEL_Y (-0.5F + 0.125)

	/* Vertices in driver format. */
	ffb_vertex              *verts;

	/* Rasterization functions. */
	ffb_point_func draw_point;
	ffb_line_func draw_line;
	ffb_tri_func draw_tri;
	ffb_quad_func draw_quad;

	GLenum raster_primitive;
	GLenum render_primitive;

	GLfloat backface_sign;
	GLfloat depth_scale;

	GLfloat	ffb_2_30_fixed_scale;
	GLfloat	ffb_one_over_2_30_fixed_scale;
	GLfloat ffb_16_16_fixed_scale;
	GLfloat ffb_one_over_16_16_fixed_scale;
	GLfloat ffb_ubyte_color_scale;
	GLfloat ffb_zero;

	/* Debugging knobs. */
	GLboolean debugFallbacks;

	/* This records state bits when a per-fragment attribute has
	 * been set which prevents us from rendering in hardware.
	 *
	 * As attributes change, some of these bits may clear as
	 * we move back within the chips capabilities.  If they
	 * all clear, we return to full hw rendering.
	 */
	unsigned int		bad_fragment_attrs;
#define FFB_BADATTR_FOG		0x00000001	/* Fog not done by the depth cue */
#define FFB_BADATTR_BLENDFUNC	0x00000002	/* Any non-const func based upon dst alpha */
#define FFB_BADATTR_BLENDROP	0x00000004	/* Blend enabled and LogicOP != GL_COPY */
#define FFB_BADATTR_BLENDEQN	0x00000008	/* Blend equation other than ADD */
#define FFB_BADATTR_STENCIL	0x00000010	/* Stencil enabled, done in software */
#define FFB_BADATTR_TEXTURE	0x00000020	/* Texture enabled */
#define FFB_BADATTR_SWONLY	0x00000040	/* Environment var set */
#define FFB_BADATTR_DRAWBUFFER	0x00000080	/* No hardware render target */
#define FFB_BADATTR_SPECULAR	0x00000100	/* Separate specular or color sum */
#define FFB_BADATTR_STICKY	0x00000200	/* Frames that need software */

	unsigned int		state_dirty;
#define FFB_STATE_FBC		0x00000001
#define FFB_STATE_PPC		0x00000002
#define FFB_STATE_DRAWOP	0x00000004
#define FFB_STATE_ROP		0x00000008
#define FFB_STATE_LPAT		0x00000010
#define FFB_STATE_PMASK		0x00000020
#define FFB_STATE_YPMASK	0x00000080
#define FFB_STATE_ZPMASK	0x00000100
#define FFB_STATE_XCLIP		0x00000200
#define FFB_STATE_CMP		0x00000400
#define FFB_STATE_MAGNAB	0x00001000
#define FFB_STATE_MATCHC	0x00002000
#define FFB_STATE_MAGNC		0x00004000
#define FFB_STATE_DCUE		0x00008000
#define FFB_STATE_BLEND		0x00010000
#define FFB_STATE_CLIP		0x00020000
#define FFB_STATE_APAT		0x00080000
#define FFB_STATE_STENCIL	0x00100000
#define FFB_STATE_FG		0x00200000
#define FFB_STATE_ALL		0x003fffff

#define FFB_MAKE_DIRTY(FMESA, STATE_MASK)		\
do {	(FMESA)->state_dirty |= (STATE_MASK);		\
} while (0)

	/* General hw reg state. */
	unsigned int		fbc;
	unsigned int		ppc;
	unsigned int		drawop;
	unsigned int		rop;

	unsigned int		lpat;
#define FFB_LPAT_BAD		0xffffffff

	unsigned int		pmask;
	unsigned int		ypmask;
	unsigned int		zpmask;
	unsigned int		xclip;
	unsigned int		cmp;
	unsigned int		magnab;
	unsigned int		matchc;
	unsigned int		magnc;

	/* Stencil hw reg state, FFB_CAP_STENCIL */
	unsigned int		stencil;
	unsigned int		stencilctl;
	unsigned int		consty;

	/* Depth cue unit hw reg state. */
	unsigned int		dcss;	/* All FFB		*/
	unsigned int		dcsf;	/* All FFB		*/
	unsigned int		dcsb;	/* All FFB		*/
	unsigned int		dczf;	/* All FFB		*/
	unsigned int		dczb;	/* All FFB		*/
	unsigned int		dcss1;	/* >=FFB2 only		*/
	unsigned int		dcss2;	/* >=FFB2 only		*/
	unsigned int		dcss3;	/* >=FFB2 only		*/
	unsigned int		dcs2;	/* >=FFB2 only		*/
	unsigned int		dcs3;	/* >=FFB2 only		*/
	unsigned int		dcs4;	/* >=FFB2 only		*/
	unsigned int		dcd2;	/* >=FFB2 only		*/
	unsigned int		dcd3;	/* >=FFB2 only		*/
	unsigned int		dcd4;	/* >=FFB2 only		*/

	/* Blend unit hw reg state, constant alpha in FG on the Elite3D */
	unsigned int		fg;
	GLboolean		blend_const;
	unsigned int		blendc;
	unsigned int		blendc1;
	unsigned int		blendc2;

	/* ViewPort clipping hw reg state. */
	unsigned int		vclipmin;
	unsigned int		vclipmax;
	unsigned int		vclipzmin;
	unsigned int		vclipzmax;
	struct {
		unsigned int	min;
		unsigned int	max;
	} aux_clips[4];

	/* Area pattern (used for polygon stipples). */
	unsigned int		pattern[32];

	/* Elite3D geometry engine, see ffb_afb.c */
	struct {
		GLboolean	tcl;
		GLboolean	tex32;
		int		lod_bias;	/* base level bias, minified triangles */
		GLboolean	lod_exact;	/* GL's levels for affine triangles */
		GLboolean	pyramid;	/* coarser levels in the tiles */
		GLboolean	batch;		/* merge textured draws */
		GLboolean	strip;		/* textured pieces as strips */
		uint8_t		*strip_mode;	/* per piece of a tile, see afb_emit_pass */
		unsigned	strip_cap;
		void		*sort_tmp;	/* piece key radix sort scratch */
		unsigned	sort_cap;
		struct afb_pending *pend;
		GLuint		dirty;
		int		fmt;
		uint32_t	raster, shade;
		uint32_t	fg_alpha;
	} afb;

	unsigned int		setupindex;
	unsigned int		setupnewinputs;
	unsigned int		new_gl_state;
} ffbContextRec, *ffbContextPtr;

#define FFB_CONTEXT(ctx)	((ffbContextPtr)(ctx))

/* Queue a register write, written to the FBC by the kernel */
#define FFB_WRITE(fmesa, REG, val) \
	ffb_cmdbuf_reg(&(fmesa)->cmdbuf, FFB_REG_##REG, (val))

/* We want the depth values written during software rendering
 * to match what the hardware is going to put there when we
 * hw render.
 *
 * The Z buffer is 28 bits deep.  Smooth shaded primitives
 * specify a 2:30 signed fixed point Z value in the range 0.0
 * to 1.0 inclusive.
 *
 * So for example, when hw rendering, the largest Z value of
 * 1.0 would produce a value of 0x0fffffff in the actual Z
 * buffer, which is the maximum value.
 *
 * Mesa's depth type is a 32-bit uint, so we use the following macro
 * to convert to/from FFB hw Z values.  Note we also have to clear
 * out the top bits as that is where the Y (stencil) buffer is stored
 * and during hw Z buffer reads it is always there. (During writes
 * we tell the hw to discard those top 4 bits).
 */
#define Z_TO_MESA(VAL)		((GLuint)(((VAL) & 0x0fffffff) << (32 - 28)))
#define Z_FROM_MESA(VAL)	(((GLuint)((GLdouble)(VAL))) >> (32 - 28))

extern void ffbFlushCmdBuf(ffbContextPtr fmesa);
extern void ffbPrimBegin(ffbContextPtr fmesa, unsigned nwrites);

#endif /* !(_FFB_CONTEXT_H) */
