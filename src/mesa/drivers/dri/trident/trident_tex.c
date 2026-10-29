// SPDX-License-Identifier: MIT
/*
 * Texture support for the Trident classic DRI driver.
 * Copyright 2026 René Rebe <rene@exactco.de>
 *
 * The HW texture-bind register emission is now RE'd and implemented in
 * trident_cmd.c:tr_3d_tex() (base/control/format/dims, from vendor fn
 * 0xB00C6F00 + the §2 object layout), and the texcoord register 0x21CC is
 * resolved.  Textured rendering is still swrast-gated (TRIDENT_FALLBACK_TEXTURE
 * in trident_state.c) because the second-texcoord feed, the mip chain and the
 * palette upload need an on-card trace; this file will build struct tr_texture
 * from the GL texture and lift the fallback once that trace lands.  Until then
 * the standard Mesa texture-image path (swrast) is used.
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
