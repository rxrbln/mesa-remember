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

files_i810 = files(
  'i810_3d_reg.h',
  'i810_bo.c',
  'i810_bo.h',
  'i810_cmdbuf.c',
  'i810_cmdbuf.h',
  'i810_swap.h',
  'i810context.c',
  'i810context.h',
  'i810ioctl.c',
  'i810ioctl.h',
  'i810screen.c',
  'i810screen.h',
  'i810span.c',
  'i810span.h',
  'i810state.c',
  'i810state.h',
  'i810tex.c',
  'i810tex.h',
  'i810texmem.c',
  'i810texstate.c',
  'i810tris.c',
  'i810tris.h',
  'i810vb.c',
  'i810vb.h',
)

libi810 = static_library(
  'i810',
  files_i810,
  include_directories : [
    inc_include, inc_src, inc_mapi, inc_mesa, inc_gallium, inc_gallium_aux,
    inc_dri_common, inc_util,
  ],
  gnu_symbol_visibility : 'hidden',
  dependencies : [dep_libdrm, idep_mesautil],
)
