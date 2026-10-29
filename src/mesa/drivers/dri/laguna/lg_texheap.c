/*
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 *
 * Video memory texture heap of the CL-GD5465 DRI2 driver.  Textures are
 * rectangles at the global pitch; a buffer object per texture would take
 * whole pitch rows on 32 line boundaries (a 64x64 texture 80 KB), so the
 * textures share pages: shelves of power of two heights, each a first fit
 * list of byte ranges.  A freed rectangle may still be read by queued
 * rendering: it becomes free two frames later (one context) or once its
 * page is idle.
 */

#include <stdlib.h>
#include <string.h>

#include "util/u_atomic.h"
#include "util/u_math.h"

#include "lg_context.h"
#include "lg_ioctl.h"
#include "lg_texheap.h"

/* Page height for textures up to 128 lines: 160 KB at pitch 1280 */
#define LG_TEX_PAGE_LINES	128
#define LG_TEX_SPAN_ALIGN	32

static bool
lgSpanGrow( struct lg_tex_span **spans, unsigned *nr, unsigned *max )
{
   if (*nr == *max) {
      unsigned m = MAX2( *max * 2, 8 );
      struct lg_tex_span *s = realloc( *spans, m * sizeof(*s) );

      if (!s)
	 return false;
      *spans = s;
      *max = m;
   }
   return true;
}

/* Free list kept sorted by x, neighbours merged */
static bool
lgShelfRelease( struct lg_tex_shelf *sh, unsigned x, unsigned w )
{
   unsigned i;

   for (i = 0; i < sh->nr_free && sh->free[i].x < x; i++)
      ;
   if (i > 0 && sh->free[i - 1].x + sh->free[i - 1].w == x) {
      sh->free[i - 1].w += w;
      if (i < sh->nr_free && x + w == sh->free[i].x) {
	 sh->free[i - 1].w += sh->free[i].w;
	 memmove( &sh->free[i], &sh->free[i + 1],
		  (sh->nr_free - i - 1) * sizeof(*sh->free) );
	 sh->nr_free--;
      }
      return true;
   }
   if (i < sh->nr_free && x + w == sh->free[i].x) {
      sh->free[i].x = x;
      sh->free[i].w += w;
      return true;
   }
   if (!lgSpanGrow( &sh->free, &sh->nr_free, &sh->max_free ))
      return false;
   memmove( &sh->free[i + 1], &sh->free[i],
	    (sh->nr_free - i) * sizeof(*sh->free) );
   sh->free[i].x = x;
   sh->free[i].w = w;
   sh->nr_free++;
   return true;
}

static int
lgShelfTake( struct lg_tex_shelf *sh, unsigned w )
{
   unsigned i;

   for (i = 0; i < sh->nr_free; i++) {
      if (sh->free[i].w >= w) {
	 const unsigned x = sh->free[i].x;

	 sh->free[i].x += w;
	 sh->free[i].w -= w;
	 if (!sh->free[i].w) {
	    memmove( &sh->free[i], &sh->free[i + 1],
		     (sh->nr_free - i - 1) * sizeof(*sh->free) );
	    sh->nr_free--;
	 }
	 sh->live++;
	 return x;
      }
   }
   return -1;
}

static bool
lgPageIdle( struct lg_context *lmesa, struct lg_tex_page *pg )
{
   return !lg_cmdbuf_references( &lmesa->cmdbuf, pg->bo ) &&
	  !lg_bo_busy( pg->bo );
}

/* Pending ranges whose rendering is done become free */
static void
lgPageReclaim( struct lg_context *lmesa, struct lg_tex_heap *heap,
	       struct lg_tex_page *pg, bool idle )
{
   unsigned i, n = 0;

   if (!pg->nr_pending)
      return;
   if (!idle)
      idle = lgPageIdle( lmesa, pg );
   for (i = 0; i < pg->nr_pending; i++) {
      struct lg_tex_span *sp = &pg->pending[i];

      if (idle || (heap->contexts == 1 && heap->frame - sp->frame >= 2)) {
	 if (lgShelfRelease( &pg->shelves[sp->shelf], sp->x, sp->w ))
	    continue;
      }
      pg->pending[n++] = *sp;
   }
   pg->nr_pending = n;
}

