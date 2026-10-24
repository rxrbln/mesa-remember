/* Copyright (C) 2026 René Rebe <rene@exactco.de> */

#ifndef _FFB_BITMAP_H
#define _FFB_BITMAP_H

#include "main/mtypes.h"

extern void ffbDDBitmap(struct gl_context *ctx, GLint px, GLint py,
			GLsizei width, GLsizei height,
			const struct gl_pixelstore_attrib *unpack,
			const GLubyte *bitmap);

#endif /* !(_FFB_BITMAP_H) */
