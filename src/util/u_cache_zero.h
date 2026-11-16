/*
 * Copyright 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 */

/* Write-only streams into cached memory (vertex buffers): data cache lines
 * that are overwritten completely are established zeroed, without the read
 * the write miss would cost (dcbz on PowerPC).  Elsewhere a no-op.
 */

#ifndef U_CACHE_ZERO_H
#define U_CACHE_ZERO_H

#include <stddef.h>
#include <stdint.h>

#if defined(__powerpc__) && defined(__linux__)
#include <sys/auxv.h>

/* the block dcbz establishes, 0 without a usable one */
static inline uintptr_t
util_cache_zero_line(void)
{
   static uintptr_t line = ~(uintptr_t)0;

   if (line == ~(uintptr_t)0) {
      const uintptr_t l = getauxval(AT_DCACHEBSIZE);

      line = (l >= 16 && !(l & (l - 1))) ? l : 0;
   }
   return line;
}
#endif

/* Zero the cache lines lying completely inside [p, p + size) */
static inline void
util_cache_zero_range(void *p, size_t size)
{
#if defined(__powerpc__) && defined(__linux__)
   const uintptr_t line = util_cache_zero_line();
   uintptr_t a, e;

   if (!line)
      return;
   a = ((uintptr_t)p + line - 1) & ~(line - 1);
   e = ((uintptr_t)p + size) & ~(line - 1);
   for (; a < e; a += line)
      __asm__ __volatile__("dcbz 0,%0" : : "r"(a) : "memory");
#else
   (void) p;
   (void) size;
#endif
}

#endif
