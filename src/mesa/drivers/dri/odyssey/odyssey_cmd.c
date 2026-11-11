// SPDX-License-Identifier: MIT
/*
 * SGI VPro (Odyssey) command batches
 * Copyright 2026 René Rebe <rene@exactco.de>
 *
 * A batch is one DRM_ODYSSEY_SUBMIT: the command words, the restore stream
 * (the full state the batch starts from, replayed by the kernel when the
 * board ran another context) and the BOARD objects addressed.  Batches end
 * outside Begin/End and outside PIO pixel transfers.
 */
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <xf86drm.h>

#include "main/glheader.h"
#include "util/os_time.h"
#include "main/context.h"
#include "main/fbobject.h"
#include "main/framebuffer.h"
#include "main/macros.h"
#include "swrast/swrast.h"
#include "drm-uapi/odyssey_drm.h"
#include "util/debug.h"
#include "util/u_thread.h"

#include "odyssey_context.h"

#define ODY_CMD_INITIAL		8192
#define ODY_CMD_DEFAULT_MAX	65536
/* asynchronous batches: small enough that building and writing overlap */
#define ODY_CMD_ASYNC_MAX	16384
#define ODY_CMD_BATCHES		8

/* a queued batch: the arrays it was built in and the submit arguments */
struct ody_batch {
	struct util_queue_fence fence;
	int fd;
	uint64_t fc_cpu;
	uint64_t serial;		/* queue order, from 1 */
	bool queued;
	int err;
	struct drm_odyssey_submit sub;
	uint32_t *cmd, *rst, *bos;
	unsigned cmd_size, rst_size, bos_size, nbos;
	struct ody_bo **bo_refs;
	unsigned bo_refs_size;
	/* a transfer after the batch (ody_cmd_flush_xfer): the stage until it retires */
	struct drm_odyssey_xfer xfer;
	struct ody_bo *xfer_stage;
	int xfer_err;
};
/* words a primitive may run past the batch limit (one vertex and End) */
#define ODY_CMD_PRIM_SLACK	64

static bool ody_grow(uint32_t **buf, unsigned *size, unsigned need)
{
	unsigned n = *size ? *size : 256;
	uint32_t *p;

	while (n < need)
		n *= 2;
	p = realloc(*buf, n * sizeof(uint32_t));
	if (!p)
		return false;
	*buf = p;
	*size = n;
	return true;
}

bool ody_cmd_init(struct ody_context *octx)
{
	unsigned i;

	octx->max_dw = (octx->screen->max_submit_dw ? octx->screen->max_submit_dw
						    : ODY_CMD_DEFAULT_MAX) - ODY_CMD_PRIM_SLACK;
	/* the GL thread builds the next batch while the submit thread writes one */
	octx->async = !env_var_as_boolean("ODYSSEY_SYNC", false);
	if (octx->async) {
		octx->batches = calloc(ODY_CMD_BATCHES, sizeof(*octx->batches));
		if (!octx->batches ||
		    !util_queue_init(&octx->submit_q, "odysub", ODY_CMD_BATCHES, 1, 0, NULL)) {
			free(octx->batches);
			octx->batches = NULL;
			octx->async = false;
		}
	}
	if (octx->async) {
		for (i = 0; i < ODY_CMD_BATCHES; i++)
			util_queue_fence_init(&octx->batches[i].fence);
		octx->max_dw = MIN2(octx->max_dw, ODY_CMD_ASYNC_MAX - ODY_CMD_PRIM_SLACK);
	}
	octx->first_submit = true;
	octx->edgeflag = -1;
	octx->edge_override = -1;
	/* the largest single reservation: one validation (odyssey_state.c) */
	if (octx->max_dw < ODY_CMD_MIN_DW) {
		fprintf(stderr, "odyssey: kernel batch limit %u words below %u\n", octx->max_dw,
			ODY_CMD_MIN_DW);
		return false;
	}
	return ody_grow(&octx->cmd, &octx->cmd_size, MIN2(ODY_CMD_INITIAL, octx->max_dw)) &&
	       ody_grow(&octx->rst, &octx->rst_size, 1024) &&
	       ody_grow(&octx->bos, &octx->bos_size, 16);
}

/* the batch's references: the objects outlive it although their owners drop them */
static void ody_cmd_drop_bos(struct ody_context *octx)
{
	unsigned i;

	for (i = 0; i < octx->nbos; i++)
		ody_bo_reference(&octx->bo_refs[i], NULL);
	octx->nbos = 0;
}

static void ody_batch_retire(struct ody_context *octx, struct ody_batch *b);

