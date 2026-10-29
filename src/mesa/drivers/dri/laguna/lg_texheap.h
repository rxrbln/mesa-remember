/*
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 * Video memory texture heap of the CL-GD5465 DRI2 driver.
 */

#ifndef LG_TEXHEAP_H
#define LG_TEXHEAP_H

#include <stdbool.h>
#include <stdint.h>
#include "util/simple_mtx.h"

struct lg_bo;
struct lg_context;

/* Free or freed-but-maybe-in-use byte range of a shelf */
struct lg_tex_span {
   unsigned x, w;
   unsigned shelf;		/* pending spans: shelf index */
   unsigned frame;		/* pending spans: heap frame when freed */
};

/* A row of the page of one power of two height, filled by first fit */
struct lg_tex_shelf {
   unsigned y, h;		/* lines */
   unsigned live;		/* allocated rectangles */
   struct lg_tex_span *free;
   unsigned nr_free, max_free;
};

struct lg_tex_page {
   struct lg_bo *bo;
   unsigned pitch, lines, top;	/* top: lines taken by shelves */
   struct lg_tex_shelf *shelves;
   unsigned nr_shelves, max_shelves;
   struct lg_tex_span *pending;
   unsigned nr_pending, max_pending;
   struct lg_tex_page *next;
};

struct lg_tex_heap {
   simple_mtx_t lock;
   struct lg_tex_page *pages;
   unsigned frame;		/* advanced once per frame (lgFlushFrame) */
   unsigned contexts;		/* frame based reuse with a single context */
};

/* A texture's rectangle: x bytes, y lines into the page's buffer object */
struct lg_tex_rect {
   struct lg_tex_page *page;
   unsigned shelf, x, w;
};

void lgTexHeapInit( struct lg_tex_heap *heap );
void lgTexHeapFini( struct lg_tex_heap *heap );
bool lgTexHeapAlloc( struct lg_context *lmesa, unsigned pitch, unsigned w,
                     unsigned h, uint64_t budget, struct lg_tex_rect *r );
void lgTexHeapFree( struct lg_context *lmesa, struct lg_tex_rect *r );
void lgTexHeapFrame( struct lg_tex_heap *heap );

static inline unsigned
lgTexRectOffset( const struct lg_tex_rect *r )
{
   return r->page->shelves[r->shelf].y * r->page->pitch + r->x;
}

#endif
