# SPDX-License-Identifier: MIT
# Copyright 2026 René Rebe <rene@exactco.de>
#
# HP VISUALIZE-FX5/FX10 classic DRI driver (drm/visfx, DRI2).

files_visfx = files(
  'visfx_bo.c',
  'visfx_bo.h',
  'visfx_buffers.c',
  'visfx_clear.c',
  'visfx_cmd.c',
  'visfx_context.c',
  'visfx_context.h',
  'visfx_env_tables.h',
  'visfx_hw.h',
  'visfx_light.c',
  'visfx_pixel.c',
  'visfx_query.c',
  'visfx_render.c',
  'visfx_rt_tables.h',
  'visfx_screen.c',
  'visfx_state.c',
  'visfx_tex.c',
)

libvisfx = static_library(
  'visfx',
  files_visfx,
  include_directories : [
    inc_include, inc_src, inc_mapi, inc_mesa, inc_gallium, inc_gallium_aux,
    inc_dri_common, inc_util,
  ],
  gnu_symbol_visibility : 'hidden',
  dependencies : [dep_libdrm, idep_mesautil],
)
