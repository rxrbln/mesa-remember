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

files_mystique = files(
  'myst_bitmap.c',
  'myst_bitmap.h',
  'myst_bo.c',
  'myst_bo.h',
  'myst_cmdbuf.c',
  'myst_cmdbuf.h',
  'myst_context.h',
  'myst_dd.c',
  'myst_dd.h',
  'myst_fog.c',
  'myst_fog.h',
  'myst_ioctl.c',
  'myst_ioctl.h',
  'myst_regs.h',
  'myst_span.c',
  'myst_span.h',
  'myst_state.c',
  'myst_state.h',
  'myst_swap.h',
  'myst_tex.c',
  'myst_tex.h',
  'myst_texmem.c',
  'myst_texstate.c',
  'myst_tris.c',
  'myst_tris.h',
  'myst_vb.c',
  'myst_vb.h',
  'myst_xmesa.c',
)

libmystique = static_library(
  'mystique',
  files_mystique,
  include_directories : [
    inc_include, inc_src, inc_mapi, inc_mesa, inc_gallium, inc_gallium_aux,
    inc_dri_common, inc_util,
  ],
  gnu_symbol_visibility : 'hidden',
  dependencies : [dep_libdrm, idep_mesautil],
)
