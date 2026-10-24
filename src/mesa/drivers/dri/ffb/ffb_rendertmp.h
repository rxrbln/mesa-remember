/* Copyright (C) 2026 René Rebe <rene@exactco.de> */

#define IMPL_LOCAL_VARS						\
	ffbContextPtr fmesa = FFB_CONTEXT(ctx);			\
	const GLuint * const elt = TNL_CONTEXT(ctx)->vb.Elts;	\
	FFB_DELAYED_VIEWPORT_VARS;				\
	(void) fmesa; (void) elt

#if (IND & FFB_FLAT_BIT)
#define FFB_DECLARE_CACHED_COLOR(NAME)		\
	unsigned int NAME;
#define FFB_COMPUTE_CACHED_COLOR(NAME, VTX)	\
	NAME = FFB_PACK_CONST_UBYTE_ARGB_COLOR((VTX)->color[0])
#define FFB_CACHED_COLOR_SAME(NAME1, NAME2)	\
	((NAME1) == (NAME2))
#define FFB_CACHED_COLOR_SET(NAME)		\
	FFB_WRITE(fmesa, FG, (NAME))
#define FFB_CACHED_COLOR_UPDATE(NAME1, NAME2)	\
	do { (NAME1) = (NAME2); FFB_WRITE(fmesa, FG, (NAME1)); } while (0)
#define FFB_SET_PRIM_COLOR(COLOR_VERTEX)	\
	FFB_WRITE(fmesa, FG, FFB_PACK_CONST_UBYTE_ARGB_COLOR((COLOR_VERTEX)->color[0]))
#define FFB_PRIM_COLOR_COST			1
#define FFB_SET_VERTEX_COLOR(VTX)		/**/
#define FFB_VERTEX_COLOR_COST			0
#else
#define FFB_DECLARE_CACHED_COLOR(NAME)		/**/
#define FFB_COMPUTE_CACHED_COLOR(NAME, VTX)	/**/
#define FFB_CACHED_COLOR_SAME(NAME1, NAME2)	0
#define FFB_CACHED_COLOR_SET(NAME1)		/**/
#define FFB_CACHED_COLOR_UPDATE(NAME1, NAME2)	/**/
#define FFB_SET_PRIM_COLOR(COLOR_VERTEX)	/**/
#define FFB_PRIM_COLOR_COST			0
#if (IND & FFB_ALPHA_BIT)
#define FFB_SET_VERTEX_COLOR(VTX)		\
	do {	FFB_WRITE(fmesa, ALPHA, FFB_GET_ALPHA(VTX));	\
		FFB_WRITE(fmesa, RED, FFB_GET_RED(VTX));	\
		FFB_WRITE(fmesa, GREEN, FFB_GET_GREEN(VTX));	\
		FFB_WRITE(fmesa, BLUE, FFB_GET_BLUE(VTX));	\
	} while (0)
#define FFB_VERTEX_COLOR_COST			4
#else
#define FFB_SET_VERTEX_COLOR(VTX)		\
	do {	FFB_WRITE(fmesa, RED, FFB_GET_RED(VTX));	\
		FFB_WRITE(fmesa, GREEN, FFB_GET_GREEN(VTX));	\
		FFB_WRITE(fmesa, BLUE, FFB_GET_BLUE(VTX));	\
	} while (0)
#define FFB_VERTEX_COLOR_COST			3
#endif
#endif

#define RESET_STIPPLE	FFB_WRITE(fmesa, LPAT, fmesa->lpat);

/* Upper bound of the register writes for n vertices of one primitive */
#define FFB_PRIM_WRITES(n)	\
	(((n) + 2) * (1 + FFB_PRIM_COLOR_COST + 3 * (FFB_VERTEX_COLOR_COST + 3)))

