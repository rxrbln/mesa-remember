# Copyright (C) 2026 René Rebe <rene@exactco.de>

# Permission is hereby granted, free of charge, to any person obtaining a copy
# of this software and associated documentation files (the "Software"), to deal
# in the Software without restriction, including without limitation the rights
# to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
# copies of the Software, and to permit persons to whom the Software is
# furnished to do so, subject to the following conditions:

# The above copyright notice and this permission notice shall be included in
# all copies or substantial portions of the Software.

# THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
# IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
# FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
# AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
# LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
# OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
# SOFTWARE.

files_ffb = files(
  'ffb_afb.c',
  'ffb_afb.h',
  'ffb_bitmap.c',
  'ffb_bitmap.h',
  'ffb_bo.c',
  'ffb_bo.h',
  'ffb_clear.c',
  'ffb_clear.h',
  'ffb_cmdbuf.c',
  'ffb_cmdbuf.h',
  'ffb_context.h',
  'ffb_dd.c',
  'ffb_dd.h',
  'ffb_fog.c',
  'ffb_fog.h',
  'ffb_lines.c',
  'ffb_lines.h',
  'ffb_linetmp.h',
  'ffb_points.c',
  'ffb_points.h',
  'ffb_pointtmp.h',
  'ffb_regs.h',
  'ffb_rendertmp.h',
  'ffb_span.c',
  'ffb_span.h',
  'ffb_state.c',
  'ffb_state.h',
  'ffb_tris.c',
  'ffb_tris.h',
  'ffb_tritmp.h',
  'ffb_vb.c',
  'ffb_vb.h',
  'ffb_vbtmp.h',
  'ffb_xmesa.c',
  'ffb_xmesa.h',
)

libffb = static_library(
  'ffb',
  files_ffb,
  include_directories : [
    inc_include, inc_src, inc_mapi, inc_mesa, inc_gallium, inc_gallium_aux,
    inc_dri_common, inc_util,
  ],
  gnu_symbol_visibility : 'hidden',
  dependencies : [dep_libdrm, idep_mesautil],
)
