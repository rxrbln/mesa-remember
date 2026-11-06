# SPDX-License-Identifier: MIT
# Copyright 2026 René Rebe <rene@exactco.de>
#
# SGI VPro (Odyssey) classic DRI driver (drm/odyssey, DRI2).

files_odyssey = files(
  'odyssey_accum.c',
  'odyssey_bo.c',
  'odyssey_bo.h',
  'odyssey_cmd.c',
  'odyssey_context.c',
  'odyssey_context.h',
  'odyssey_depth.c',
  'odyssey_ge.c',
  'odyssey_ge_overlay.h',
  'odyssey_hw.h',
  'odyssey_pixel.c',
  'odyssey_render.c',
  'odyssey_screen.c',
  'odyssey_state.c',
  'odyssey_tex.c',
)

libodyssey = static_library(
  'odyssey',
  files_odyssey,
  include_directories : [
    inc_include, inc_src, inc_mapi, inc_mesa, inc_gallium, inc_gallium_aux,
    inc_dri_common, inc_util,
  ],
  gnu_symbol_visibility : 'hidden',
  dependencies : [dep_libdrm, idep_mesautil],
)