void ody_cmd_fini(struct ody_context *octx)
{
	unsigned i;

	if (octx->async) {
		ody_cmd_drain(octx);
		util_queue_destroy(&octx->submit_q);
		for (i = 0; i < ODY_CMD_BATCHES; i++) {
			struct ody_batch *b = &octx->batches[i];

			util_queue_fence_destroy(&b->fence);
			free(b->bo_refs);
			free(b->cmd);
			free(b->rst);
			free(b->bos);
		}
		free(octx->batches);
		octx->batches = NULL;
		octx->async = false;
	}
	ody_bo_reference(&octx->batch_draw_bo, NULL);
	ody_bo_reference(&octx->batch_read_bo, NULL);
	ody_cmd_drop_bos(octx);
	free(octx->bo_refs);
	octx->bo_refs = NULL;
	octx->bo_refs_size = 0;
	free(octx->cmd);
	free(octx->rst);
	free(octx->bos);
	octx->cmd = octx->rst = octx->bos = NULL;
	octx->cmd_size = octx->rst_size = octx->bos_size = 0;
}

void ody_cmd_use_bo(struct ody_context *octx, struct ody_bo *bo)
{
	unsigned i;

	if (!bo || bo->domain != ODYSSEY_GEM_DOMAIN_BOARD)
		return;
	for (i = 0; i < octx->nbos; i++)
		if (octx->bos[i] == bo->handle)
			return;
	if (octx->nbos == octx->bos_size &&
	    !ody_grow(&octx->bos, &octx->bos_size, octx->nbos + 1))
		return;
	if (octx->nbos == octx->bo_refs_size) {
		const unsigned n = MAX2(16, 2 * octx->bo_refs_size);
		struct ody_bo **p = realloc(octx->bo_refs, n * sizeof(*p));

		if (!p)
			return;
		octx->bo_refs = p;
		octx->bo_refs_size = n;
	}
	octx->bo_refs[octx->nbos] = NULL;
	ody_bo_reference(&octx->bo_refs[octx->nbos], bo);
	octx->bos[octx->nbos++] = bo->handle;
}

/* first word of a batch: the restore stream is the state the board has now */
static void ody_batch_begin(struct ody_context *octx)
{
	/* objects named before the first word (copies into textures) stay listed */
	octx->rst_count = 0;
	ody_serialize_restore(octx);
	if (octx->target)
		ody_cmd_use_bo(octx, octx->target->bo);
	ody_tex_use_bos(octx);
}

/*
 * Draw/read drawable and logical draw buffers of the batch: the kernel
 * emits the buffer select and bases for them before it (memory reference
 * 2a.1), so a change starts a new batch.
 */
void ody_cmd_select(struct ody_context *octx, struct ody_bo *draw, struct ody_bo *read,
		    uint32_t buffers)
{
	const uint32_t dh = draw ? draw->handle : 0, rh = read ? read->handle : 0;

	if (octx->cmd_count && (octx->batch_draw != dh || octx->batch_read != rh ||
				octx->batch_buffers != buffers)) {
		ody_prim_end(octx);
		ody_cmd_flush(octx);
	}
	octx->batch_draw = dh;
	octx->batch_read = rh;
	octx->batch_buffers = buffers;
	/* a queued batch names them after a MakeCurrent released the buffers */
	ody_bo_reference(&octx->batch_draw_bo, draw);
	ody_bo_reference(&octx->batch_read_bo, read);
}

bool ody_cmd_fits(struct ody_context *octx, unsigned n)
{
	return octx->cmd_count + n <= octx->max_dw;
}

/*
 * Room for n more words; a full batch is submitted first, except inside a
 * primitive: the primitive code sizes its pieces to the limit and the
 * slack below the kernel's maximum takes the rest.
 */
void ody_cmd_space(struct ody_context *octx, unsigned n)
{
	if (octx->cmd_count && octx->cmd_count + n > octx->max_dw && !octx->in_prim)
		ody_cmd_flush(octx);
	if (octx->cmd_count + n > octx->cmd_size &&
	    !ody_grow(&octx->cmd, &octx->cmd_size, octx->cmd_count + n)) {
		fprintf(stderr, "odyssey: out of memory for %u command words\n",
			octx->cmd_count + n);
		abort();
	}
	if (!octx->cmd_count)
		ody_batch_begin(octx);
}

/* restore stream words (odyssey_state.c) */
void ody_rst_out(struct ody_context *octx, const uint32_t *w, unsigned n);

void ody_rst_out(struct ody_context *octx, const uint32_t *w, unsigned n)
{
	if (octx->rst_count + n > octx->rst_size &&
	    !ody_grow(&octx->rst, &octx->rst_size, octx->rst_count + n)) {
		fprintf(stderr, "odyssey: out of memory for the restore stream\n");
		abort();
	}
	memcpy(octx->rst + octx->rst_count, w, n * sizeof(uint32_t));
	octx->rst_count += n;
}

/* the submit thread: one batch */
static void ody_batch_exec(void *job, void *gdata, int thread_index)
{
	struct ody_batch *b = job;

	static __thread bool pinned;

	(void)gdata;
	(void)thread_index;
	/* on the flow control CPU the kernel writes the stream without a hand-off */
	if (!pinned && b->fc_cpu < UTIL_MAX_CPUS) {
		uint32_t mask[UTIL_MAX_CPUS / 32] = { 0 };

		mask[b->fc_cpu / 32] = 1u << (b->fc_cpu % 32);
		util_set_current_thread_affinity(mask, NULL, UTIL_MAX_CPUS);
		pinned = true;
	}
	b->err = drmIoctl(b->fd, DRM_IOCTL_ODYSSEY_SUBMIT, &b->sub) ? errno : 0;
	/* the board holds the batch's pixel state for the transfer; WAIT: the next batch after it */
	if (b->xfer_stage)
		b->xfer_err = b->err ? b->err :
			      drmIoctl(b->fd, DRM_IOCTL_ODYSSEY_XFER, &b->xfer) ? errno : 0;
}

