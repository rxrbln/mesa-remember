/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 */

/**
 * \file sis315_stream.h
 * Command stream builder: register writes, vertex bursts, 2D packets and
 * buffer address relocations, plus the per chip command sequences.
 */

#ifndef SIS315_STREAM_H
#define SIS315_STREAM_H

#include "sis315_hw.h"

/* Address dword at dw, the kernel adds the address of bo + offset */
struct sis315_reloc {
   uint32_t dw;
   uint32_t bo;		/* buffer list index of the submission */
   uint32_t offset;
   uint32_t pad;
};

#define SIS315_RELOC_NO_BO	0xffffffffu

struct sis315_stream {
   uint32_t *buf;
   unsigned used;	/* dwords */
   unsigned size;
   struct sis315_reloc *relocs;
   unsigned nr_relocs;
   unsigned max_relocs;
   bool oom;
};

void sis315_stream_init(struct sis315_stream *s);
void sis315_stream_fini(struct sis315_stream *s);
void sis315_stream_reset(struct sis315_stream *s);
bool sis315_stream_reserve(struct sis315_stream *s, unsigned ndw);

static inline void
sis315_out(struct sis315_stream *s, uint32_t v)
{
   if (s->used == s->size && !sis315_stream_reserve(s, 1))
      return;
   s->buf[s->used++] = v;
}

static inline void
sis315_reg(struct sis315_stream *s, uint32_t reg, uint32_t val)
{
   if (s->used + 2 > s->size && !sis315_stream_reserve(s, 2))
      return;
   s->buf[s->used++] = SIS315_PKT_REG(reg);
   s->buf[s->used++] = val;
}

/* Address register write, the value dword holds only the flag bits */
void sis315_reloc(struct sis315_stream *s, uint32_t reg, unsigned bo,
                  uint32_t offset, uint32_t flags);

/* Vertex burst: returns the payload pointer, the length is patched at the end */
unsigned sis315_burst_begin(struct sis315_stream *s);
uint32_t *sis315_burst_alloc(struct sis315_stream *s, unsigned ndw);
void sis315_burst_end(struct sis315_stream *s, unsigned start);
/*
 * Next primitive of the open group (the D3D HAL's chunk sequence): ends
 * the burst and the list, writes 0x8ae8 = prim, returns the new burst
 */
unsigned sis315_burst_next(struct sis315_stream *s, const struct sis315_chip *chip,
                           unsigned start, uint32_t prim);
/* Worst case stream dwords of sis315_burst_next */
static inline unsigned
sis315_burst_next_dwords(const struct sis315_chip *chip)
{
   return 1 + (sis315_is_330(chip) ? 2 : 8) + 2 + 2;
}

/*
 * Indexed burst into the vertices at bo + offset: 0x8ae0 = stride and the
 * count (patched at the end, *count_dw), 0x8ae8 = prim, 0x8ac0, 0x8ac8,
 * 0x8ad0 = 1, the burst header.  Indices go in with sis315_idx_put.
 */
unsigned sis315_idx_begin(struct sis315_stream *s, uint32_t stride,
                          uint32_t prim, unsigned bo, uint32_t offset,
                          unsigned *count_dw);
void sis315_idx_end(struct sis315_stream *s, unsigned start, unsigned count_dw,
                    unsigned n);
/* Index n of the open burst, the stream has room for it */
static inline void
sis315_idx_put(struct sis315_stream *s, unsigned n, uint32_t i)
{
   if (n & 1)
      s->buf[s->used - 1] |= i << 16;
   else
      s->buf[s->used++] = i;
}
/* Packet mode after the end of list of the last indexed burst */
void sis315_emit_packet_mode(struct sis315_stream *s, uint32_t stride);
/* One indexed group of n indices in bursts of SIS315_IDX_MAX (host tests) */
void sis315_emit_indexed(struct sis315_stream *s, const struct sis315_chip *chip,
                         uint32_t stride, uint32_t prim, unsigned bo,
                         uint32_t offset, const uint16_t *idx, unsigned n);

/* NIL padding to a multiple of n dwords */
void sis315_pad(struct sis315_stream *s, unsigned n);

/* A buffer of the submission as seen by the engine */
struct sis315_surface {
   unsigned bo;
   uint32_t offset;	/* in the buffer object */
   unsigned pitch;	/* bytes */
   unsigned width, height;
   unsigned cpp;
};