#if !(IND & (FFB_TRI_CULL_BIT))
static void TAG(ffb_vb_points)(struct gl_context *ctx, GLuint start, GLuint count, GLuint flags)
{
	GLint i;
	IMPL_LOCAL_VARS;

#ifdef FFB_RENDER_TRACE
	fprintf(stderr, "%s: start(%d) count(%d) flags(%x)\n",
		__func__, start, count, flags);
#endif
	ffbRenderPrimitive(ctx, GL_POINTS);
	ffbPrimBegin(fmesa, FFB_PRIM_WRITES(count - start));
	if (ctx->Point.SmoothFlag) {
		for (i = start; i < count; i++) {
			ffb_vertex *v0 = &fmesa->verts[ELT(i)];

			FFB_WRITE(fmesa, FG, FFB_PACK_CONST_UBYTE_ARGB_COLOR(v0->color[0]));
			FFB_WRITE(fmesa, Z, FFB_GET_Z(v0));
			FFB_WRITE(fmesa, Y, FFB_GET_Y(v0) + 0x8000 /* FIX ME */);
			FFB_WRITE(fmesa, X, FFB_GET_X(v0) + 0x8000 /* FIX ME */);
		}
	} else {
		for (i = start; i < count; i++) {
			ffb_vertex *v0 = &fmesa->verts[ELT(i)];
			FFB_WRITE(fmesa, FG, FFB_PACK_CONST_UBYTE_ARGB_COLOR(v0->color[0]));
			FFB_WRITE(fmesa, CONSTZ, MIN2((GLuint) FFB_GET_Z(v0) >> 2, 0x0fffffff));
			FFB_WRITE(fmesa, BH, FFB_GET_Y(v0) >> 16);
			FFB_WRITE(fmesa, BW, FFB_GET_X(v0) >> 16);
		}
	}

}

static void TAG(ffb_vb_lines)(struct gl_context *ctx, GLuint start, GLuint count, GLuint flags)
{
	GLint i;
	IMPL_LOCAL_VARS;

#ifdef FFB_RENDER_TRACE
	fprintf(stderr, "%s: start(%d) count(%d) flags(%x)\n",
		__func__, start, count, flags);
#endif
	ffbRenderPrimitive(ctx, GL_LINES);
	ffbPrimBegin(fmesa, FFB_PRIM_WRITES(count - start));
	for (i = start + 1; i < count; i += 2) {
		ffb_vertex *v0 = &fmesa->verts[ELT(i - 1)];
		ffb_vertex *v1 = &fmesa->verts[ELT(i - 0)];

		RESET_STIPPLE;

		FFB_SET_PRIM_COLOR(v1);

		FFB_SET_VERTEX_COLOR(v0);
		FFB_WRITE(fmesa, Z, FFB_GET_Z(v0));
		FFB_WRITE(fmesa, RYF, FFB_GET_Y(v0));
		FFB_WRITE(fmesa, RXF, FFB_GET_X(v0));

		FFB_SET_VERTEX_COLOR(v1);
		FFB_WRITE(fmesa, Z, FFB_GET_Z(v1));
		FFB_WRITE(fmesa, Y, FFB_GET_Y(v1));
		FFB_WRITE(fmesa, X, FFB_GET_X(v1));
	}
}

static void TAG(ffb_vb_line_loop)(struct gl_context *ctx, GLuint start, GLuint count, GLuint flags)
{
	GLint i;
	IMPL_LOCAL_VARS;

#ifdef FFB_RENDER_TRACE
	fprintf(stderr, "%s: start(%d) count(%d) flags(%x)\n",
		__func__, start, count, flags);
#endif
	ffbRenderPrimitive(ctx, GL_LINE_LOOP);
	ffbPrimBegin(fmesa, FFB_PRIM_WRITES(count - start));
	if ((flags & PRIM_BEGIN) != 0) {
		ffb_vertex *v0 = &fmesa->verts[ELT(start + 0)];
		ffb_vertex *v1 = &fmesa->verts[ELT(start + 1)];

		RESET_STIPPLE;

		FFB_SET_PRIM_COLOR(v1);

		FFB_SET_VERTEX_COLOR(v0);
		FFB_WRITE(fmesa, Z, FFB_GET_Z(v0));
		FFB_WRITE(fmesa, RYF, FFB_GET_Y(v0));
		FFB_WRITE(fmesa, RXF, FFB_GET_X(v0));

		FFB_SET_VERTEX_COLOR(v1);
		FFB_WRITE(fmesa, Z, FFB_GET_Z(v1));
		FFB_WRITE(fmesa, Y, FFB_GET_Y(v1));
		FFB_WRITE(fmesa, X, FFB_GET_X(v1));
	}
	for (i = start + 2; i < count; i++) {
		ffb_vertex *v0 = &fmesa->verts[ELT(i)];

		FFB_SET_PRIM_COLOR(v0);

		FFB_SET_VERTEX_COLOR(v0);
		FFB_WRITE(fmesa, Z, FFB_GET_Z(v0));
		FFB_WRITE(fmesa, Y, FFB_GET_Y(v0));
		FFB_WRITE(fmesa, X, FFB_GET_X(v0));
	}
	if ((flags & PRIM_END) != 0) {
		ffb_vertex *v0 = &fmesa->verts[ELT(start)];

		FFB_SET_PRIM_COLOR(v0);

		FFB_SET_VERTEX_COLOR(v0);
		FFB_WRITE(fmesa, Z, FFB_GET_Z(v0));
		FFB_WRITE(fmesa, Y, FFB_GET_Y(v0));
		FFB_WRITE(fmesa, X, FFB_GET_X(v0));
	}

}

