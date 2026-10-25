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


files_tdfx = files(
  'tdfx_bo.c',
  'tdfx_bo.h',
  'tdfx_cmdbuf.c',
  'tdfx_cmdbuf.h',
  'tdfx_context.c',
  'tdfx_context.h',
  'tdfx_dd.c',
  'tdfx_dd.h',
  'tdfx_glide.h',
  'tdfx_hw.c',
  'tdfx_hw.h',
  'tdfx_regs.h',
  'tdfx_render.c',
  'tdfx_render.h',
  'tdfx_screen.c',
  'tdfx_screen.h',
  'tdfx_span.c',
  'tdfx_span.h',
  'tdfx_state.c',
  'tdfx_state.h',
  'tdfx_swap.h',
  'tdfx_tex.c',
  'tdfx_tex.h',
  'tdfx_texman.c',
  'tdfx_texman.h',
  'tdfx_texstate.c',
  'tdfx_texstate.h',
  'tdfx_tris.c',
  'tdfx_tris.h',
  'tdfx_vb.c',
  'tdfx_vb.h',
  'tdfx_vbtmp.h',
)

libtdfx = static_library(
  'tdfx',
  files_tdfx,
  include_directories : [
    inc_include, inc_src, inc_mapi, inc_mesa, inc_gallium, inc_gallium_aux,
    inc_dri_common, inc_util,
  ],
  gnu_symbol_visibility : 'hidden',
  dependencies : [dep_libdrm, idep_mesautil],
)
