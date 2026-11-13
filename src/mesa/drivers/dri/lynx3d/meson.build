# Copyright 2026 René Rebe <rene@exactco.de>
# SPDX-License-Identifier: MIT

files_lynx3d = files(
  'lynx3d_bo.c',
  'lynx3d_bo.h',
  'lynx3d_cmdbuf.c',
  'lynx3d_cmdbuf.h',
  'lynx3d_context.c',
  'lynx3d_context.h',
  'lynx3d_ioctl.c',
  'lynx3d_ioctl.h',
  'lynx3d_reg.h',
  'lynx3d_screen.c',
  'lynx3d_screen.h',
  'lynx3d_span.c',
  'lynx3d_span.h',
  'lynx3d_state.c',
  'lynx3d_state.h',
  'lynx3d_tex.c',
  'lynx3d_tex.h',
  'lynx3d_texlayout.h',
  'lynx3d_tris.c',
  'lynx3d_tris.h',
)

liblynx3d = static_library(
  'lynx3d',
  files_lynx3d,
  include_directories : [
    inc_include, inc_src, inc_mapi, inc_mesa, inc_gallium, inc_gallium_aux,
    inc_dri_common, inc_util,
  ],
  gnu_symbol_visibility : 'hidden',
  dependencies : [dep_libdrm, idep_mesautil],
)
