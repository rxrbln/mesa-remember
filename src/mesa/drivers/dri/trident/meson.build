# SPDX-License-Identifier: MIT
# Copyright 2026 René Rebe <rene@exactco.de>
#
# Trident 3DImage 9750/9850 classic DRI driver (render-only DRM: drm/trident).

files_trident = files(
  'trident_bo.c',
  'trident_bo.h',
  'trident_cmdbuf.c',
  'trident_cmdbuf.h',
  'trident_context.c',
  'trident_context.h',
  'trident_dd.c',
  'trident_dd.h',
  'trident_ioctl.c',
  'trident_ioctl.h',
  'trident_screen.c',
  'trident_setup.c',
  'trident_setup.h',
  'trident_screen.h',
  'trident_span.c',
  'trident_span.h',
  'trident_state.c',
  'trident_state.h',
  'trident_swap.h',
  'trident_tex.c',
  'trident_tex.h',
  'trident_tris.c',
  'trident_tris.h',
  'trident_vb.c',
  'trident_vb.h',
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
