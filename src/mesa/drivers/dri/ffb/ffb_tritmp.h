/* Copyright (C) 2026 René Rebe <rene@exactco.de> */

static void TAG(ffb_triangle)( struct gl_context *ctx, 	
			       ffb_vertex *v0,
			       ffb_vertex *v1,
			       ffb_vertex *v2 )
{
	ffbContextPtr fmesa = FFB_CONTEXT(ctx);
#if (IND & FFB_TRI_FLAT_BIT)
	GLuint const_fg;
#endif
	FFB_DELAYED_VIEWPORT_VARS;

#ifdef TRI_DEBUG
	fprintf(stderr, "FFB: ffb_triangle ["
#if (IND & FFB_TRI_CULL_BIT)
		" CULL"
#endif
#if (IND & FFB_TRI_FLAT_BIT)
		" FLAT"
#endif
#if (IND & FFB_TRI_ALPHA_BIT)
		" ALPHA"
#endif
		" ]\n");
#endif

#if (IND & FFB_TRI_CULL_BIT)
	{	/* NOTE: These are not viewport transformed yet. */
		GLfloat ex = v1->x - v0->x;
		GLfloat ey = v1->y - v0->y;
		GLfloat fx = v2->x - v0->x;
		GLfloat fy = v2->y - v0->y;
		GLfloat c = ex*fy-ey*fx;

		/* Culled... */
		if (c * fmesa->backface_sign > fmesa->ffb_zero)
			return;
	}
#endif

#if (IND & FFB_TRI_FLAT_BIT)
	const_fg = FFB_PACK_CONST_UBYTE_ARGB_COLOR( v2->color[0] );
#ifdef TRI_DEBUG
	fprintf(stderr, "FFB_tri: const_fg %08x (B[%f] G[%f] R[%f])\n",
		const_fg,
		FFB_2_30_FIXED_TO_FLOAT(v2->color[0].blue),
		FFB_2_30_FIXED_TO_FLOAT(v2->color[0].green),
		FFB_2_30_FIXED_TO_FLOAT(v2->color[0].red));
#endif
#endif

	ffbPrimBegin(fmesa, 1 + 3 * 7);

#if (IND & FFB_TRI_FLAT_BIT)
	FFB_WRITE(fmesa, FG, const_fg);
#endif

	FFB_DUMP_VERTEX(v0);
#if !(IND & FFB_TRI_FLAT_BIT)
#if (IND & FFB_TRI_ALPHA_BIT)
	FFB_WRITE(fmesa, ALPHA, FFB_GET_ALPHA(v0));
#endif
	FFB_WRITE(fmesa, RED, FFB_GET_RED(v0));
	FFB_WRITE(fmesa, GREEN, FFB_GET_GREEN(v0));
	FFB_WRITE(fmesa, BLUE, FFB_GET_BLUE(v0));
#endif
	FFB_WRITE(fmesa, Z, FFB_GET_Z(v0));
	FFB_WRITE(fmesa, RYF, FFB_GET_Y(v0));
	FFB_WRITE(fmesa, RXF, FFB_GET_X(v0));

	FFB_DUMP_VERTEX(v1);
#if !(IND & FFB_TRI_FLAT_BIT)
#if (IND & FFB_TRI_ALPHA_BIT)
	FFB_WRITE(fmesa, ALPHA, FFB_GET_ALPHA(v1));
#endif
	FFB_WRITE(fmesa, RED, FFB_GET_RED(v1));
	FFB_WRITE(fmesa, GREEN, FFB_GET_GREEN(v1));
	FFB_WRITE(fmesa, BLUE, FFB_GET_BLUE(v1));
#endif
	FFB_WRITE(fmesa, Z, FFB_GET_Z(v1));
	FFB_WRITE(fmesa, Y, FFB_GET_Y(v1));
	FFB_WRITE(fmesa, X, FFB_GET_X(v1));

	FFB_DUMP_VERTEX(v2);
#if !(IND & FFB_TRI_FLAT_BIT)
#if (IND & FFB_TRI_ALPHA_BIT)
	FFB_WRITE(fmesa, ALPHA, FFB_GET_ALPHA(v2));
#endif
	FFB_WRITE(fmesa, RED, FFB_GET_RED(v2));
	FFB_WRITE(fmesa, GREEN, FFB_GET_GREEN(v2));
	FFB_WRITE(fmesa, BLUE, FFB_GET_BLUE(v2));
#endif
	FFB_WRITE(fmesa, Z, FFB_GET_Z(v2));
	FFB_WRITE(fmesa, Y, FFB_GET_Y(v2));
	FFB_WRITE(fmesa, X, FFB_GET_X(v2));

}