static void TAG(ffb_vb_line_strip)(struct gl_context *ctx, GLuint start, GLuint count, GLuint flags)
{
	GLint i;
	FFB_DECLARE_CACHED_COLOR(cached_fg)
	IMPL_LOCAL_VARS;

#ifdef FFB_RENDER_TRACE
	fprintf(stderr, "%s: start(%d) count(%d) flags(%x)\n",
		__func__, start, count, flags);
#endif
	ffbRenderPrimitive(ctx, GL_LINE_STRIP);
	ffbPrimBegin(fmesa, FFB_PRIM_WRITES(count - start));

	RESET_STIPPLE;

	{
		ffb_vertex *v0 = &fmesa->verts[ELT(start + 0)];
		ffb_vertex *v1 = &fmesa->verts[ELT(start + 1)];

		FFB_COMPUTE_CACHED_COLOR(cached_fg, v0);
		FFB_CACHED_COLOR_SET(cached_fg);

		FFB_SET_VERTEX_COLOR(v0);
		FFB_WRITE(fmesa, Z, FFB_GET_Z(v0));
		FFB_WRITE(fmesa, RYF, FFB_GET_Y(v0));
		FFB_WRITE(fmesa, RXF, FFB_GET_X(v0));

		FFB_SET_VERTEX_COLOR(v1);
		FFB_WRITE(fmesa, Z, FFB_GET_Z(v1));
		FFB_WRITE(fmesa, Y, FFB_GET_Y(v1));
		FFB_WRITE(fmesa, X, FFB_GET_X(v1));
	}

	for (i = start + 2; i < count; i++) {
		ffb_vertex *v1 = &fmesa->verts[ELT(i - 0)];
		FFB_DECLARE_CACHED_COLOR(new_fg)

		FFB_COMPUTE_CACHED_COLOR(new_fg, v1);
		if (FFB_CACHED_COLOR_SAME(cached_fg, new_fg)) {
		} else {
			FFB_CACHED_COLOR_UPDATE(cached_fg, new_fg);
		}

		FFB_SET_VERTEX_COLOR(v1);
		FFB_WRITE(fmesa, Z, FFB_GET_Z(v1));
		FFB_WRITE(fmesa, Y, FFB_GET_Y(v1));
		FFB_WRITE(fmesa, X, FFB_GET_X(v1));
	}

}
#endif /* !(IND & (FFB_TRI_CULL_BIT)) */

/* OK, now things start getting fun :-) */
#if (IND & (FFB_TRI_CULL_BIT))
#define FFB_AREA_DECLARE	GLfloat cc, ex, ey, fx, fy;
#define FFB_COMPUTE_AREA_TRI(V0, V1, V2)	\
{	ex = (V1)->x - (V0)->x;			\
	ey = (V1)->y - (V0)->y;			\
	fx = (V2)->x - (V0)->x;			\
	fy = (V2)->y - (V0)->y;			\
	cc = ex*fy-ey*fx;			\
}
#define FFB_COMPUTE_AREA_QUAD(V0, V1, V2, V3)	\
{	ex = (V2)->x - (V0)->x;			\
	ey = (V2)->y - (V0)->y;			\
	fx = (V3)->x - (V1)->x;			\
	fy = (V3)->y - (V1)->y;			\
	cc = ex*fy-ey*fx;			\
}
#else
#define FFB_AREA_DECLARE			/**/
#define FFB_COMPUTE_AREA_TRI(V0, V1, V2)	do { } while(0)
#define FFB_COMPUTE_AREA_QUAD(V0, V1, V2, V3)	do { } while(0)
#endif