static void ody_submit_result(struct ody_context *octx, int err, unsigned ndw, uint64_t fence)
{
	if (err) {
		fprintf(stderr, "odyssey: submit of %u words failed: %s\n", ndw, strerror(err));
		/* the board state is unknown: everything again, from the restore stream */
		octx->hw_valid = false;
		octx->first_submit = true;
	} else {
		octx->last_fence = fence;
	}
}

/* a submitted batch: its result, and its object references dropped (GL thread) */
static void ody_batch_retire(struct ody_context *octx, struct ody_batch *b)
{
	unsigned i;

	if (!b->queued)
		return;
	if (octx->stats && !util_queue_fence_is_signalled(&b->fence)) {
		const int64_t t0 = os_time_get_nano();

		util_queue_fence_wait(&b->fence);
		octx->st[ODY_ST_QWAIT_NS] += os_time_get_nano() - t0;
		octx->st[ODY_ST_NQWAIT]++;
	}
	util_queue_fence_wait(&b->fence);
	ody_submit_result(octx, b->err, b->sub.ndw, b->sub.fence);
	if (b->xfer_stage) {
		if (b->xfer_err)
			fprintf(stderr, "odyssey: queued transfer of %ux%u failed: %s\n", b->xfer.width,
				b->xfer.height, strerror(b->xfer_err));
		b->xfer_stage->last_fence = b->xfer.fence;
		ody_bo_reference(&b->xfer_stage, NULL);
	}
	for (i = 0; i < b->nbos; i++)
		ody_bo_reference(&b->bo_refs[i], NULL);
	b->nbos = 0;
	b->queued = false;
}

/*
 * The batch of the last frame end in the kernel (it waits there for the
 * swap before it): at most two swaps of a window in flight
 */
void ody_cmd_wait_frame_end(struct ody_context *octx)
{
	unsigned i;

	for (i = 0; octx->fe_serial && i < ODY_CMD_BATCHES; i++)
		if (octx->batches[i].queued && octx->batches[i].serial == octx->fe_serial)
			ody_batch_retire(octx, &octx->batches[i]);
	octx->fe_serial = 0;
}

/* every queued batch in the kernel: before waits, transfers and other clients' work */
void ody_cmd_drain(struct ody_context *octx)
{
	unsigned i;

	const int64_t t0 = octx->stats ? os_time_get_nano() : 0;

	if (!octx->async)
		return;
	for (i = 0; i < ODY_CMD_BATCHES; i++)
		ody_batch_retire(octx, &octx->batches[(octx->next_batch + i) % ODY_CMD_BATCHES]);
	if (octx->stats) {
		octx->st[ODY_ST_DRAIN_NS] += os_time_get_nano() - t0;
		octx->st[ODY_ST_NDRAIN]++;
	}
}

#define ODY_SWAP(a, b) do { __typeof__(a) t_ = (a); (a) = (b); (b) = t_; } while (0)

/* the current arrays go to the next free batch, the GL thread continues in its old ones */
static void ody_cmd_queue(struct ody_context *octx, const struct drm_odyssey_submit *sub)
{
	struct ody_batch *b = &octx->batches[octx->next_batch];

	ody_batch_retire(octx, b);
	ODY_SWAP(octx->cmd, b->cmd);
	ODY_SWAP(octx->cmd_size, b->cmd_size);
	ODY_SWAP(octx->rst, b->rst);
	ODY_SWAP(octx->rst_size, b->rst_size);
	ODY_SWAP(octx->bos, b->bos);
	ODY_SWAP(octx->bos_size, b->bos_size);
	ODY_SWAP(octx->bo_refs, b->bo_refs);
	ODY_SWAP(octx->bo_refs_size, b->bo_refs_size);
	b->nbos = octx->nbos;
	octx->nbos = 0;
	b->sub = *sub;
	b->fd = octx->screen->fd;
	b->fc_cpu = octx->screen->fc_cpu;
	b->err = 0;
	b->queued = true;
	b->serial = ++octx->batch_serial;
	if (octx->xfer_next) {
		b->xfer = octx->xfer_args;
		b->xfer_err = 0;
		b->xfer_stage = octx->xfer_next;
		octx->xfer_next = NULL;
	}
	if (sub->flags & ODYSSEY_SUBMIT_FLAG_FRAME_END)
		octx->fe_serial = b->serial;
	util_queue_add_job(&octx->submit_q, b, &b->fence, ody_batch_exec, NULL, 0);
	octx->next_batch = (octx->next_batch + 1) % ODY_CMD_BATCHES;
	/* the arrays of a never used batch: room as at init */
	if ((!octx->cmd || !octx->rst || !octx->bos) &&
	    !(ody_grow(&octx->cmd, &octx->cmd_size, MIN2(ODY_CMD_INITIAL, octx->max_dw)) &&
	      ody_grow(&octx->rst, &octx->rst_size, 1024) && ody_grow(&octx->bos, &octx->bos_size, 16))) {
		fprintf(stderr, "odyssey: out of memory for a command batch\n");
		abort();
	}
}

