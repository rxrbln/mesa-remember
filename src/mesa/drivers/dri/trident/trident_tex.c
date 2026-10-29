// SPDX-License-Identifier: MIT
/*
 * Texture support for the Trident classic DRI driver.
 * Copyright 2026 René Rebe <rene@exactco.de>
 *
 * Hardware texturing (GE 0x2340-0x2368 block, formats in docs/trident-3d/
 * 3D-NOTES) is a later milestone; until then textured rendering drops to
 * swrast (see TRIDENT_FALLBACK_TEXTURE in trident_state.c), so the standard
 * Mesa texture image path is all that is needed here.
 */
#include "main/mtypes.h"
#include "trident_context.h"
#include "trident_tex.h"

void tridentInitTextureFuncs(struct dd_function_table *functions)
{
	/* Mesa defaults (from _mesa_init_driver_functions) store texture
	 * images in main memory for swrast; nothing chip-specific yet.
	 */
	(void)functions;
}
