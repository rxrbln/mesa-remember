/* SPDX-License-Identifier: MIT */
/* Copyright 2026 René Rebe <rene@exactco.de> */
#ifndef __TGA_SCREEN_H__
#define __TGA_SCREEN_H__

#include <stdint.h>
#include "util/xmlconfig.h"
#include "tga_bo.h"

typedef struct tga_screen {
	int chipset;			/* PCI device ID 0x0004 TGA, 0x000d TGA2 */
	int revision;
	int board;			/* TGA_BOARD_* */
	int cpp;			/* of the display: 1 (3/3/2) or 4 */
	int full_spans;			/* TGA_SPAN_FULL, kernel 1.1 */
	uint64_t vram_size;		/* video memory for buffer objects */
	uint64_t vram_avail;		/* of it beside the display reservation */
	__DRIscreen *driScreen;
	struct tga_bo_manager bom;
	driOptionCache optionCache;
} tgaScreenRec, *tgaScreenPtr;

const __DRIextension **__driDriverGetExtensions_tga(void);

#endif
