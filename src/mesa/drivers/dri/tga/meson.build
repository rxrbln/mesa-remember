# SPDX-License-Identifier: MIT
# Copyright 2026 René Rebe <rene@exactco.de>
#
# DEC TGA / TGA2 classic DRI driver (render-only DRM: drm/tga).

files_tga = files(
  'tga_bo.c',
  'tga_bo.h',
  'tga_cmdbuf.c',
  'tga_cmdbuf.h',
  'tga_context.c',
  'tga_context.h',
  'tga_dd.c',
  'tga_ioctl.c',
  'tga_screen.c',
  'tga_screen.h',
  'tga_span.c',
  'tga_state.c',
  'tga_tris.c',
  'tga_vb.c',
)

libtga = static_library(
  'tga',
  files_tga,
  include_directories : [
    inc_include, inc_src, inc_mapi, inc_mesa, inc_gallium, inc_gallium_aux,
    inc_dri_common, inc_util,
  ],
  gnu_symbol_visibility : 'hidden',
  dependencies : [dep_libdrm, idep_mesautil],
)
