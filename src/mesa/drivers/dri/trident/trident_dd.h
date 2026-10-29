/* SPDX-License-Identifier: MIT */
/* Copyright 2026 René Rebe <rene@exactco.de> */
#ifndef __TRIDENT_DD_H__
#define __TRIDENT_DD_H__

#include "main/dd.h"

extern void tridentInitDriverFuncs(struct dd_function_table *functions);
extern const char *tridentGetRendererString(void);

#endif
