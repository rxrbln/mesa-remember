# Copyright © 2017 Intel Corporation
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

subdir('common')

_dri_drivers = []
_dri_link = []
if with_dri_i915
  subdir('i915')
  _dri_drivers += libi915
  _dri_link += 'i830_dri.so'
  _dri_link += 'i915_dri.so'
endif
if with_dri_i965
  subdir('i965')
  _dri_drivers += libi965
  _dri_link += 'i965_dri.so'
endif
if with_dri_r100
  subdir('radeon')
  _dri_drivers += libr100
  _dri_link += 'radeon_dri.so'
endif
if with_dri_r200
  subdir('r200')
  _dri_drivers += libr200
  _dri_link += 'r200_dri.so'
endif
if with_dri_nouveau
  subdir('nouveau')
  _dri_drivers += libnouveau_vieux
  _dri_link += 'nouveau_vieux_dri.so'
endif
if with_dri_mga
  subdir('mga')
  _dri_drivers += libmga
  _dri_link += 'mga_dri.so'
endif
if with_dri_glint
  subdir('glint')
  _dri_drivers += libglint
  _dri_link += 'glint_dri.so'
endif
if with_dri_mach64
  subdir('mach64')
  _dri_drivers += libmach64
  _dri_link += 'mach64_dri.so'
endif
if with_dri_s3virge
  subdir('s3v')
  _dri_drivers += libs3v
  _dri_link += 's3virge_dri.so'
endif
if with_dri_laguna
  subdir('laguna')
  _dri_drivers += liblaguna
  _dri_link += 'laguna_dri.so'
endif
if with_dri_ffb
  subdir('ffb')
  _dri_drivers += libffb
  _dri_link += 'ffb_dri.so'
endif
if with_dri_i810
  subdir('i810')
  _dri_drivers += libi810
  _dri_link += 'i810_dri.so'
endif
if with_dri_r128
  subdir('r128')
  _dri_drivers += libr128
  _dri_link += 'r128_dri.so'
endif
if with_dri_sis
  subdir('sis')
  _dri_drivers += libsis
  _dri_link += 'sis_dri.so'
endif
if with_dri_sis315
  subdir('sis315')
  _dri_drivers += libsis315
  _dri_link += 'sis315_dri.so'
endif
if with_dri_unichrome
  subdir('unichrome')
  _dri_drivers += libunichrome
  _dri_link += 'unichrome_dri.so'
endif
if with_dri_savage
  subdir('savage')
  _dri_drivers += libsavage
  _dri_link += 'savage_dri.so'
endif
if with_dri_tdfx
  subdir('tdfx')
  _dri_drivers += libtdfx
  _dri_link += 'tdfx_dri.so'
endif
if with_dri_i128
  subdir('i128')
  _dri_drivers += libi128
  _dri_link += 'i128_dri.so'
endif
if with_dri_permedia
  subdir('permedia')
  _dri_drivers += libpermedia
  _dri_link += ['permedia_dri.so', 'permedia2_dri.so', 'permedia3_dri.so']
endif
if with_dri_mystique
  subdir('mystique')
  _dri_drivers += libmystique
  _dri_link += 'mystique_dri.so'
endif
if with_dri_verite
  subdir('verite')
  _dri_drivers += libverite
  _dri_link += 'verite_dri.so'
endif
if with_dri_trident
  subdir('trident')
  _dri_drivers += libtrident
  _dri_link += 'trident_dri.so'
endif
if with_dri_wildcat2
  subdir('wildcat2')
  _dri_drivers += libwildcat2
  _dri_link += 'wildcat2_dri.so'
endif
if with_dri_impact
  subdir('impact')
  _dri_drivers += libimpact
  _dri_link += 'impact_dri.so'
endif
if with_dri_odyssey
  subdir('odyssey')
  _dri_drivers += libodyssey
  _dri_link += 'odyssey_dri.so'
endif
if with_dri_lynx3d
  subdir('lynx3d')
  _dri_drivers += liblynx3d
  _dri_link += 'lynx3d_dri.so'
endif
if with_dri_pcx
  subdir('pcx')
  _dri_drivers += libpcx
  _dri_link += 'pcx_dri.so'
endif
if with_dri_visfx
  subdir('visfx')
  _dri_drivers += libvisfx
  _dri_link += 'visfx_dri.so'
endif
if with_dri_tga
  subdir('tga')
  _dri_drivers += libtga
  _dri_link += 'tga_dri.so'
endif

if _dri_drivers != []
  libmesa_dri_drivers = shared_library(
    '@0@_dri_drivers'.format(glvnd_vendor_name),
    [],
    link_whole : _dri_drivers,
    link_with : [
      libmegadriver_stub, libdricommon, libglapi,
      libmesa_classic,
    ],
    dependencies : [
      dep_selinux, dep_libdrm, dep_m, dep_thread, dep_dl,
      idep_nir, idep_xmlconfig, idep_mesautil,
    ],
    link_args : [ld_args_build_id, ld_args_bsymbolic, ld_args_gc_sections],
    # Will be deleted during installation, see install_megadrivers.py
    install : true,
    install_dir : dri_drivers_path,
    name_suffix : 'so',
  )

  meson.add_install_script(
    install_megadrivers_py.path(),
    libmesa_dri_drivers.full_path(),
    dri_drivers_path,
    _dri_link,
  )
endif

# This needs to be installed if any dri drivers (including gallium dri drivers)
# are built.
if with_dri
  dri_req_private = []
  if dep_libdrm.found()
    dri_req_private = ['libdrm >= ' + _drm_ver]
  endif

  pkg.generate(
    name : 'dri',
    filebase : 'dri',
    description : 'Direct Rendering Infrastructure',
    version : meson.project_version(),
    variables : ['dridriverdir=' + dri_drivers_path],
    requires_private : dri_req_private,
  )
endif
