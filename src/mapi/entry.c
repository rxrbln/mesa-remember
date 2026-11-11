/*
 * Mesa 3-D graphics library
 *
 * Copyright (C) 2010 LunarG Inc.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included
 * in all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
 * FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER
 * DEALINGS IN THE SOFTWARE.
 *
 * Authors:
 *    Chia-I Wu <olv@lunarg.com>
 */

#include <stdlib.h>
#include <stdint.h>

#include "entry.h"
#include "u_current.h"
#include "util/u_endian.h"

#define _U_STRINGIFY(x) #x
#define U_STRINGIFY(x) _U_STRINGIFY(x)

/* define macros for use by assembly dispatchers */
#define ENTRY_CURRENT_TABLE U_STRINGIFY(u_current_table)

/* in bridge mode, mapi is a user of glapi */
#ifdef MAPI_MODE_BRIDGE
#define ENTRY_CURRENT_TABLE_GET "_glapi_get_dispatch"
#else
#define ENTRY_CURRENT_TABLE_GET U_STRINGIFY(u_current_get_table_internal)
#endif

#if defined(USE_X86_ASM) && defined(__GNUC__)
#   ifdef USE_ELF_TLS
#      include "entry_x86_tls.h"
#   else                 
#      include "entry_x86_tsd.h"
#   endif
#elif defined(USE_X86_64_ASM) && defined(__GNUC__) && defined(USE_ELF_TLS)
#   include "entry_x86-64_tls.h"
#elif defined(USE_PPC64LE_ASM) && defined(__GNUC__) && UTIL_ARCH_LITTLE_ENDIAN
#   ifdef USE_ELF_TLS
#      include "entry_ppc64le_tls.h"
#   else
#      include "entry_ppc64le_tsd.h"
#   endif
#else

static inline const struct _glapi_table *
entry_current_get(void)
{
#ifdef MAPI_MODE_BRIDGE
   return GET_DISPATCH();
#elif !defined(USE_ELF_TLS)
   /* single-threaded the global: no thread id read per call (rdhwr traps before MIPS R2) */
   return u_current_table ? u_current_table : u_current_get_table_internal();
#else
   return u_current_get_table_internal();
#endif
}

/* C version of the public entries */
#define MAPI_TMP_DEFINES
#define MAPI_TMP_PUBLIC_DECLARES
#define MAPI_TMP_PUBLIC_ENTRIES
#include "mapi_tmp.h"

#ifndef MAPI_MODE_BRIDGE

void
entry_patch_public(void)
{
}

mapi_func
entry_get_public(int slot)
{
   /* pubic_entries are defined by MAPI_TMP_PUBLIC_ENTRIES */
   return public_entries[slot];
}

#if defined(__mips__) && defined(_ABI64) && _MIPS_SIM == _ABI64 && \
    !defined(USE_ELF_TLS) && __mips_isa_rev < 6 && defined(__GNUC__)

#include "u_execmem.h"

/*
 * Dynamic entries (glXGetProcAddress of names without a static slot) on
 * MIPS n64: a generated stub loads this dispatcher's address and the slot's
 * byte offset ($12), the dispatcher jumps through the current table with
 * the argument registers untouched (the getter call saves them).
 */
__asm__(".text\n"
        ".globl entry_mips64_dyn\n"
        ".hidden entry_mips64_dyn\n"
        ".type entry_mips64_dyn, @function\n"
        ".ent entry_mips64_dyn\n"
        "entry_mips64_dyn:\n"
        ".set push\n.set noreorder\n"
        ".cpsetup $25, $15, entry_mips64_dyn\n"
        "ld $13, %got_disp(" ENTRY_CURRENT_TABLE ")($28)\n"
        "ld $13, 0($13)\n"
        "beqz $13, 1f\n"
        "daddu $14, $13, $12\n"
        "ld $25, 0($14)\n"
        "jr $25\n"
        "move $28, $15\n"
        "1:\n"
        "daddiu $29, $29, -160\n"
        "sd $4, 0($29)\n sd $5, 8($29)\n sd $6, 16($29)\n sd $7, 24($29)\n"
        "sd $8, 32($29)\n sd $9, 40($29)\n sd $10, 48($29)\n sd $11, 56($29)\n"
        "sdc1 $f12, 64($29)\n sdc1 $f13, 72($29)\n sdc1 $f14, 80($29)\n sdc1 $f15, 88($29)\n"
        "sdc1 $f16, 96($29)\n sdc1 $f17, 104($29)\n sdc1 $f18, 112($29)\n sdc1 $f19, 120($29)\n"
        "sd $31, 128($29)\n sd $12, 136($29)\n sd $15, 144($29)\n"
        "ld $25, %call16(" ENTRY_CURRENT_TABLE_GET ")($28)\n"
        "jalr $25\n"
        "nop\n"
        "ld $4, 0($29)\n ld $5, 8($29)\n ld $6, 16($29)\n ld $7, 24($29)\n"
        "ld $8, 32($29)\n ld $9, 40($29)\n ld $10, 48($29)\n ld $11, 56($29)\n"
        "ldc1 $f12, 64($29)\n ldc1 $f13, 72($29)\n ldc1 $f14, 80($29)\n ldc1 $f15, 88($29)\n"
        "ldc1 $f16, 96($29)\n ldc1 $f17, 104($29)\n ldc1 $f18, 112($29)\n ldc1 $f19, 120($29)\n"
        "ld $31, 128($29)\n ld $12, 136($29)\n ld $15, 144($29)\n"
        "daddu $14, $2, $12\n"
        "ld $25, 0($14)\n"
        "daddiu $29, $29, 160\n"
        "jr $25\n"
        "move $28, $15\n"
        ".set pop\n"
        ".end entry_mips64_dyn\n"
        ".size entry_mips64_dyn, .-entry_mips64_dyn\n");

extern char entry_mips64_dyn[];

#define MIPS_STUB_WORDS 8

/* ori $12, $0, slot * 8 in the jump's delay slot */
static uint32_t
mips_slot_insn(int slot)
{
   return 0x340c0000u | ((unsigned) slot * sizeof(mapi_func) & 0xffff);
}

mapi_func
entry_generate(int slot)
{
   const uint64_t a = (uint64_t) (uintptr_t) entry_mips64_dyn;
   uint32_t *code = u_execmem_alloc(MIPS_STUB_WORDS * sizeof(uint32_t));

   if (!code)
      return NULL;
   code[0] = 0x3c190000u | (uint32_t) (a >> 48);		/* lui $25 */
   code[1] = 0x37390000u | (uint32_t) ((a >> 32) & 0xffff);	/* ori $25, $25 */
   code[2] = 0x0019cc38u;					/* dsll $25, $25, 16 */
   code[3] = 0x37390000u | (uint32_t) ((a >> 16) & 0xffff);
   code[4] = 0x0019cc38u;
   code[5] = 0x37390000u | (uint32_t) (a & 0xffff);
   code[6] = 0x03200008u;					/* jr $25 */
   code[7] = mips_slot_insn(slot);
   __builtin___clear_cache((char *) code, (char *) (code + MIPS_STUB_WORDS));
   return (mapi_func) code;
}

void
entry_patch(mapi_func entry, int slot)
{
   uint32_t *code = (uint32_t *) entry;

   code[7] = mips_slot_insn(slot);
   __builtin___clear_cache((char *) (code + 7), (char *) (code + 8));
}

#else

mapi_func
entry_generate(int slot)
{
   return NULL;
}

void
entry_patch(mapi_func entry, int slot)
{
}

#endif

#endif /* MAPI_MODE_BRIDGE */

#endif /* asm */
