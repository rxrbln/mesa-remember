/* Copyright (C) 2026 René Rebe <rene@exactco.de> */

static inline void TAG(ffb_line)(struct gl_context *ctx, ffb_vertex *v0, 
				   ffb_vertex *v1 )
{
	ffbContextPtr fmesa = FFB_CONTEXT(ctx);
#if (IND & FFB_LINE_FLAT_BIT)
	const GLuint const_fg = FFB_PACK_CONST_UBYTE_ARGB_COLOR( v1->color[0] );
#endif
	FFB_DELAYED_VIEWPORT_VARS;

#ifdef FFB_LINE_TRACE
	fprintf(stderr, "FFB: ffb_line ["
#if (IND & FFB_LINE_FLAT_BIT)
		" FLAT"
#endif
#if (IND & FFB_LINE_ALPHA_BIT)
		" ALPHA"
#endif
		" ]\n");
#endif

	ffbPrimBegin(fmesa, 1 + 1 + 2 * 7);

#if (IND & FFB_LINE_FLAT_BIT)
	FFB_WRITE(fmesa, FG, const_fg);
#ifdef FFB_LINE_TRACE
	fprintf(stderr, "FFB: ffb_line confg_fg[%08x]\n", const_fg);
#endif
#endif

	/* Using DDLINE or AALINE, init the line pattern state. */
	FFB_WRITE(fmesa, LPAT, fmesa->lpat);

#if !(IND & FFB_LINE_FLAT_BIT)
#if (IND & FFB_LINE_ALPHA_BIT)
	FFB_WRITE(fmesa, ALPHA, FFB_GET_ALPHA(v0));
#endif
	FFB_WRITE(fmesa, RED, FFB_GET_RED(v0));
	FFB_WRITE(fmesa, GREEN, FFB_GET_GREEN(v0));
	FFB_WRITE(fmesa, BLUE, FFB_GET_BLUE(v0));
#endif
	FFB_WRITE(fmesa, Z, FFB_GET_Z(v0));
	FFB_WRITE(fmesa, RYF, FFB_GET_Y(v0));
	FFB_WRITE(fmesa, RXF, FFB_GET_X(v0));

#if !(IND & FFB_LINE_FLAT_BIT)
#if (IND & FFB_LINE_ALPHA_BIT)
	FFB_WRITE(fmesa, ALPHA, FFB_GET_ALPHA(v1));
#endif
	FFB_WRITE(fmesa, RED, FFB_GET_RED(v1));
	FFB_WRITE(fmesa, GREEN, FFB_GET_GREEN(v1));
	FFB_WRITE(fmesa, BLUE, FFB_GET_BLUE(v1));
#endif
	FFB_WRITE(fmesa, Z, FFB_GET_Z(v1));
	FFB_WRITE(fmesa, Y, FFB_GET_Y(v1));
	FFB_WRITE(fmesa, X, FFB_GET_X(v1));
}

static void TAG(init)(void)
{
	ffb_line_tab[IND] = TAG(ffb_line);
}

#undef IND
#undef TAG