#if (IND & FFB_TRI_CULL_BIT)
#define FFB_CULL_TRI(CULL_ACTION)		\
	if (cc * fmesa->backface_sign > fmesa->ffb_zero) {	\
		CULL_ACTION			\
	}
#define FFB_CULL_QUAD(CULL_ACTION)		\
	if (cc * fmesa->backface_sign > fmesa->ffb_zero) {	\
		CULL_ACTION			\
	}
#else
#define FFB_CULL_TRI(CULL_ACTION)	do { } while (0)
#define FFB_CULL_QUAD(CULL_ACTION)	do { } while (0)
#endif

static void TAG(ffb_vb_triangles)(struct gl_context *ctx, GLuint start, GLuint count, GLuint flags)
{
	GLint i;
	IMPL_LOCAL_VARS;

#ifdef FFB_RENDER_TRACE
	fprintf(stderr, "%s: start(%d) count(%d) flags(%x)\n",
		__func__, start, count, flags);
#endif
	ffbRenderPrimitive(ctx, GL_TRIANGLES);
	ffbPrimBegin(fmesa, FFB_PRIM_WRITES(count - start));
	for (i = start + 2; i < count; i += 3) {
		ffb_vertex *v0 = &fmesa->verts[ELT(i - 2)];
		ffb_vertex *v1 = &fmesa->verts[ELT(i - 1)];
		ffb_vertex *v2 = &fmesa->verts[ELT(i - 0)];
		FFB_AREA_DECLARE

		FFB_COMPUTE_AREA_TRI(v0, v1, v2);
		FFB_CULL_TRI(continue;);

		FFB_SET_PRIM_COLOR(v2);

		FFB_SET_VERTEX_COLOR(v0);
		FFB_WRITE(fmesa, Z, FFB_GET_Z(v0));
		FFB_WRITE(fmesa, RYF, FFB_GET_Y(v0));
		FFB_WRITE(fmesa, RXF, FFB_GET_X(v0));

		FFB_SET_VERTEX_COLOR(v1);
		FFB_WRITE(fmesa, Z, FFB_GET_Z(v1));
		FFB_WRITE(fmesa, Y, FFB_GET_Y(v1));
		FFB_WRITE(fmesa, X, FFB_GET_X(v1));

		FFB_SET_VERTEX_COLOR(v2);
		FFB_WRITE(fmesa, Z, FFB_GET_Z(v2));
		FFB_WRITE(fmesa, Y, FFB_GET_Y(v2));
		FFB_WRITE(fmesa, X, FFB_GET_X(v2));
	}

}

static void TAG(ffb_vb_tri_strip)(struct gl_context *ctx, GLuint start, GLuint count, GLuint flags)
{
	GLint i;
	GLint parity = 0;
	IMPL_LOCAL_VARS;

#ifdef FFB_RENDER_TRACE
	fprintf(stderr, "%s: start(%d) count(%d) flags(%x)\n",
		__func__, start, count, flags);
#endif
	ffbRenderPrimitive(ctx, GL_TRIANGLE_STRIP);
	ffbPrimBegin(fmesa, FFB_PRIM_WRITES(count - start));

	i = start + 2;
	goto something_clipped;

 something_clipped:
	for (; i < count; i++, parity ^= 1) {
		ffb_vertex *v0 = &fmesa->verts[ELT(i - 2 + parity)];
		ffb_vertex *v1 = &fmesa->verts[ELT(i - 1 - parity)];
		ffb_vertex *v2 = &fmesa->verts[ELT(i - 0)];
		FFB_AREA_DECLARE

		FFB_COMPUTE_AREA_TRI(v0, v1, v2);
		FFB_CULL_TRI(continue;);

		FFB_SET_PRIM_COLOR(v2);

		FFB_SET_VERTEX_COLOR(v0);
		FFB_WRITE(fmesa, Z, FFB_GET_Z(v0));
		FFB_WRITE(fmesa, RYF, FFB_GET_Y(v0));
		FFB_WRITE(fmesa, RXF, FFB_GET_X(v0));

		FFB_SET_VERTEX_COLOR(v1);
		FFB_WRITE(fmesa, Z, FFB_GET_Z(v1));
		FFB_WRITE(fmesa, Y, FFB_GET_Y(v1));
		FFB_WRITE(fmesa, X, FFB_GET_X(v1));

		FFB_SET_VERTEX_COLOR(v2);
		FFB_WRITE(fmesa, Z, FFB_GET_Z(v2));
		FFB_WRITE(fmesa, Y, FFB_GET_Y(v2));
		FFB_WRITE(fmesa, X, FFB_GET_X(v2));

		i++;
		parity ^= 1;
		break;
	}

	for (; i < count; i++, parity ^= 1) {
		ffb_vertex *v0 = &fmesa->verts[ELT(i - 2 + parity)];
		ffb_vertex *v1 = &fmesa->verts[ELT(i - 1 - parity)];
		ffb_vertex *v2 = &fmesa->verts[ELT(i - 0)];
		FFB_AREA_DECLARE
		(void) v0; (void) v1;

		FFB_COMPUTE_AREA_TRI(v0, v1, v2);
		FFB_CULL_TRI(i++; parity^=1; goto something_clipped;);

		FFB_SET_PRIM_COLOR(v2);

		FFB_SET_VERTEX_COLOR(v2);
		FFB_WRITE(fmesa, Z, FFB_GET_Z(v2));
		FFB_WRITE(fmesa, Y, FFB_GET_Y(v2));
		FFB_WRITE(fmesa, X, FFB_GET_X(v2));
	}

}