void ody_cmd_flush(struct ody_context *octx)
{
	struct drm_odyssey_submit sub = { 0 };

	if (!octx->cmd_count)
		return;
	assert(!octx->in_prim);
	sub.cmds = (uintptr_t)octx->cmd;
	ody_cmd_use_bo(octx, octx->batch_draw_bo);
	ody_cmd_use_bo(octx, octx->batch_read_bo);
	sub.ndw = octx->cmd_count;
	sub.restore = (uintptr_t)octx->rst;
	sub.restore_ndw = octx->rst_count;
	sub.bos = (uintptr_t)octx->bos;
	sub.nbos = octx->nbos;
	sub.ctx = octx->hwctx;
	sub.flags = (octx->first_submit ? ODYSSEY_SUBMIT_FLAG_RESTORE : 0) |
		    (octx->hold_next ? ODYSSEY_SUBMIT_FLAG_HOLD : 0) |
		    (octx->frame_end_next ? ODYSSEY_SUBMIT_FLAG_FRAME_END : 0);
	octx->frame_end_next = false;
	if (octx->hold_next) {
		sub.close = (uintptr_t)octx->hold_close;
		sub.close_ndw = octx->hold_close_ndw;
	}
	octx->hold_next = false;
	sub.draw_window = octx->batch_draw;
	sub.read_window = octx->batch_read;
	sub.buffers = octx->batch_buffers;
	if (unlikely(octx->dump)) {
		unsigned i;

		fprintf(stderr, "odyssey batch %u words, restore %u, draw %u buffers %x\n",
			octx->cmd_count, octx->rst_count, octx->batch_draw, octx->batch_buffers);
		for (i = 0; i < octx->cmd_count; i++)
			fprintf(stderr, "%08x%c", octx->cmd[i], i % 8 == 7 ? '\n' : ' ');
		fprintf(stderr, "\n");
	}
	octx->st[ODY_ST_WORDS] += octx->cmd_count;
	octx->st[ODY_ST_SUBMITS]++;
	if (octx->async) {
		/* a failure shows when the batch retires: the next one restores then */
		octx->first_submit = false;
		ody_cmd_queue(octx, &sub);
	} else {
		const int err = drmIoctl(octx->screen->fd, DRM_IOCTL_ODYSSEY_SUBMIT, &sub) ? errno : 0;

		octx->first_submit = false;
		ody_submit_result(octx, err, octx->cmd_count, sub.fence);
		ody_cmd_drop_bos(octx);
		if (octx->xfer_next) {
			if (err || drmIoctl(octx->screen->fd, DRM_IOCTL_ODYSSEY_XFER, &octx->xfer_args))
				fprintf(stderr, "odyssey: transfer of %ux%u failed\n", octx->xfer_args.width,
					octx->xfer_args.height);
			octx->xfer_next->last_fence = octx->xfer_args.fence;
			ody_bo_reference(&octx->xfer_next, NULL);
		}
	}
	octx->cmd_count = 0;
	octx->vtx_cur = 0;
	octx->clip_clobbered = false;
	/* a context restore between batches sets the edge flag of its stream */
	octx->edgeflag = -1;
}

/*
 * Trace marker (ODYSSEY_SUBMIT_FLAG_MARK): the batch so far goes first, the
 * string becomes a record of the kernel's write trace, nothing reaches the
 * board.
 */
void ody_mark_emit(struct ody_context *octx, const char *fmt, ...)
{
	struct drm_odyssey_submit sub = { 0 };
	uint32_t words[64 / 4] = { 0 };
	va_list ap;
	int n;

	ody_prim_end(octx);
	ody_cmd_flush(octx);
	ody_cmd_drain(octx);
	va_start(ap, fmt);
	n = vsnprintf((char *)words, sizeof(words), fmt, ap);
	va_end(ap);
	if (n < 0)
		return;
	n = MIN2(n + 1, (int)sizeof(words));
	sub.cmds = (uintptr_t)words;
	sub.ndw = (n + 3) / 4;
	sub.ctx = octx->hwctx;
	sub.flags = ODYSSEY_SUBMIT_FLAG_MARK;
	drmIoctl(octx->screen->fd, DRM_IOCTL_ODYSSEY_SUBMIT, &sub);
}

void ody_cmd_finish(struct ody_context *octx)
{
	ody_cmd_flush(octx);
	ody_cmd_drain(octx);
	ody_fence_wait(octx->screen->fd, octx->last_fence);
}

