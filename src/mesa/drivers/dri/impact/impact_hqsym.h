/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 *
 * HQ microcode symbols of the loaded .u file (Mesa impact driver and
 * xf86-video-impact keep identical copies).  Index n is the .u word at byte
 * 0x2c + 4n, libGLcore SYMBOL_LOCATION + 4n, kernel IMPACT_PARAM_GE_SYMBOL(n)
 * (3D command reference §9.1).  Values in the comments: hq3.u / HQ4 of IRIX
 * 6.5.22; readers from u-symbols-read.txt [T] or the disassembly [S].
 * Include impact_drm.h first (IMPACT_UCODE_*).
 */
#ifndef IMPACT_HQSYM_H
#define IMPACT_HQSYM_H

#include <stdbool.h>
#include <stdint.h>

/* unused .u table words */
#define IMPACT_HQSYM_UNUSED 0xbeefdeadu

/* field, .u index, offset added by the vendor client */
#define IMPACT_HQSYM_LIST(X) \
   /* RE register-list tags (__glMgrasWrite, __glMgrRSSRegShadow) */ \
   X(tag_111, 53, 0)	/* 0x1f8 / 0x284 texmode1, mgrTM_SendTexmode1 */ \
   X(tag_142, 7, 0)	/* 0x20a / 0x296 __glMgrim_TexEnvfv */ \
   X(tag_143, 8, 0)	/* 0x20c / 0x298 */ \
   X(tag_153, 21, 0)	/* 0x226 / 0x2b2 xfrsize, GetPixels* */ \
   X(tag_154, 22, 0)	/* 0x228 / 0x2b4 __glMgrInitHostToRSS */ \
   X(tag_155, 23, 0)	/* 0x22a / 0x2b6 */ \
   X(tag_46, 26, 0)	/* 0x28e / 0x31a blockxy_start, GetPixels* */ \
   X(tag_47, 27, 0)	/* 0x290 / 0x31c blockxy_end */ \
   X(tag_180, 54, 0)	/* 0x262 / 0x2ee mgrTM_DrawSetup */ \
   X(tag_181, 55, 0)	/* 0x264 / 0x2f0 mgrTM_DoTexLoad */ \
   X(tag_183, 57, 0)	/* 0x268 / 0x2f4 */ \
   X(tag_184, 58, 0)	/* 0x26a / 0x2f6 __glMgrim_TexParameterfv */ \
   X(tag_185, 59, 0)	/* 0x26c / 0x2f8 */ \
   X(tag_18a, 64, 0)	/* 0x274 / 0x300 */ \
   X(tag_18b, 65, 0)	/* 0x276 / 0x302 Global_TM_Interface */ \
   X(tag_18c, 66, 0)	/* 0x278 / 0x304 */ \
   X(tag_190, 67, 0)	/* 0xbc6 / 0xc52 mgrTM_Init [S] */ \
   X(tag_1a0, 72, 0)	/* 0x27c / 0x308 */ \
   X(tag_1a1, 73, 0)	/* 0x27e / 0x30a mgrTM_SendTlMode */ \
   X(tag_1a2, 74, 0)	/* 0x280 / 0x30c mgrTM_DoTexLoad */ \
   /* texture slot table 0xec10 words 0/1 (mgrTM_DrawSetup) */ \
   X(slot_sel, 67, 0)	/* 0xbc6 / 0xc52 */ \
   X(slot_level, 68, 0)	/* 0xbc7 / 0xc53 */ \
   X(slot_mip, 70, 0)	/* 0xbd0 / 0xc5c */ \
   /* 0xed08 DrawBuffer / ReadBuffer [S] */ \
   X(draw_sel, 152, 0)	/* 0xb89 / 0xc15 */ \
   X(read_sel, 28, 0)	/* 0xb8a / 0xc16 */ \
   /* ERAM 0xcd targets */ \
   X(pix_mode, 243, 0)	/* 0x292 / 0x31e __glMgrSendPixels, DoReadPixels */ \
   X(pp_i2f, 184, 0)	/* 0xd05 / 0xd91 I2F */ \
   X(pp_i2f2, 185, 0)	/* 0xd0b / 0xd97 I2F after the LUT */ \
   X(pp_scale_bias, 109, 0)	/* 0xc68 / 0xcf4 */ \
   X(pp_lut, 112, 0)	/* 0xcbf / 0xd4b */ \
   X(pp_map_clamp, 189, 0)	/* 0xd23 / 0xdaf map scale, depth clamp */ \
   X(pp_clamp, 193, 0)	/* 0xd67 / 0xdf3 __glMgrInitClampState */ \
   X(pp_xzoom, 276, 0)	/* 0xd90 / 0xe1c __glMgrInitXZoomState */ \
   X(pp_rect, 296, 0)	/* 0xda8 / 0xe34 __glMgrInitHostToTE */ \
   X(pp_send, 301, 0)	/* 0xdb7 / 0xe43 __glMgrSendPixels */ \
   X(tex_load, 296, 9)	/* 0xdb1 / 0xe3d mgrTM_DoTexLoad [S] */ \
   /* CRAM 0x80 targets */ \
   X(pp_chain, 103, 0)	/* 0x13b __glMgrBuildChain */ \
   X(pp_chain_end, 242, 0)	/* 0x132 */ \
   X(pp_cmat, 119, 0)	/* 0x1b4 colour matrix */ \
   X(pp_cleanup, 105, 0)	/* 0x187 __glMgrInitCleanupState */ \
   X(pp_store, 258, 0)	/* 0x19b */ \
   X(pp_pack, 106, 0)	/* 0x1ef __glMgrInitPackingState */ \
   X(pp_expand, 104, 0)	/* 0x1d6 __glMgrInitExpandState */ \
   X(pp_ci_tail, 107, 0)	/* 0x1d6 __glMgrBuildCIChainTail */ \
   X(pp_ci_head, 205, 0)	/* 0x1e0 __glMgrBuildCIChainHead */ \
   X(pp_compress, 212, 0)	/* 0x193 */ \
   X(pp_yzoom, 145, 0)	/* 0x18e */ \
   X(pp_host_zoom, 145, 3)	/* 0x191 __glMgrInitHostToRSS [S] */ \
   X(pp_shift_add, 108, 0)	/* 0x1c9 */ \
   X(pp_fast, 244, 0)	/* 0x19c __glMgrFastSendPixels */ \
   /* GE entries of the pixel-path chains (__glMgrInitPixelPath) */ \
   X(ent219, 219, 0)	/* 0x1ac4 */ \
   X(ent222, 222, 0)	/* 0x156a */ \
   X(ent223, 223, 0)	/* 0x3e65 */ \
   X(ent226, 226, 0)	/* 0x1655 */ \
   X(ent227, 227, 0)	/* 0x268a */ \
   X(ent229, 229, 0)	/* 0x1f44 */ \
   X(ent230, 230, 0)	/* 0x1a3e */ \
   X(ent232, 232, 0)	/* 0x1e3e */ \
   X(ent233, 233, 0)	/* 0x1865 */ \
   X(ent234, 234, 0)	/* 0x352d store */ \
   X(ent235, 235, 0)	/* 0x3663 Y-zoom store */ \
   X(ent237, 237, 0)	/* 0x399a */ \
   X(ent277, 277, 0)	/* 0x3ef5 X-zoom stage */ \
   X(ent286, 286, 0)	/* 0x3715 */ \
   X(ent287, 287, 0)	/* 0x374a */ \
   /* 0x8d20 word 6 transfer entries (__glMgrSendPixels) */ \
   X(xfer_draw, 297, 0)	/* 0x49d0 */ \
   X(xfer_tex, 298, 0)	/* 0x511a */