static void TAG(ffb_vb_tri_fan)(struct gl_context *ctx, GLuint start, GLuint count, GLuint flags)
{
	GLint i;
	IMPL_LOCAL_VARS;

#ifdef FFB_RENDER_TRACE
	fprintf(stderr, "%s: start(%d) count(%d) flags(%x)\n",
		__func__, start, count, flags);
#endif
	ffbRenderPrimitive(ctx, GL_TRIANGLE_FAN);
	ffbPrimBegin(fmesa, FFB_PRIM_WRITES(count - start));

	i = start + 2;
	goto something_clipped;

 something_clipped:
	for ( ; i < count; i++) {
		ffb_vertex *v0 = &fmesa->verts[ELT(start)];
		ffb_vertex *v1 = &fmesa->verts[ELT(i - 1)];
		ffb_vertex *v2 = &fmesa->verts[ELT(i - 0)];
		FFB_AREA_DECLARE

		FFB_COMPUTE_AREA_TRI(v0, v1, v2);
		FFB_CULL_TRI(continue;);

		FFB_SET_PRIM_COLOR(v2);

		FFB_SET_VERTEX_COLOR(v0);
		FFB_WRITE(fmesa, Z, FFB_GET_Z(v0));
		FFB_WRITE(fmesa, RYF, FFB_GET_Y(v0));
		FFB_WRITE(fmesa, RXF, FFB_GET_X(v0));

		FFB_SET_VERTEX_COLOR(v1);
		FFB_WRITE(fmesa, Z, FFB_GET_Z(v1));
		FFB_WRITE(fmesa, Y, FFB_GET_Y(v1));
		FFB_WRITE(fmesa, X, FFB_GET_X(v1));

		FFB_SET_VERTEX_COLOR(v2);
		FFB_WRITE(fmesa, Z, FFB_GET_Z(v2));
		FFB_WRITE(fmesa, Y, FFB_GET_Y(v2));
		FFB_WRITE(fmesa, X, FFB_GET_X(v2));

		i++;
		break;
	}

	for (; i < count; i++) {
		ffb_vertex *v0 = &fmesa->verts[ELT(start)];
		ffb_vertex *v1 = &fmesa->verts[ELT(i - 1)];
		ffb_vertex *v2 = &fmesa->verts[ELT(i - 0)];
		FFB_AREA_DECLARE
		(void) v0; (void) v1;

		FFB_COMPUTE_AREA_TRI(v0, v1, v2);
		FFB_CULL_TRI(i++; goto something_clipped;);

		FFB_SET_PRIM_COLOR(v2);

		FFB_SET_VERTEX_COLOR(v2);
		FFB_WRITE(fmesa, Z, FFB_GET_Z(v2));
		FFB_WRITE(fmesa, DMYF, FFB_GET_Y(v2));
		FFB_WRITE(fmesa, DMXF, FFB_GET_X(v2));
	}

}

