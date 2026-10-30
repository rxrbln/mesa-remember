# SPDX-License-Identifier: MIT
# Copyright 2026 René Rebe <rene@exactco.de>
#
# 3Dlabs Wildcat II classic DRI driver (drm/wildcat2, GBM/KMS).

files_wildcat2 = files(
  'wildcat2_bo.c',
  'wildcat2_bo.h',
  'wildcat2_cmd.c',
  'wildcat2_context.c',
  'wildcat2_context.h',
  'wildcat2_hw.h',
  'wildcat2_screen.c',
  'wildcat2_pixel.c',
  'wildcat2_state.c',
  'wildcat2_tcl.c',
  'wildcat2_tex.c',
  'wildcat2_tris.c',
)

libwildcat2 = static_library(
  'wildcat2',
  files_wildcat2,
  include_directories : [
    inc_include, inc_src, inc_mapi, inc_mesa, inc_gallium, inc_gallium_aux,
    inc_dri_common, inc_util,
  ],
  gnu_symbol_visibility : 'hidden',
  dependencies : [dep_libdrm, idep_mesautil],
)
