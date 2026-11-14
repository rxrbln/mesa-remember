# Copyright 2026 René Rebe <rene@exactco.de>
# SPDX-License-Identifier: MIT

files_pcx = files(
  'pcx_bitmap.c',
  'pcx_bo.c',
  'pcx_bo.h',
  'pcx_context.c',
  'pcx_context.h',
  'pcx_hw.h',
  'pcx_ioctl.c',
  'pcx_ioctl.h',
  'pcx_scene.c',
  'pcx_scene.h',
  'pcx_screen.c',
  'pcx_screen.h',
  'pcx_span.c',
  'pcx_span.h',
  'pcx_state.c',
  'pcx_state.h',
  'pcx_tex.c',
  'pcx_tex.h',
  'pcx_texfmt.c',
  'pcx_texfmt.h',
  'pcx_tris.c',
  'pcx_tris.h',
  'pcx_tsp.c',
  'pcx_volume.c',
)

libpcx = static_library(
  'pcx',
  files_pcx,
  include_directories : [
    inc_include, inc_src, inc_mapi, inc_mesa, inc_gallium, inc_gallium_aux,
    inc_dri_common, inc_util,
  ],
  gnu_symbol_visibility : 'hidden',
  dependencies : [dep_libdrm, idep_mesautil],
)