static void TAG(ffb_vb_poly)(struct gl_context *ctx, GLuint start, GLuint count, GLuint flags)
{
	GLint i;
	IMPL_LOCAL_VARS;

#ifdef FFB_RENDER_TRACE
	fprintf(stderr, "%s: start(%d) count(%d) flags(%x)\n",
		__func__, start, count, flags);
#endif
	ffbRenderPrimitive(ctx, GL_POLYGON);
	ffbPrimBegin(fmesa, FFB_PRIM_WRITES(count - start));

	/* XXX Optimize XXX */
	for (i = start + 2; i < count; i++) {
		ffb_vertex *v0 = &fmesa->verts[ELT(i - 1)];
		ffb_vertex *v1 = &fmesa->verts[ELT(i)];
		ffb_vertex *v2 = &fmesa->verts[ELT(start)];
		FFB_AREA_DECLARE

		FFB_COMPUTE_AREA_TRI(v0, v1, v2);
		FFB_CULL_TRI(continue;);

		FFB_SET_PRIM_COLOR(v2);

		FFB_SET_VERTEX_COLOR(v0);
		FFB_WRITE(fmesa, Z, FFB_GET_Z(v0));
		FFB_WRITE(fmesa, RYF, FFB_GET_Y(v0));
		FFB_WRITE(fmesa, RXF, FFB_GET_X(v0));

		FFB_SET_VERTEX_COLOR(v1);
		FFB_WRITE(fmesa, Z, FFB_GET_Z(v1));
		FFB_WRITE(fmesa, Y, FFB_GET_Y(v1));
		FFB_WRITE(fmesa, X, FFB_GET_X(v1));

		FFB_SET_VERTEX_COLOR(v2);
		FFB_WRITE(fmesa, Z, FFB_GET_Z(v2));
		FFB_WRITE(fmesa, Y, FFB_GET_Y(v2));
		FFB_WRITE(fmesa, X, FFB_GET_X(v2));
	}

}

static void TAG(ffb_vb_quads)(struct gl_context *ctx, GLuint start, GLuint count, GLuint flags)
{
	GLint i;
	IMPL_LOCAL_VARS;

#ifdef FFB_RENDER_TRACE
	fprintf(stderr, "%s: start(%d) count(%d) flags(%x)\n",
		__func__, start, count, flags);
#endif
	ffbRenderPrimitive(ctx, GL_QUADS);
	ffbPrimBegin(fmesa, FFB_PRIM_WRITES(count - start));

	for (i = start + 3; i < count; i += 4) {
		ffb_vertex *v0 = &fmesa->verts[ELT(i - 3)];
		ffb_vertex *v1 = &fmesa->verts[ELT(i - 2)];
		ffb_vertex *v2 = &fmesa->verts[ELT(i - 1)];
		ffb_vertex *v3 = &fmesa->verts[ELT(i - 0)];
		FFB_AREA_DECLARE

		FFB_COMPUTE_AREA_QUAD(v0, v1, v2, v3);
		FFB_CULL_QUAD(continue;);

		FFB_SET_PRIM_COLOR(v3);

		FFB_SET_VERTEX_COLOR(v0);
		FFB_WRITE(fmesa, Z, FFB_GET_Z(v0));
		FFB_WRITE(fmesa, RYF, FFB_GET_Y(v0));
		FFB_WRITE(fmesa, RXF, FFB_GET_X(v0));

		FFB_SET_VERTEX_COLOR(v1);
		FFB_WRITE(fmesa, Z, FFB_GET_Z(v1));
		FFB_WRITE(fmesa, Y, FFB_GET_Y(v1));
		FFB_WRITE(fmesa, X, FFB_GET_X(v1));

		FFB_SET_VERTEX_COLOR(v2);
		FFB_WRITE(fmesa, Z, FFB_GET_Z(v2));
		FFB_WRITE(fmesa, Y, FFB_GET_Y(v2));
		FFB_WRITE(fmesa, X, FFB_GET_X(v2));

		FFB_SET_VERTEX_COLOR(v3);
		FFB_WRITE(fmesa, Z, FFB_GET_Z(v3));
		FFB_WRITE(fmesa, DMYF, FFB_GET_Y(v3));
		FFB_WRITE(fmesa, DMXF, FFB_GET_X(v3));
	}

}

