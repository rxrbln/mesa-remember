/* Copyright (C) 2026 René Rebe <rene@exactco.de> */

static inline void TAG(ffb_draw_point)(struct gl_context *ctx, ffb_vertex *tmp )
{
	ffbContextPtr fmesa = FFB_CONTEXT(ctx);
	FFB_DELAYED_VIEWPORT_VARS;

#ifdef FFB_POINT_TRACE
	fprintf(stderr, "FFB: ffb_point ["
#if (IND & FFB_POINT_AA_BIT)
		"AA"
#endif
		"] X(%f) Y(%f) Z(%f)\n",
		tmp->x, tmp->y, tmp->z);
#endif

	ffbPrimBegin(fmesa, 4);

#if (IND & FFB_POINT_AA_BIT)
	FFB_WRITE(fmesa, FG, FFB_PACK_CONST_UBYTE_ARGB_COLOR( tmp->color[0] ));
	FFB_WRITE(fmesa, Z, FFB_GET_Z(tmp));
	FFB_WRITE(fmesa, Y, FFB_GET_Y(tmp) + 0x8000 /* FIX ME */);
	FFB_WRITE(fmesa, X, FFB_GET_X(tmp) + 0x8000 /* FIX ME */);
#else
	{
		unsigned int const_fg, const_z, h, w;

		const_fg = FFB_PACK_CONST_UBYTE_ARGB_COLOR( tmp->color[0] );
		/* 2.30 fixed point to the 28 bit Z buffer value */
		const_z = MIN2((GLuint) FFB_GET_Z(tmp) >> 2, 0x0fffffff);
		h = FFB_GET_Y(tmp) >> 16;
		w = FFB_GET_X(tmp) >> 16;
#ifdef FFB_POINT_TRACE
		fprintf(stderr, "FFB: ffb_point fg(%08x) z(%08x) h(%08x) w(%08x)\n",
			const_fg, const_z, h, w);
#endif
		FFB_WRITE(fmesa, FG, const_fg);
		FFB_WRITE(fmesa, CONSTZ, const_z);
		FFB_WRITE(fmesa, BH, h);
		FFB_WRITE(fmesa, BW, w);
	}
#endif
}

static void TAG(init)(void)
{
	ffb_point_tab[IND] = TAG(ffb_draw_point);
}

#undef IND
#undef TAG
