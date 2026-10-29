/* SPDX-License-Identifier: MIT */
/* Copyright 2026 René Rebe <rene@exactco.de> */
#ifndef __TRIDENT_IOCTL_H__
#define __TRIDENT_IOCTL_H__

#include "trident_context.h"

void tridentInitIoctlFuncs(struct dd_function_table *functions);
void tridentFlushVertices(tridentContextPtr tmesa);
GLboolean tridentReserveKind(tridentContextPtr tmesa, GLuint kind, GLuint ndw);
void tridentQueueMulti(tridentContextPtr tmesa, const uint32_t *w1, unsigned n1,
		       const uint32_t *ws, unsigned ns, const uint32_t *wf,
		       unsigned nf);
void tridentEmitStrip(tridentContextPtr tmesa, const struct tr_setup_strip *k,
		      const uint32_t *w);
void tridentFlushCmdBuf(tridentContextPtr tmesa);
GLboolean tridentReserveVertices(tridentContextPtr tmesa, GLuint ndw);
void tridentWaitRenderbuffer(tridentContextPtr tmesa,
			     struct trident_renderbuffer *rb, GLbitfield mode);

#endif
