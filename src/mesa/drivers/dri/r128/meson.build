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

files_r128 = files(
  'r128_blit.c',
  'r128_blit.h',
  'r128_bo.c',
  'r128_bo.h',
  'r128_cmdbuf.c',
  'r128_cmdbuf.h',
  'r128_context.c',
  'r128_context.h',
  'r128_dd.c',
  'r128_dd.h',
  'r128_fbo.c',
  'r128_ioctl.c',
  'r128_ioctl.h',
  'r128_reg.h',
  'r128_screen.c',
  'r128_screen.h',
  'r128_span.c',
  'r128_span.h',
  'r128_state.c',
  'r128_state.h',
  'r128_swap.h',
  'r128_tex.c',
  'r128_tex.h',
  'r128_texmem.c',
  'r128_texstate.c',
  'r128_tris.c',
  'r128_tris.h',
)

libr128 = static_library(
  'r128',
  files_r128,
  include_directories : [
    inc_include, inc_src, inc_mapi, inc_mesa, inc_gallium, inc_gallium_aux,
    inc_dri_common, inc_util,
  ],
  gnu_symbol_visibility : 'hidden',
  dependencies : [dep_libdrm, idep_mesautil],
)
