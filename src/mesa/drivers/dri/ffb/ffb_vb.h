/* Copyright (C) 2026 René Rebe <rene@exactco.de> */

#ifndef _FFB_VB_H
#define _FFB_VB_H

#include "main/mtypes.h"
#include "main/macros.h"
#include "tnl/t_context.h"
#include "swrast/swrast.h"
#include "util/rounding.h"

#define FFB_IROUND(X)	((GLint) _mesa_lroundevenf(X))

#define __FFB_2_30_FIXED_SCALE		1073741824.0f
#define FFB_2_30_FLOAT_TO_FIXED(X)	\
	(FFB_IROUND((X) * fmesa->ffb_2_30_fixed_scale))
#define FFB_2_30_FIXED_TO_FLOAT(X)	\
	(((GLfloat)(X)) * fmesa->ffb_one_over_2_30_fixed_scale)

#define __FFB_16_16_FIXED_SCALE		65536.0f
#define FFB_16_16_FLOAT_TO_FIXED(X)	\
	(FFB_IROUND((X) * fmesa->ffb_16_16_fixed_scale))
#define FFB_16_16_FIXED_TO_FLOAT(X)	\
	(((GLfloat)(X)) * fmesa->ffb_one_over_16_16_fixed_scale)

#define FFB_Z_FROM_FLOAT(VAL)	  FFB_2_30_FLOAT_TO_FIXED(VAL)
#define FFB_Z_TO_FLOAT(VAL)	  FFB_2_30_FIXED_TO_FLOAT(VAL)
#define FFB_XY_FROM_FLOAT(VAL)	  FFB_16_16_FLOAT_TO_FIXED(VAL)
#define FFB_XY_TO_FLOAT(VAL)	  FFB_16_16_FIXED_TO_FLOAT(VAL)

#define FFB_UBYTE_FROM_COLOR(VAL) ((FFB_IROUND((VAL) * fmesa->ffb_ubyte_color_scale)))

/* Constant alpha blending keeps the blend color alpha in FG */
#define FFB_PACK_CONST_UBYTE_ARGB_COLOR(C) 		\
        ((fmesa->blend_const ? (fmesa->fg & 0xff000000) :	\
	  (FFB_UBYTE_FROM_COLOR(C.alpha) << 24)) |	\
         (FFB_UBYTE_FROM_COLOR(C.blue)  << 16) |	\
         (FFB_UBYTE_FROM_COLOR(C.green) <<  8) |	\
         (FFB_UBYTE_FROM_COLOR(C.red)   <<  0))

#define FFB_COLOR_FROM_FLOAT(VAL) FFB_2_30_FLOAT_TO_FIXED(VAL)

#define _FFB_NEW_VERTEX (_NEW_LIGHT)

extern void ffbDDSetupInit(void);
extern void ffbChooseVertexState(struct gl_context *);
extern void ffbInitVB( struct gl_context *ctx );
extern void ffbFreeVB( struct gl_context *ctx );

#endif /* !(_FFB_VB_H) */
