# Copyright 2026 René Rebe <rene@exactco.de>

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


files_verite = files(
  'verite_bo.c',
  'verite_bo.h',
  'verite_cmdbuf.c',
  'verite_cmdbuf.h',
  'verite_context.c',
  'verite_context.h',
  'verite_ioctl.c',
  'verite_ioctl.h',
  'verite_reg.h',
  'verite_screen.c',
  'verite_screen.h',
  'verite_span.c',
  'verite_span.h',
  'verite_state.c',
  'verite_state.h',
  'verite_swap.h',
  'verite_tex.c',
  'verite_tex.h',
  'verite_tris.c',
  'verite_tris.h',
  'verite_vb.c',
  'verite_vb.h',
)

libverite = static_library(
  'verite',
  files_verite,
  include_directories : [
    inc_include, inc_src, inc_mapi, inc_mesa, inc_gallium, inc_gallium_aux,
    inc_dri_common, inc_util,
  ],
  gnu_symbol_visibility : 'hidden',
  dependencies : [dep_libdrm, idep_mesautil],
)
