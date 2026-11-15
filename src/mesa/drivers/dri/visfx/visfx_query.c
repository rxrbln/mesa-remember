// SPDX-License-Identifier: MIT
/*
 * HP VISUALIZE-FX5/FX10 occlusion queries on the card
 * Copyright 2026 René Rebe <rene@exactco.de>
 *
 * GL_OCCLUSION_TEST_HP of legoUpdateFragOpState / legoOcclusionResult (gl-occlusion.md): the
 * test enabled for the query, its result registers read back by DRM_VISFX_READ_REGS; swrast
 * counts the fragments of the software paths itself.
 */
#include <inttypes.h>
#include <stdio.h>

#include "main/mtypes.h"
#include "main/queryobj.h"

#include "visfx_context.h"

/* the test results, then the visibility counters (semantics open, logged for the card test) */
static const uint32_t visfx_occl_regs[] = {
	VISFX_GL_OCCL_RESULT(0), VISFX_GL_OCCL_RESULT(1), VISFX_GL_OCCL_RESULT(2),
	VISFX_GL_OCCL_RESULT(3), VISFX_GL_OCCL_RESULT4,
	VISFX_GL_VIS_COUNT(0), VISFX_GL_VIS_COUNT(1), VISFX_GL_VIS_COUNT(2), VISFX_GL_VIS_COUNT(3),
};
#define VISFX_OCCL_RESULT_WORDS	5

static bool visfx_occlusion_target(GLenum target)
{
	return target == GL_SAMPLES_PASSED || target == GL_ANY_SAMPLES_PASSED ||
	       target == GL_ANY_SAMPLES_PASSED_CONSERVATIVE;
}

/* legoUpdateFragOpState: the mode, then the reset; mode 1 as "on" is inferred */
static bool visfx_occl_test(struct visfx_context *vctx, uint32_t mode)
{
	if (!visfx_cmd_space(vctx, 4))
		return false;
	visfx_state1(vctx, VISFX_GL_OCCL_MODE, mode);
	visfx_reg(vctx, VISFX_GL_OCCL_RESET, 0);
	return true;
}

/* legoOcclusionResult: reset write, commit, then the result registers once the card is idle */
static bool visfx_occl_result(struct visfx_context *vctx)
{
	uint32_t v[ARRAY_SIZE(visfx_occl_regs)];
	bool passed = false;
	unsigned k;
	int ret;

	if (visfx_cmd_space(vctx, 2))
		visfx_reg(vctx, VISFX_GL_OCCL_RESET, 0);
	visfx_cmd_flush(vctx, 0);
	ret = visfx_read_regs(vctx->screen->fd, visfx_occl_regs, v, ARRAY_SIZE(visfx_occl_regs));
	if (ret) {
		/* visible is the safe answer for occlusion culling */
		fprintf(stderr, "visfx: occlusion result read back failed (%d)\n", ret);
		return true;
	}
	/* inferred: any nonzero result word means a fragment passed */
	for (k = 0; k < VISFX_OCCL_RESULT_WORDS; k++)
		passed |= v[k] != 0;
	if (vctx->debug)
		fprintf(stderr, "visfx: occlusion result %08" PRIx32 " %08" PRIx32 " %08" PRIx32
			" %08" PRIx32 " %08" PRIx32 ", counters %08" PRIx32 " %08" PRIx32
			" %08" PRIx32 " %08" PRIx32 ": %s\n", v[0], v[1], v[2], v[3], v[4], v[5],
			v[6], v[7], v[8], passed ? "passed" : "occluded");
	return passed;
}

static void visfx_begin_query(struct gl_context *ctx, struct gl_query_object *q)
{
	struct visfx_context *vctx = visfx_context(ctx);

	/* swrast picks its counting span functions for the software paths */
	ctx->NewState |= _NEW_DEPTH;
	vctx->occl_on = visfx_occlusion_target(q->Target) && visfx_has(vctx, VISFX_F_OCCLUSION) &&
			visfx_occl_test(vctx, VISFX_OCCL_ON);
}

/*
 * The card answers passed or not; GL_SAMPLES_PASSED adds that as one sample to swrast's exact
 * count of the software paths (a lower bound while the counters' semantics are open)
 */
static void visfx_end_query(struct gl_context *ctx, struct gl_query_object *q)
{
	struct visfx_context *vctx = visfx_context(ctx);
	bool passed = false;

	ctx->NewState |= _NEW_DEPTH;
	if (vctx->occl_on) {
		visfx_occl_test(vctx, 0);
		passed = visfx_occl_result(vctx);
		vctx->occl_on = false;
	}
	if (q->Target == GL_ANY_SAMPLES_PASSED || q->Target == GL_ANY_SAMPLES_PASSED_CONSERVATIVE)
		q->Result = passed || q->Result;
	else if (visfx_occlusion_target(q->Target))
		q->Result += passed;
	q->Ready = GL_TRUE;
}

void visfx_init_query_funcs(struct dd_function_table *functions)
{
	functions->BeginQuery = visfx_begin_query;
	functions->EndQuery = visfx_end_query;
}