/* host component layouts of the I2F / expand words */
enum { IMPACT_HQ_HOST_L, IMPACT_HQ_HOST_LA, IMPACT_HQ_HOST_RGB, IMPACT_HQ_HOST_NUM };

struct impact_hq {
#define IMPACT_HQSYM_FIELD(name, n, add) uint32_t name;
   IMPACT_HQSYM_LIST(IMPACT_HQSYM_FIELD)
#undef IMPACT_HQSYM_FIELD
   unsigned set;	/* IMPACT_UCODE_* */
   /* stage-block words that are no .u symbol, per microcode set; false:
    * the set has no traced values and the pixel path is refused
    */
   bool pp;
   uint32_t pp_word;			/* 0x50c / 0x464 */
   uint32_t i2f_host[IMPACT_HQ_HOST_NUM];	/* I2F word 1 */
   uint32_t expand_host[IMPACT_HQ_HOST_NUM];	/* expand word 6 */
};

/* [T values: hq3-* (hq3.u client on hq3.bin/ge11.bin, GE revision 1) and
 * every HQ4-client capture; I: that they follow the microcode set]
 */
static const struct impact_hq_traced {
   unsigned set;
   uint32_t pp_word, i2f_host[IMPACT_HQ_HOST_NUM], expand_host[IMPACT_HQ_HOST_NUM];
} impact_hq_traced[] = {
   { IMPACT_UCODE_PLAIN, 0x50c, { 0x424a, 0x41a8, 0x4106 },
     { 0xfffffc34, 0xfffffd78, 0xfffffebc } },
   { IMPACT_UCODE_REVB_HQ4, 0x464, { 0x420c, 0x417e, 0x40f2 },
     { 0xfffffcb0, 0xfffffdcc, 0xfffffee4 } },
};

/* Resolves the symbols of the 512-word .u table sym; false when one used
 * slot is unused in the file
 */
static inline bool
impact_hq_resolve(struct impact_hq *hq, const uint32_t *sym, unsigned set)
{
   unsigned i, j;

#define IMPACT_HQSYM_SET(name, n, add) \
   if (sym[n] == IMPACT_HQSYM_UNUSED) \
      return false; \
   hq->name = sym[n] + (add);
   IMPACT_HQSYM_LIST(IMPACT_HQSYM_SET)
#undef IMPACT_HQSYM_SET
   hq->set = set;
   hq->pp = false;
   for (i = 0; i < sizeof(impact_hq_traced) / sizeof(impact_hq_traced[0]); i++) {
      const struct impact_hq_traced *t = &impact_hq_traced[i];

      if (t->set != set)
         continue;
      hq->pp = true;
      hq->pp_word = t->pp_word;
      for (j = 0; j < IMPACT_HQ_HOST_NUM; j++) {
         hq->i2f_host[j] = t->i2f_host[j];
         hq->expand_host[j] = t->expand_host[j];
      }
      break;
   }
   return true;
}

#endif
