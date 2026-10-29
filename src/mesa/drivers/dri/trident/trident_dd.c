// SPDX-License-Identifier: MIT
/* Copyright 2026 René Rebe <rene@exactco.de> */
#include <string.h>

#include "main/context.h"
#include "utils.h"

#include "trident_context.h"
#include "trident_dd.h"

const char *tridentGetRendererString(void)
{
	static char buffer[128];

	driGetRendererString(buffer, "Trident 3DImage 9750/9850", 0);
	strcat(buffer, " DRI2");
	return buffer;
}

static const GLubyte *tridentDDGetString(struct gl_context *ctx, GLenum name)
{
	switch (name) {
	case GL_VENDOR:
		return (const GLubyte *)"René Rebe";
	case GL_RENDERER:
		return (const GLubyte *)tridentGetRendererString();
	default:
		return NULL;
	}
}

void tridentInitDriverFuncs(struct dd_function_table *functions)
{
	functions->GetString = tridentDDGetString;
}