static void TAG(ffb_quad)(struct gl_context *ctx, 			      
			  ffb_vertex *v0,
			  ffb_vertex *v1,
			  ffb_vertex *v2,
			  ffb_vertex *v3 )
{
	ffbContextPtr fmesa = FFB_CONTEXT(ctx);
#if (IND & FFB_TRI_FLAT_BIT)
	GLuint const_fg;
#endif
	FFB_DELAYED_VIEWPORT_VARS;

#ifdef TRI_DEBUG
	fprintf(stderr, "FFB: ffb_quad ["
#if (IND & FFB_TRI_CULL_BIT)
		" CULL"
#endif
#if (IND & FFB_TRI_FLAT_BIT)
		" FLAT"
#endif
#if (IND & FFB_TRI_ALPHA_BIT)
		" ALPHA"
#endif
		" ]\n");
#endif /* TRI_DEBUG */

#if (IND & FFB_TRI_CULL_BIT)
	{	/* NOTE: These are not viewport transformed yet. */
		GLfloat ex = v2->x - v0->x;
		GLfloat ey = v2->y - v0->y;
		GLfloat fx = v3->x - v1->x;
		GLfloat fy = v3->y - v1->y;
		GLfloat c = ex*fy-ey*fx;

		/* Culled... */
		if (c * fmesa->backface_sign > fmesa->ffb_zero)
			return;
	}
#endif

#if (IND & FFB_TRI_FLAT_BIT)
	const_fg = FFB_PACK_CONST_UBYTE_ARGB_COLOR( v3->color[0] );
#ifdef TRI_DEBUG
	fprintf(stderr, "FFB_quad: const_fg %08x (B[%f] G[%f] R[%f])\n",
		const_fg,
		FFB_2_30_FIXED_TO_FLOAT(v3->color[0].blue),
		FFB_2_30_FIXED_TO_FLOAT(v3->color[0].green),
		FFB_2_30_FIXED_TO_FLOAT(v3->color[0].red));
#endif
#endif

	ffbPrimBegin(fmesa, 1 + 4 * 7);

#if (IND & FFB_TRI_FLAT_BIT)
	FFB_WRITE(fmesa, FG, const_fg);
#endif

	FFB_DUMP_VERTEX(v0);
#if !(IND & FFB_TRI_FLAT_BIT)
#if (IND & FFB_TRI_ALPHA_BIT)
	FFB_WRITE(fmesa, ALPHA, FFB_GET_ALPHA(v0));
#endif
	FFB_WRITE(fmesa, RED, FFB_GET_RED(v0));
	FFB_WRITE(fmesa, GREEN, FFB_GET_GREEN(v0));
	FFB_WRITE(fmesa, BLUE, FFB_GET_BLUE(v0));
#endif
	FFB_WRITE(fmesa, Z, FFB_GET_Z(v0));
	FFB_WRITE(fmesa, RYF, FFB_GET_Y(v0));
	FFB_WRITE(fmesa, RXF, FFB_GET_X(v0));

	FFB_DUMP_VERTEX(v1);
#if !(IND & FFB_TRI_FLAT_BIT)
#if (IND & FFB_TRI_ALPHA_BIT)
	FFB_WRITE(fmesa, ALPHA, FFB_GET_ALPHA(v1));
#endif
	FFB_WRITE(fmesa, RED, FFB_GET_RED(v1));
	FFB_WRITE(fmesa, GREEN, FFB_GET_GREEN(v1));
	FFB_WRITE(fmesa, BLUE, FFB_GET_BLUE(v1));
#endif
	FFB_WRITE(fmesa, Z, FFB_GET_Z(v1));
	FFB_WRITE(fmesa, Y, FFB_GET_Y(v1));
	FFB_WRITE(fmesa, X, FFB_GET_X(v1));

	FFB_DUMP_VERTEX(v2);
#if !(IND & FFB_TRI_FLAT_BIT)
#if (IND & FFB_TRI_ALPHA_BIT)
	FFB_WRITE(fmesa, ALPHA, FFB_GET_ALPHA(v2));
#endif
	FFB_WRITE(fmesa, RED, FFB_GET_RED(v2));
	FFB_WRITE(fmesa, GREEN, FFB_GET_GREEN(v2));
	FFB_WRITE(fmesa, BLUE, FFB_GET_BLUE(v2));
#endif
	FFB_WRITE(fmesa, Z, FFB_GET_Z(v2));
	FFB_WRITE(fmesa, Y, FFB_GET_Y(v2));
	FFB_WRITE(fmesa, X, FFB_GET_X(v2));

	FFB_DUMP_VERTEX(v3);
#if !(IND & FFB_TRI_FLAT_BIT)
#if (IND & FFB_TRI_ALPHA_BIT)
	FFB_WRITE(fmesa, ALPHA, FFB_GET_ALPHA(v3));
#endif
	FFB_WRITE(fmesa, RED, FFB_GET_RED(v3));
	FFB_WRITE(fmesa, GREEN, FFB_GET_GREEN(v3));
	FFB_WRITE(fmesa, BLUE, FFB_GET_BLUE(v3));
#endif
	FFB_WRITE(fmesa, Z, FFB_GET_Z(v3));
	FFB_WRITE(fmesa, DMYF, FFB_GET_Y(v3));
	FFB_WRITE(fmesa, DMXF, FFB_GET_X(v3));

}

static void TAG(ffb_init)(void)
{
	ffb_tri_tab[IND]	= TAG(ffb_triangle);
	ffb_quad_tab[IND]	= TAG(ffb_quad);
}

#undef IND
#undef TAG