static void TAG(ffb_vb_quad_strip)(struct gl_context *ctx, GLuint start, GLuint count, GLuint flags)
{
	GLint i;
	IMPL_LOCAL_VARS;

#ifdef FFB_RENDER_TRACE
	fprintf(stderr, "%s: start(%d) count(%d) flags(%x)\n",
		__func__, start, count, flags);
#endif
	ffbRenderPrimitive(ctx, GL_QUAD_STRIP);
	ffbPrimBegin(fmesa, FFB_PRIM_WRITES(count - start));

	/* XXX Optimize XXX */
	for (i = start + 3; i < count; i += 2) {
		ffb_vertex *v0 = &fmesa->verts[ELT(i - 1)];
		ffb_vertex *v1 = &fmesa->verts[ELT(i - 3)];
		ffb_vertex *v2 = &fmesa->verts[ELT(i - 2)];
		ffb_vertex *v3 = &fmesa->verts[ELT(i - 0)];
		FFB_AREA_DECLARE

		FFB_COMPUTE_AREA_QUAD(v0, v1, v2, v3);
		FFB_CULL_QUAD(continue;);

		FFB_SET_PRIM_COLOR(v3);

		FFB_DUMP_VERTEX(v0);
		FFB_SET_VERTEX_COLOR(v0);
		FFB_WRITE(fmesa, Z, FFB_GET_Z(v0));
		FFB_WRITE(fmesa, RYF, FFB_GET_Y(v0));
		FFB_WRITE(fmesa, RXF, FFB_GET_X(v0));

		FFB_DUMP_VERTEX(v1);
		FFB_SET_VERTEX_COLOR(v1);
		FFB_WRITE(fmesa, Z, FFB_GET_Z(v1));
		FFB_WRITE(fmesa, Y, FFB_GET_Y(v1));
		FFB_WRITE(fmesa, X, FFB_GET_X(v1));

		FFB_DUMP_VERTEX(v2);
		FFB_SET_VERTEX_COLOR(v2);
		FFB_WRITE(fmesa, Z, FFB_GET_Z(v2));
		FFB_WRITE(fmesa, Y, FFB_GET_Y(v2));
		FFB_WRITE(fmesa, X, FFB_GET_X(v2));

		FFB_DUMP_VERTEX(v3);
		FFB_SET_VERTEX_COLOR(v3);
		FFB_WRITE(fmesa, Z, FFB_GET_Z(v3));
		FFB_WRITE(fmesa, DMYF, FFB_GET_Y(v3));
		FFB_WRITE(fmesa, DMXF, FFB_GET_X(v3));
	}

}

static void (*TAG(render_tab)[GL_POLYGON + 2])(struct gl_context *, GLuint, GLuint, GLuint) =
{
#if !(IND & (FFB_TRI_CULL_BIT))
	TAG(ffb_vb_points),
	TAG(ffb_vb_lines),
	TAG(ffb_vb_line_loop),
	TAG(ffb_vb_line_strip),
#else
	NULL,
	NULL,
	NULL,
	NULL,
#endif
	TAG(ffb_vb_triangles),
	TAG(ffb_vb_tri_strip),
	TAG(ffb_vb_tri_fan),
	TAG(ffb_vb_quads),
	TAG(ffb_vb_quad_strip),
	TAG(ffb_vb_poly),
	ffb_vb_noop,
};

#undef IND
#undef TAG

#undef IMPL_LOCAL_VARS
#undef FFB_DECLARE_CACHED_COLOR
#undef FFB_COMPUTE_CACHED_COLOR
#undef FFB_CACHED_COLOR_SAME
#undef FFB_CACHED_COLOR_SET
#undef FFB_CACHED_COLOR_UPDATE
#undef FFB_SET_PRIM_COLOR
#undef FFB_PRIM_COLOR_COST
#undef FFB_SET_VERTEX_COLOR
#undef FFB_VERTEX_COLOR_COST
#undef RESET_STIPPLE
#undef FFB_PRIM_WRITES
#undef FFB_AREA_DECLARE
#undef FFB_COMPUTE_AREA_TRI
#undef FFB_COMPUTE_AREA_QUAD
#undef FFB_CULL_TRI
#undef FFB_CULL_QUAD