/*
 * The batch with the pixel program state of a transfer: no other client's
 * batches until the closing flush after the XFER (SUBMIT_FLAG_HOLD; an X
 * fill inside the open pixel program hung the board)
 */
void ody_cmd_finish_hold(struct ody_context *octx, enum ody_pixel_end end)
{
	octx->hold_next = octx->cmd_count && octx->screen->submit_flags & ODYSSEY_SUBMIT_FLAG_HOLD;
	/* the kernel ends the transfer with them when the hold is broken */
	octx->hold_close_ndw = ody_pixel_end_words(octx, end, false, octx->hold_close);
	ody_cmd_finish(octx);
}

/*
 * The batch with the pixel program state of a transfer to the board, the
 * transfer (with ODYSSEY_XFER_FLAG_WAIT) queued after it: the submit thread
 * runs both in order, the GL thread does not wait.  The kernel's XFER waits
 * for the batches that use the board object; the stage is kept until the
 * batch retires.  The GL thread's next words close the transfer.
 */
void ody_cmd_flush_xfer(struct ody_context *octx, enum ody_pixel_end end,
			const struct drm_odyssey_xfer *xf, struct ody_bo *stage)
{
	ody_prim_end(octx);
	octx->hold_next = octx->cmd_count && octx->screen->submit_flags & ODYSSEY_SUBMIT_FLAG_HOLD;
	octx->hold_close_ndw = ody_pixel_end_words(octx, end, false, octx->hold_close);
	octx->xfer_args = *xf;
	octx->xfer_args.flags |= ODYSSEY_XFER_FLAG_WAIT;
	ody_bo_reference(&octx->xfer_next, stage);
	if (!octx->cmd_count) {
		/* nothing to hold: the transfer after the queued batches */
		ody_cmd_drain(octx);
		if (drmIoctl(octx->screen->fd, DRM_IOCTL_ODYSSEY_XFER, &octx->xfer_args))
			fprintf(stderr, "odyssey: transfer of %ux%u failed\n", xf->width, xf->height);
		stage->last_fence = octx->xfer_args.fence;
		ody_bo_reference(&octx->xfer_next, NULL);
		return;
	}
	ody_cmd_flush(octx);
}

/* "0x10443 0xfa, 0x10046 x2" before state groups (T) */
void ody_emit_sync(struct ody_context *octx)
{
	ody_cmd_space(octx, 4);
	ody_out(octx, ODY_SYNC_A);
	ody_out(octx, ODY_SYNC_A_LONG);
	ody_out(octx, ODY_SEP);
	ody_out(octx, ODY_SEP);
}

/* the preamble of buffer changes (T, every 0x11017 of the traces) */
void ody_emit_sync_long(struct ody_context *octx)
{
	ody_cmd_space(octx, 15);
	ody_out(octx, ODY_SYNC_A);
	ody_out(octx, ODY_SYNC_A_LONG);
	ody_out(octx, ODY_SEP);
	ody_out(octx, ODY_SEP);
	ody_out(octx, ODY_SYNC_B);
	ody_out(octx, ODY_SYNC_A);
	ody_out(octx, ODY_SYNC_A_SHORT);
	ody_out(octx, ODY_SEP);
	ody_out(octx, ODY_SEP);
	ody_out(octx, ODY_SEP);
	ody_out(octx, ODY_SEP);
	ody_out(octx, ODY_SYNC_A);
	ody_out(octx, ODY_SYNC_A_LONG);
	ody_out(octx, ODY_SEP);
	ody_out(octx, ODY_SEP);
}

void ody_emit_sync_after(struct ody_context *octx)
{
	ody_cmd_space(octx, 10);
	ody_out(octx, ODY_SYNC_A);
	ody_out(octx, ODY_SYNC_A_SHORT);
	ody_out(octx, ODY_SEP);
	ody_out(octx, ODY_SEP);
	ody_out(octx, ODY_SEP);
	ody_out(octx, ODY_SEP);
	ody_out(octx, ODY_SYNC_A);
	ody_out(octx, ODY_SYNC_A_LONG);
	ody_out(octx, ODY_SEP);
	ody_out(octx, ODY_SEP);
}

void ody_prim_begin(struct ody_context *octx, GLenum mode)
{
	ody_cmd_space(octx, 2);
	ody_out(octx, ODY_BEGIN);
	ody_out(octx, mode);
	octx->in_prim = true;
	octx->prim = mode;
}

void ody_prim_end(struct ody_context *octx)
{
	if (!octx->in_prim)
		return;
	ody_cmd_space(octx, 1);
	ody_out(octx, ODY_END);
	octx->in_prim = false;
}

static struct ody_renderbuffer *ody_fb_ds(struct gl_framebuffer *fb, gl_buffer_index i)
{
	struct gl_renderbuffer *rb = fb ? fb->Attachment[i].Renderbuffer : NULL;

	return rb && rb->ClassID == ODY_RB_CLASS ? ody_ds_part(ody_renderbuffer(rb), i) : NULL;
}

