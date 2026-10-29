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


files_laguna = files(
  'lg_bo.c',
  'lg_setup.c',
  'lg_setup.h',
  'lg_bo.h',
  'lg_cmdbuf.c',
  'lg_cmdbuf.h',
  'lg_context.h',
  'lg_dd.c',
  'lg_dd.h',
  'lg_ioctl.c',
  'lg_ioctl.h',
  'lg_span.c',
  'lg_span.h',
  'lg_state.c',
  'lg_state.h',
  'lg_swap.h',
  'lg_tex.c',
  'lg_tex.h',
  'lg_texheap.c',
  'lg_texheap.h',
  'lg_texmem.c',
  'lg_texstate.c',
  'lg_tris.c',
  'lg_tris.h',
  'lg_vb.c',
  'lg_vb.h',
  'lg_xmesa.c',
)

liblaguna = static_library(
  'laguna',
  files_laguna,
  include_directories : [
    inc_include, inc_src, inc_mapi, inc_mesa, inc_gallium, inc_gallium_aux,
    inc_dri_common, inc_util,
  ],
  gnu_symbol_visibility : 'hidden',
  dependencies : [dep_libdrm, idep_mesautil],
)
