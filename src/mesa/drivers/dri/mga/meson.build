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

files_mga = files(
  'mga_bitmap.c',
  'mga_bitmap.h',
  'mga_bo.c',
  'mga_bo.h',
  'mga_cmdbuf.c',
  'mga_cmdbuf.h',
  'mga_swap.h',
  'mga_texcombine.c',
  'mga_texstate.c',
  'mga_xmesa.c',
  'mga_xmesa.h',
  'mgacontext.h',
  'mgadd.c',
  'mgadd.h',
  'mgaioctl.c',
  'mgaioctl.h',
  'mgaregs.h',
  'mgaspan.c',
  'mgaspan.h',
  'mgastate.c',
  'mgastate.h',
  'mgatex.c',
  'mgatex.h',
  'mgatexmem.c',
  'mgatris.c',
  'mgatris.h',
  'mgavb.c',
  'mgavb.h',
)

libmga = static_library(
  'mga',
  files_mga,
  include_directories : [
    inc_include, inc_src, inc_mapi, inc_mesa, inc_gallium, inc_gallium_aux,
    inc_dri_common, inc_util,
  ],
  gnu_symbol_visibility : 'hidden',
  dependencies : [dep_libdrm, idep_mesautil],
)