/*
 * libGLcore's fast clear (3D 9 "Clear", kernel ClearBuffer, gl-scene
 * clear-all, T): with the clear pass state, per 48-pixel vertical strip
 * Begin 0x0a, 0x8f80a92f {RGBA, x0 y0 z, x1 y1 z}, End and the long flush
 */
static void ody_fast_clear_rects(struct ody_context *octx, const GLfloat *c, float z, int x0,
				 int y0, int x1, int y1)
{
	int x;

	for (x = x0; x < x1; x += ODY_FAST_CLEAR_STRIP) {
		ody_cmd_space(octx, 3 + 11 + 15);
		ody_out(octx, ODY_BEGIN);
		ody_out(octx, 0x0a);
		ody_out(octx, ODY_FAST_CLEAR_RECT);
		ody_outf(octx, CLAMP(c[0], 0.0f, 1.0f));
		ody_outf(octx, CLAMP(c[1], 0.0f, 1.0f));
		ody_outf(octx, CLAMP(c[2], 0.0f, 1.0f));
		ody_outf(octx, CLAMP(c[3], 0.0f, 1.0f));
		ody_outf(octx, (float)x);
		ody_outf(octx, (float)y0);
		ody_outf(octx, z);
		ody_outf(octx, (float)MIN2(x + ODY_FAST_CLEAR_STRIP, x1));
		ody_outf(octx, (float)y1);
		ody_outf(octx, z);
		ody_out(octx, ODY_END);
		ody_emit_sync_long(octx);
	}
}

/* the clear rectangle of one pass into the selected buffers */
static void ody_clear_pass(struct gl_context *ctx, uint32_t masks, bool fast)
{
	struct ody_context *octx = ody_context(ctx);
	struct gl_framebuffer *fb = ctx->DrawBuffer;
	const GLfloat *c = ctx->Color.ClearColor.f;
	struct ody_hw *s;
	float z;
	int ox, oy;

	ody_validate(ctx);
	/* after the validation: it would take the mark back */
	s = ody_hw_oob(octx);
	z = (float)((double)ody_window_to_norm_eye_z(&octx->xf, (float)ctx->Depth.Clear) *
		    ODY_DEPTH_SCALE);
	ody_window_origin(octx, octx->target, &ox, &oy);

	ody_emit_sync(octx);
	ody_px_scissor(octx);
	ody_cmd_space(octx, 10);
	s->depthfunc = 7;
	s->stencil = (7u << 25) | (2u << 22) | (2u << 19) | (2u << 16) | (0xffu << 8) |
		     (ctx->Stencil.Clear & 0xff);
	s->polymode = 0xa;
	s->enables = 0x0201b200;
	s->enables2 = 0x00002000;
	ody_out(octx, ODY_R_DEPTHFUNC);
	ody_out(octx, s->depthfunc);
	ody_out(octx, ODY_R_STENCIL);
	ody_out(octx, s->stencil);
	ody_out(octx, ODY_R_POLYMODE);
	ody_out(octx, s->polymode);
	ody_out(octx, ODY_R_ENABLES);
	ody_out(octx, s->enables);
	ody_out(octx, ODY_R_ENABLES2);
	ody_out(octx, s->enables2);
	ody_emit_sync_long(octx);
	ody_cmd_space(octx, 6);
	ody_out(octx, ODY_PRE_BUFFER);
	ody_out(octx, ODY_R_BUFFER);
	ody_out(octx, s->buffer[0]);
	ody_out(octx, s->buffer[1]);
	ody_out(octx, s->buffer[2]);
	ody_out(octx, s->buffer[3]);
	ody_emit_sync_after(octx);
	ody_cmd_space(octx, 2 + 2 + 11 + 1);
	s->masks = masks;
	ody_out(octx, ODY_R_MASKS);
	ody_out(octx, s->masks);
	if (fast) {
		const int y1 = oy + ody_target_height(octx, fb);

		/*
		 * as libGLcore before ClearBuffer (gl-scene clear-all, T): the
		 * drawable with the kernel bracket bit 23, the masks, the
		 * application's depth and stencil words back, then the strips
		 */
		ody_emit_sync_long(octx);
		ody_cmd_space(octx, 6 + 10 + 8);
		ody_out(octx, ODY_PRE_BUFFER);
		ody_out(octx, ODY_R_BUFFER);
		ody_out(octx, s->buffer[0]);
		ody_out(octx, s->buffer[1]);
		ody_out(octx, s->buffer[2] | 0x00800000);
		ody_out(octx, s->buffer[3]);
		ody_emit_sync_after(octx);
		s->depthfunc = octx->hw.depthfunc;
		s->stencil = octx->hw.stencil;
		ody_out(octx, ODY_R_MASKS);
		ody_out(octx, s->masks);
		ody_out(octx, ODY_R_POLYMODE);
		ody_out(octx, s->polymode);
		ody_out(octx, ODY_R_DEPTHFUNC);
		ody_out(octx, s->depthfunc);
		ody_out(octx, ODY_R_STENCIL);
		ody_out(octx, s->stencil);
		ody_fast_clear_rects(octx, c, z, ox, y1 - (int)fb->Height, ox + (int)fb->Width, y1);
		ody_cmd_space(octx, 6);
		ody_out(octx, ODY_PRE_BUFFER);
		ody_out(octx, ODY_R_BUFFER);
		ody_out(octx, s->buffer[0]);
		ody_out(octx, s->buffer[1]);
		ody_out(octx, s->buffer[2]);
		ody_out(octx, s->buffer[3]);
		ody_emit_sync_after(octx);
		return;
	}
	ody_prim_begin(octx, GL_QUADS);
	ody_out(octx, ODY_CLEAR_RECT);
	ody_outf(octx, CLAMP(c[0], 0.0f, 1.0f));
	ody_outf(octx, CLAMP(c[1], 0.0f, 1.0f));
	ody_outf(octx, CLAMP(c[2], 0.0f, 1.0f));
	ody_outf(octx, CLAMP(c[3], 0.0f, 1.0f));
	/* the framebuffer's rows are the bottom ones of a taller FBO colour object */
	ody_outf(octx, (float)ox);
	ody_outf(octx, (float)(oy + ody_target_height(octx, fb) - (int)fb->Height));
	ody_outf(octx, z);
	ody_outf(octx, (float)(ox + (int)fb->Width));
	ody_outf(octx, (float)(oy + ody_target_height(octx, fb)));
	ody_outf(octx, z);
	ody_prim_end(octx);
	ody_emit_sync(octx);
}

