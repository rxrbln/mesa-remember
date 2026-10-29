# SPDX-License-Identifier: MIT
# Copyright 2026 René Rebe <rene@exactco.de>
#
# Trident 3DImage 9750/9850 classic DRI driver (render-only DRM: drm/trident).

files_trident = files(
  'trident_bo.c',
  'trident_bo.h',
  'trident_cmd.c',
  'trident_cmd.h',
  'trident_cmdbuf.c',
  'trident_cmdbuf.h',
  # framework glue (adapted from mach64; see PORT-PLAN.md) - add as written:
  # 'trident_screen.c', 'trident_screen.h',
  # 'trident_context.c', 'trident_context.h',
  # 'trident_dd.c', 'trident_dd.h',
  # 'trident_vb.c', 'trident_vb.h',
  # 'trident_tris.c', 'trident_tris.h',
  # 'trident_state.c', 'trident_state.h',
  # 'trident_tex.c', 'trident_texstate.c', 'trident_texmem.c', 'trident_tex.h',
  # 'trident_span.c', 'trident_span.h', 'trident_swap.h',
)

libtrident = static_library(
  'trident',
  files_trident,
  include_directories : [
    inc_include, inc_src, inc_mapi, inc_mesa, inc_gallium, inc_gallium_aux,
    inc_dri_common, inc_util,
  ],
  gnu_symbol_visibility : 'hidden',
  dependencies : [dep_libdrm, idep_mesautil],
)
