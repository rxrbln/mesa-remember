# Copyright 2026 René Rebe <rene@exactco.de>
# SPDX-License-Identifier: MIT

files_sis315 = files(
  'sis315_bo.c',
  'sis315_bo.h',
  'sis315_cmdbuf.c',
  'sis315_cmdbuf.h',
  'sis315_combine.c',
  'sis315_combine.h',
  'sis315_context.c',
  'sis315_context.h',
  'sis315_glenc.h',
  'sis315_hw.c',
  'sis315_hw.h',
  'sis315_ioctl.c',
  'sis315_ioctl.h',
  'sis315_pixel.c',
  'sis315_pixel.h',
  'sis315_screen.c',
  'sis315_screen.h',
  'sis315_span.c',
  'sis315_span.h',
  'sis315_state.c',
  'sis315_state.h',
  'sis315_stream.c',
  'sis315_stream.h',
  'sis315_swap.h',
  'sis315_tex.c',
  'sis315_tex.h',
  'sis315_texstate.c',
  'sis315_tnl.c',
  'sis315_tnl.h',
  'sis315_tnlhw.c',
  'sis315_tnlhw.h',
  'sis315_tris.c',
  'sis315_tris.h',
)

libsis315 = static_library(
  'sis315',
  files_sis315,
  include_directories : [
    inc_include, inc_src, inc_mapi, inc_mesa, inc_gallium, inc_gallium_aux,
    inc_dri_common, inc_util,
  ],
  gnu_symbol_visibility : 'hidden',
  dependencies : [dep_libdrm, idep_mesautil],
)