/*
 * glClear (3D 9 "Clear", T): depth func ALWAYS, stencil REPLACE with the
 * clear value, the clear masks, then Begin(QUADS) and the clear rectangle
 * with the depth as normalized eye distance (libGLcore __glOdyim_Clear
 * 0xd96702c: WindowToNormalizedEyeZ(ClearDepth) * 8589901824.0, S + T).
 * The scissor register clips the rectangle.  Windows: one pass per logical
 * colour buffer (FRONT_AND_BACK clears both, memory reference 2a.1; one pass
 * with select 5 under ody_frontback_one_pass, variants reference 5c), depth
 * and stencil with the first pass (their main pixel, 2b.4).  The software
 * rasterizer's depth/stencil is cleared too once fallbacks used it.
 */
void ody_clear(struct gl_context *ctx, GLbitfield mask)
{
	struct ody_context *octx = ody_context(ctx);
	struct gl_framebuffer *fb = ctx->DrawBuffer;
	struct ody_renderbuffer *t;
	GLbitfield hw = 0, soft;
	uint32_t cmask, dsmask = 0;
	unsigned i;

	/* the GL mask, as the IRIX references name the cases */
	ody_mark(octx, "clear 0x%x",
		 (mask & BUFFER_BITS_COLOR ? GL_COLOR_BUFFER_BIT : 0) |
		 (mask & BUFFER_BIT_DEPTH ? GL_DEPTH_BUFFER_BIT : 0) |
		 (mask & BUFFER_BIT_STENCIL ? GL_STENCIL_BUFFER_BIT : 0) |
		 (mask & BUFFER_BIT_ACCUM ? GL_ACCUM_BUFFER_BIT : 0));
	ody_prepare_render(octx);
	/* a full colour clear makes a render-to-texture board copy valid */
	if (fb && _mesa_is_user_fbo(fb) && fb->_NumColorDrawBuffers == 1 &&
	    fb->_ColorDrawBuffers[0] && fb->_ColorDrawBuffers[0]->ClassID == ODY_RB_CLASS &&
	    fb->_ColorDrawBufferIndexes[0] >= 0 &&
	    (mask & (1u << fb->_ColorDrawBufferIndexes[0]))) {
		struct ody_renderbuffer *orb = ody_renderbuffer(fb->_ColorDrawBuffers[0]);

		if (orb->rtt_image && orb->bo && !orb->board_valid && fb->_Xmin == 0 &&
		    fb->_Ymin == 0 && fb->_Xmax == (int)fb->Width && fb->_Ymax == (int)fb->Height &&
		    GET_COLORMASK(ctx->Color.ColorMask, 0) == 0xf) {
			orb->board_valid = true;
			ody_update_target(octx);
		}
	}
	ody_update_fallbacks(ctx);
	t = octx->target;
	cmask = (ctx->Color.ColorMask & 0x1 ? 1u << 20 : 0) |
		(ctx->Color.ColorMask & 0x2 ? 1u << 21 : 0) |
		(ctx->Color.ColorMask & 0x4 ? 1u << 22 : 0) |
		(ctx->Color.ColorMask & 0x8 ? 1u << 23 : 0);
	if (t && !(octx->fallback & ODY_FALLBACK_NO_BOARD)) {
		for (i = 0; i < fb->_NumColorDrawBuffers; i++) {
			struct gl_renderbuffer *rb = fb->_ColorDrawBuffers[i];
			const int idx = fb->_ColorDrawBufferIndexes[i];

			if (!rb || idx < 0 || !(mask & (1u << idx)))
				continue;
			if (ody_renderbuffer(rb) == t ||
			    (ody_rb_window(t) && ody_renderbuffer(rb)->bo == t->bo))
				hw |= 1u << idx;
		}
		/* FBOs: depth/stencil paired with the colour object (3D 12n), else swrast buffers */
		if ((mask & BUFFER_BIT_DEPTH) && fb->Visual.depthBits &&
		    (!t->fbo || ody_rb_ds_board(octx, ody_fb_ds(fb, BUFFER_DEPTH)))) {
			hw |= BUFFER_BIT_DEPTH;
			dsmask |= ctx->Depth.Mask ? 1u << 24 : 0;
		}
		if ((mask & BUFFER_BIT_STENCIL) && fb->Visual.stencilBits &&
		    (!t->fbo || ody_rb_ds_board(octx, ody_fb_ds(fb, BUFFER_STENCIL)))) {
			hw |= BUFFER_BIT_STENCIL;
			dsmask |= (ctx->Stencil.WriteMask[0] & 0xff) << 12;
		}
	}
	/* 24-bit accumulation on the board (odyssey_accum.c) */
	if ((mask & BUFFER_BIT_ACCUM) && ody_accum_clear(ctx))
		mask &= ~BUFFER_BIT_ACCUM;
	/* other colour buffers and the host-only depth/stencil */
	soft = mask & ~hw;
	if (octx->soft_depth_used) {
		if (!ody_rb_ds_board(octx, ody_fb_ds(fb, BUFFER_DEPTH)))
			soft |= mask & BUFFER_BIT_DEPTH;
		if (!ody_rb_ds_board(octx, ody_fb_ds(fb, BUFFER_STENCIL)))
			soft |= mask & BUFFER_BIT_STENCIL;
	}

	if (hw) {
		GLbitfield todo = hw & BUFFER_BITS_COLOR;
		bool first = true;
		/*
		 * libGLcore's fast clear gate (0xd967584..6bc, S): colour with
		 * every write bit, the depth and stencil the window has with full
		 * masks (stencil all or none), area >= threshold (10000 on A);
		 * traced only for the single-buffered visual with depth (variants
		 * §5, T): a double-buffered window without depth stopped the board
		 * (piglit dlist-fdo31590)
		 */
		const int area = (fb->_Xmax - fb->_Xmin) * (fb->_Ymax - fb->_Ymin);
		const unsigned sm = ctx->Stencil.WriteMask[0] & 0xff;
		bool fast = ody_rb_window(t) && !t->double_buffered && fb->Visual.depthBits &&
			    !ody_buzz_b(octx->screen) && cmask == 0x00f00000 &&
			    (hw & BUFFER_BITS_COLOR) && area >= 10000 &&
			    (!fb->Visual.depthBits || ((hw & BUFFER_BIT_DEPTH) && ctx->Depth.Mask)) &&
			    (!fb->Visual.stencilBits || ((hw & BUFFER_BIT_STENCIL) && (sm == 0xff || !sm)));

		if (fast && octx->screen->fast_clear_off)
			fast = false;

		ody_sync_framebuffer(octx, fb, false);
		for (i = 0; i < BUFFER_COUNT; i++) {
			struct ody_renderbuffer *rb;
			uint32_t sel;
			unsigned j;

			if (!(todo & (1u << i)))
				continue;
			rb = ody_renderbuffer(fb->Attachment[i].Renderbuffer);
			sel = ody_rb_window(t) ? rb->logical : octx->draw_buffers;
			/* stereo windows: both eyes of the front or the back in one pass (3D 12) */
			for (j = i; j < BUFFER_COUNT; j++) {
				struct ody_renderbuffer *o;

				if (!(todo & (1u << j)))
					continue;
				o = ody_renderbuffer(fb->Attachment[j].Renderbuffer);
				/* front and back in one pass where FRONT_AND_BACK primitives are */
				if (j != i && (!ody_rb_window(t) ||
					       (!ody_frontback_one_pass(octx, t) &&
						!(o->logical & ODY_BUF_FRONT) != !(rb->logical & ODY_BUF_FRONT))))
					continue;
				sel |= ody_rb_window(t) ? o->logical : 0;
				ody_rb_sync_board(octx, o);
				o->board_dirty = true;
				ody_rb_invalidate_host(o);
				todo &= ~(1u << j);
			}
			ody_cmd_select(octx, octx->draw_bo, octx->read_bo, sel);
			ody_clear_pass(ctx, cmask | (first ? dsmask : 0), fast && first);
			first = false;
		}
		/* depth/stencil without colour */
		if (first) {
			ody_cmd_select(octx, octx->draw_bo, octx->read_bo, octx->draw_buffers);
			ody_clear_pass(ctx, dsmask, false);
		}
		if (hw & BUFFER_BIT_DEPTH)
			ody_rb_invalidate_host(ody_fb_ds(fb, BUFFER_DEPTH));
		if (hw & BUFFER_BIT_STENCIL)
			ody_rb_invalidate_host(ody_fb_ds(fb, BUFFER_STENCIL));
	}
	if (soft)
		_swrast_Clear(ctx, soft);
}
