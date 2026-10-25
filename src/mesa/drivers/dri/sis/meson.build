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

files_sis = files(
  'sis_bo.c',
  'sis_bo.h',
  'sis_cmdbuf.c',
  'sis_cmdbuf.h',
  'sis_context.c',
  'sis_context.h',
  'sis_dd.c',
  'sis_dd.h',
  'sis_fog.c',
  'sis_ioctl.c',
  'sis_ioctl.h',
  'sis_reg.h',
  'sis_screen.c',
  'sis_screen.h',
  'sis_span.c',
  'sis_span.h',
  'sis_state.c',
  'sis6326_state.c',
  'sis6326_reg.h',
  'sis_state.h',
  'sis_stencil.c',
  'sis_swap.h',
  'sis_tex.c',
  'sis_tex.h',
  'sis_texstate.c',
  'sis_tris.c',
  'sis_tris.h',
)

libsis = static_library(
  'sis',
  files_sis,
  include_directories : [
    inc_include, inc_src, inc_mapi, inc_mesa, inc_gallium, inc_gallium_aux,
    inc_dri_common, inc_util,
  ],
  gnu_symbol_visibility : 'hidden',
  dependencies : [dep_libdrm, idep_mesautil],
)
