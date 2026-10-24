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

files_mach64 = files(
  'mach64_bo.c',
  'mach64_bo.h',
  'mach64_cmdbuf.c',
  'mach64_cmdbuf.h',
  'mach64_context.c',
  'mach64_context.h',
  'mach64_dd.c',
  'mach64_dd.h',
  'mach64_ioctl.c',
  'mach64_ioctl.h',
  'mach64_native_vbtmp.h',
  'mach64_reg.h',
  'mach64_screen.c',
  'mach64_screen.h',
  'mach64_span.c',
  'mach64_span.h',
  'mach64_state.c',
  'mach64_state.h',
  'mach64_swap.h',
  'mach64_tex.c',
  'mach64_tex.h',
  'mach64_texmem.c',
  'mach64_texstate.c',
  'mach64_tris.c',
  'mach64_tris.h',
  'mach64_vb.c',
  'mach64_vb.h',
)

libmach64 = static_library(
  'mach64',
  files_mach64,
  include_directories : [
    inc_include, inc_src, inc_mapi, inc_mesa, inc_gallium, inc_gallium_aux,
    inc_dri_common, inc_util,
  ],
  gnu_symbol_visibility : 'hidden',
  dependencies : [dep_libdrm, idep_mesautil],
)
