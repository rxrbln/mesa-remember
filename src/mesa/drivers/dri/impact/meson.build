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

files_impact = files(
  'impact_bo.c',
  'impact_bo.h',
  'impact_cmd.c',
  'impact_cmd.h',
  'impact_context.c',
  'impact_context.h',
  'impact_hqsym.h',
  'impact_imaging.c',
  'impact_imaging.h',
  'impact_matrix.c',
  'impact_mc.h',
  'impact_pixels.c',
  'impact_select.c',
  'impact_render.c',
  'impact_screen.c',
  'impact_state.c',
  'impact_tex.c',
  'impact_texext.c',
  'impact_texext.h',
)

libimpact = static_library(
  'impact',
  files_impact,
  include_directories : [
    inc_include, inc_src, inc_mapi, inc_mesa, inc_gallium, inc_gallium_aux,
    inc_dri_common, inc_util,
  ],
  gnu_symbol_visibility : 'hidden',
  dependencies : [dep_libdrm, idep_mesautil],
)
