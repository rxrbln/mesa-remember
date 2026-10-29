/* SPDX-License-Identifier: MIT */
/* Copyright 2026 René Rebe <rene@exactco.de> */
#ifndef __TRIDENT_SCREEN_H__
#define __TRIDENT_SCREEN_H__

#include <stdint.h>
#include "util/xmlconfig.h"
#include "trident_bo.h"

typedef struct trident_screen {
	int chipset;			/* PCI device ID (0x9750/0x9850)	*/
	uint64_t vram_size;		/* video memory for buffer objects	*/
	uint64_t vram_avail;		/* of it beside the display reservation	*/
	__DRIscreen *driScreen;
	struct trident_bo_manager bom;
	driOptionCache optionCache;
} tridentScreenRec, *tridentScreenPtr;

const __DRIextension **__driDriverGetExtensions_trident(void);

#endif
