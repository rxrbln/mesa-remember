/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 */

/**
 * \file sis315_coarsez.h
 * Coarse Z of the depth buffer and depth / stencil clears.
 */

#ifndef SIS315_COARSEZ_H
#define SIS315_COARSEZ_H

#include "sis315_context.h"

/* Coarse Z buffer of the depth buffer for a w x h drawable; new_depth: the
 * depth buffer object was replaced */
void sis315CoarseZUpdate(struct sis315_context *smesa,
                         struct sis315_renderbuffer *drb,
                         unsigned w, unsigned h, bool new_depth);

/* Depth and / or stencil clear of the rectangle (top-down), false when the
 * caller has to fall back to swrast */
bool sis315ClearDepth(struct sis315_context *smesa, GLbitfield mask,
                      unsigned x, unsigned y, unsigned w, unsigned h);

#endif
