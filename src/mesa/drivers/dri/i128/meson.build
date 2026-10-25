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

files_i128 = files(
  'i128_bo.c',
  'i128_bo.h',
  'i128_cmdbuf.c',
  'i128_cmdbuf.h',
  'i128_context.c',
  'i128_context.h',
  'i128_dd.c',
  'i128_dd.h',
  'i128_ioctl.c',
  'i128_ioctl.h',
  'i128_reg.h',
  'i128_screen.c',
  'i128_screen.h',
  'i128_span.c',
  'i128_span.h',
  'i128_state.c',
  'i128_state.h',
  'i128_swap.h',
  'i128_tex.c',
  'i128_tex.h',
  'i128_texmem.c',
  'i128_texstate.c',
  'i128_tris.c',
  'i128_tris.h',
  'i128_vb.c',
  'i128_vb.h',
)

libi128 = static_library(
  'i128',
  files_i128,
  include_directories : [
    inc_include, inc_src, inc_mapi, inc_mesa, inc_gallium, inc_gallium_aux,
    inc_dri_common, inc_util,
  ],
  gnu_symbol_visibility : 'hidden',
  dependencies : [dep_libdrm, idep_mesautil],
)
