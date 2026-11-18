// SPDX-License-Identifier: MIT
/* Copyright 2026 René Rebe <rene@exactco.de> */
#include <string.h>

#include "main/context.h"
#include "utils.h"

#include "tga_context.h"

const char *tgaGetRendererString(tgaScreenPtr screen)
{
	static char buffer[128];

	driGetRendererString(buffer, screen && screen->chipset == 0x000d ?
			     "DEC TGA2 (PowerStorm 3D30/4D20)" : "DEC TGA (ZLXp-E)", 0);
	strcat(buffer, " DRI2");
	return buffer;
}

static const GLubyte *tgaDDGetString(struct gl_context *ctx, GLenum name)
{
	switch (name) {
	case GL_VENDOR:
		return (const GLubyte *)"René Rebe";
	case GL_RENDERER:
		return (const GLubyte *)tgaGetRendererString(TGA_CONTEXT(ctx)->screen);
	default:
		return NULL;
	}
}

void tgaInitDriverFuncs(struct dd_function_table *functions)
{
	functions->GetString = tgaDDGetString;
	functions->Bitmap = tgaBitmap;
}