static bool
lgPageEmpty( const struct lg_tex_page *pg )
{
   unsigned i;

   if (pg->nr_pending)
      return false;
   for (i = 0; i < pg->nr_shelves; i++)
      if (pg->shelves[i].live)
	 return false;
   return true;
}

/* Shelves without rectangles at the end of the page (all of them on an
 * empty page) are dropped, the space takes shelves of any height again
 */
static void
lgPageTrim( struct lg_tex_page *pg )
{
   while (pg->nr_shelves) {
      struct lg_tex_shelf *sh = &pg->shelves[pg->nr_shelves - 1];
      unsigned i;

      if (sh->live || sh->nr_free != 1 || sh->free[0].w != pg->pitch)
	 return;
      for (i = 0; i < pg->nr_pending; i++)
	 if (pg->pending[i].shelf == pg->nr_shelves - 1)
	    return;
      free( sh->free );
      pg->top = sh->y;
      pg->nr_shelves--;
   }
}

static void
lgPageDestroy( lgScreenPrivate *screen, struct lg_tex_page *pg )
{
   unsigned i;

   p_atomic_add( &screen->vram_tex, -(int64_t) pg->bo->size );
   lg_bo_unref( pg->bo );
   for (i = 0; i < pg->nr_shelves; i++)
      free( pg->shelves[i].free );
   free( pg->shelves );
   free( pg->pending );
   free( pg );
}

/* A new shelf of h lines in the page, -1 if it does not fit */
static int
lgPageShelf( struct lg_tex_page *pg, unsigned h )
{
   struct lg_tex_shelf *sh;

   if (pg->top + h > pg->lines)
      return -1;
   if (pg->nr_shelves == pg->max_shelves) {
      unsigned m = MAX2( pg->max_shelves * 2, 4 );
      struct lg_tex_shelf *s = realloc( pg->shelves, m * sizeof(*s) );

      if (!s)
	 return -1;
      pg->shelves = s;
      pg->max_shelves = m;
   }
   sh = &pg->shelves[pg->nr_shelves];
   memset( sh, 0, sizeof(*sh) );
   sh->y = pg->top;
   sh->h = h;
   if (!lgShelfRelease( sh, 0, pg->pitch ))
      return -1;
   pg->top += h;
   return pg->nr_shelves++;
}

static bool
lgPageTake( struct lg_tex_page *pg, unsigned h, unsigned w,
	    struct lg_tex_rect *r )
{
   unsigned i;
   int x, s;

   for (i = 0; i < pg->nr_shelves; i++) {
      if (pg->shelves[i].h != h)
	 continue;
      x = lgShelfTake( &pg->shelves[i], w );
      if (x >= 0) {
	 r->page = pg;
	 r->shelf = i;
	 r->x = x;
	 r->w = w;
	 return true;
      }
   }
   s = lgPageShelf( pg, h );
   if (s < 0 || (x = lgShelfTake( &pg->shelves[s], w )) < 0)
      return false;
   r->page = pg;
   r->shelf = s;
   r->x = x;
   r->w = w;
   return true;
}

static bool
lgHeapTake( struct lg_tex_heap *heap, unsigned pitch, unsigned h, unsigned w,
	    struct lg_tex_rect *r )
{
   struct lg_tex_page *pg;

   for (pg = heap->pages; pg; pg = pg->next)
      if (pg->pitch == pitch && lgPageTake( pg, h, w, r ))
	 return true;
   return false;
}

static struct lg_tex_page *
lgPageCreate( struct lg_context *lmesa, unsigned pitch, unsigned lines )
{
   lgScreenPrivate *screen = lmesa->lgScreen;
   struct lg_tex_page *pg = calloc( 1, sizeof(*pg) );

   if (!pg)
      return NULL;
   pg->bo = lg_bo_create( &screen->bom, (uint64_t) lines * pitch,
			  LAGUNA_GEM_DOMAIN_VRAM | LAGUNA_GEM_CREATE_ALIGN32 );
   if (!pg->bo) {
      free( pg );
      return NULL;
   }
   pg->pitch = pitch;
   pg->lines = lines;
   p_atomic_add( &screen->vram_tex, (int64_t) pg->bo->size );
   return pg;
}

