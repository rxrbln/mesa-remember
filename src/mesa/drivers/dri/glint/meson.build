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


files_glint = files(
  'gamma_bo.c',
  'gamma_bo.h',
  'gamma_client.h',
  'gamma_cmdbuf.c',
  'gamma_cmdbuf.h',
  'gamma_context.c',
  'gamma_context.h',
  'gamma_dd.c',
  'gamma_inithw.c',
  'gamma_ioctl.c',
  'gamma_ioctl.h',
  'gamma_regs.h',
  'gamma_render.c',
  'gamma_screen.c',
  'gamma_screen.h',
  'gamma_span.c',
  'gamma_state.c',
  'gamma_tex.c',
  'gamma_texmem.c',
  'gamma_texstate.c',
  'gamma_tris.c',
  'gamma_tris.h',
  'gamma_vb.c',
  'gamma_vb.h',
  'gamma_xmesa.c',
)

libglint = static_library(
  'glint',
  files_glint,
  include_directories : [
    inc_include, inc_src, inc_mapi, inc_mesa, inc_gallium, inc_gallium_aux,
    inc_dri_common, inc_util,
  ],
  gnu_symbol_visibility : 'hidden',
  dependencies : [dep_libdrm, idep_mesautil],
)