/* Per frame state block (TRACE-NOTES "Command stream structure") */
struct sis315_frame {
   uint32_t en0, en1;
   uint32_t zset;	/* 0x8b08 without the pitch */
   uint32_t zmask;
   uint32_t alpha;
   uint32_t rop;	/* 0x8b20 [27:24] */
   uint32_t cmask;
   uint32_t fog, fog_p0, fog_p1, fog_density;
   uint32_t blend, blend_color;
   uint32_t stencil, stencil_op;
   unsigned clip_x0, clip_x1, clip_y0, clip_y1;	/* inclusive */
   bool alpha_test, fog_en, blend_en, stencil_en;
   struct sis315_surface color;
   struct sis315_surface depth;
   enum sis315_zfmt zfmt;
   bool has_depth;
   /* Coarse Z (3D-NOTES "Coarse Z"): buffer, 8a98 pitch, 8a9c, 8aa4 */
   bool cz;
   bool cz_zwrite;	/* 8a84 bit 27: depth test with depth writes */
   unsigned cz_bo;
   uint32_t cz_pitch, cz_grid, cz_zword;
   /* 315 class layouts: Morton textures, Z swizzle 1 (8a84) / 2 (+ 8b08) */
   bool tex_swizzle;
   unsigned z_swizzle;
};

struct sis315_texunit {
   uint32_t ctl;	/* format, wrap, levels - 1 */
   uint32_t filter;
   uint32_t size;	/* width << 12 | height */
   uint32_t border;
   unsigned nlevels;
   unsigned bo;
   uint32_t level_offset[SIS315_TEX_MAX_LEVELS];
   uint32_t pitch[SIS315_TEX_MAX_LEVELS];	/* bytes */
};

void sis315_emit_init(struct sis315_stream *s, const struct sis315_chip *chip);
void sis315_emit_end_list(struct sis315_stream *s,
                          const struct sis315_chip *chip);
void sis315_emit_clear_cache(struct sis315_stream *s,
                             const struct sis315_chip *chip,
                             uint32_t en0, uint32_t en1);
void sis315_emit_frame(struct sis315_stream *s, const struct sis315_chip *chip,
                       const struct sis315_frame *f);
/* SiSClearCoarseZ (family 0x400): after the Z fill of the whole buffer */
void sis315_emit_cz_clear(struct sis315_stream *s, const struct sis315_chip *chip,
                          const struct sis315_frame *f);
void sis315_emit_texunit(struct sis315_stream *s,
                         const struct sis315_chip *chip, unsigned stage,
                         unsigned nstages, const struct sis315_texunit *t);
void sis315_emit_texunit_unused(struct sis315_stream *s, unsigned stage);
void sis315_emit_texenv(struct sis315_stream *s, const struct sis315_chip *chip,
                        unsigned nstages, uint32_t env_color,
                        const uint32_t *color, const uint32_t *alpha);
void sis315_emit_vtxfmt(struct sis315_stream *s, const struct sis315_chip *chip,
                        uint32_t prim, const struct sis315_vtxfmt *fmt);

/* Clear by two triangles; zmask 0 leaves Z and stencil alone */
struct sis315_clear3d {
   bool color;
   uint32_t cmask;	/* 0x8b24 */
   uint32_t argb;
   uint32_t zmask;	/* 0x8b0c */
   float depth;
   uint8_t stencil;
   unsigned x, y, w, h;	/* top-down */
};

void sis315_emit_clear3d(struct sis315_stream *s, const struct sis315_chip *chip,
                         const struct sis315_frame *f,
                         const struct sis315_clear3d *c);

/*
 * glBitmap quad (SiSBitmap, SiSSetBitmapTex / SiSUnSetBitmapTex): A1R5G5B5
 * mask texture in stage 0, top-down window rectangle, colour per vertex;
 * spec adds the specular dword (fog factor in alpha) to the vertex.
 */
struct sis315_bitmap {
   unsigned bo;
   uint32_t offset;
   unsigned texw, texh;	/* powers of two, texw >= 8 */
   float x0, x1;	/* left, right */
   float ybot, ytop;	/* ybot > ytop */
   float s1, t1;	/* texture extent of the quad */
   float z;
   uint32_t color;
   bool spec;
   uint32_t specular;
};

#define SIS315_BITMAP_TEXFMT		0x62u	/* A1R5G5B5, 0 or 0xffff */

void sis315_emit_bitmap(struct sis315_stream *s, const struct sis315_chip *chip,
                        const struct sis315_frame *f,
                        const struct sis315_bitmap *b);

#endif