void
lgTexHeapInit( struct lg_tex_heap *heap )
{
   memset( heap, 0, sizeof(*heap) );
   simple_mtx_init( &heap->lock, mtx_plain );
}

void
lgTexHeapFini( struct lg_tex_heap *heap )
{
   struct lg_tex_page *pg, *next;

   for (pg = heap->pages; pg; pg = next) {
      unsigned i;

      next = pg->next;
      lg_bo_unref( pg->bo );
      for (i = 0; i < pg->nr_shelves; i++)
	 free( pg->shelves[i].free );
      free( pg->shelves );
      free( pg->pending );
      free( pg );
   }
   heap->pages = NULL;
   simple_mtx_destroy( &heap->lock );
}

void
lgTexHeapFrame( struct lg_tex_heap *heap )
{
   p_atomic_inc( &heap->frame );
}

/**
 * A rectangle of w bytes and h lines (both multiples of the texture
 * alignment) at the pitch.  New pages are made while the heap stays within
 * budget bytes; before failing, pending ranges are waited for.
 */
bool
lgTexHeapAlloc( struct lg_context *lmesa, unsigned pitch, unsigned w,
		unsigned h, uint64_t budget, struct lg_tex_rect *r )
{
   lgScreenPrivate *screen = lmesa->lgScreen;
   struct lg_tex_heap *heap = &screen->texheap;
   const unsigned sh = util_next_power_of_two( MAX2( h, 16 ) );
   struct lg_tex_page *pg, **link;
   bool ok = false, pending = false;

   w = ALIGN( w, LG_TEX_SPAN_ALIGN );
   if (!w || w > pitch)
      return false;

   simple_mtx_lock( &heap->lock );
   if (lgHeapTake( heap, pitch, sh, w, r ))
      goto out;

   /* Reclaim, drop empty pages of an old pitch */
   for (link = &heap->pages; (pg = *link); ) {
      lgPageReclaim( lmesa, heap, pg, false );
      lgPageTrim( pg );
      if (pg->pitch != pitch && lgPageEmpty( pg )) {
	 *link = pg->next;
	 lgPageDestroy( screen, pg );
	 continue;
      }
      pending |= pg->nr_pending > 0;
      link = &pg->next;
   }
   if (lgHeapTake( heap, pitch, sh, w, r ))
      goto out;

   {
      const unsigned lines = MAX2( LG_TEX_PAGE_LINES, sh );

      if ((uint64_t) p_atomic_read( &screen->vram_tex ) +
	  (uint64_t) lines * pitch <= budget &&
	  (pg = lgPageCreate( lmesa, pitch, lines ))) {
	 pg->next = heap->pages;
	 heap->pages = pg;
	 if (lgPageTake( pg, sh, w, r ))
	    goto out;
      }
   }

   /* Wait for the queued rendering of the pending ranges */
   if (pending) {
      lgFlushCmdBuf( lmesa );
      for (pg = heap->pages; pg; pg = pg->next) {
	 if (!pg->nr_pending)
	    continue;
	 lg_bo_wait( pg->bo, 0 );
	 lgPageReclaim( lmesa, heap, pg, true );
	 lgPageTrim( pg );
      }
      if (lgHeapTake( heap, pitch, sh, w, r ))
	 goto out;
   }
   simple_mtx_unlock( &heap->lock );
   return false;

out:
   ok = true;
   simple_mtx_unlock( &heap->lock );
   return ok;
}

/* The range is reused once queued rendering cannot read it anymore */
void
lgTexHeapFree( struct lg_context *lmesa, struct lg_tex_rect *r )
{
   struct lg_tex_heap *heap = &lmesa->lgScreen->texheap;
   struct lg_tex_page *pg = r->page;

   if (!pg)
      return;
   simple_mtx_lock( &heap->lock );
   pg->shelves[r->shelf].live--;
   if (lgSpanGrow( &pg->pending, &pg->nr_pending, &pg->max_pending )) {
      struct lg_tex_span *sp = &pg->pending[pg->nr_pending++];

      sp->shelf = r->shelf;
      sp->x = r->x;
      sp->w = r->w;
      sp->frame = heap->frame;
   }
   simple_mtx_unlock( &heap->lock );
   r->page = NULL;
}
