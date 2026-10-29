# Trident classic DRI driver — port plan

Copyright 2026 René Rebe <rene@exactco.de>.

Chip: Trident 3DImage 9750/9850 — rasterizer only (SW T&L via Mesa `tnl` +
`swrast_setup`), single TMU, no hardware depth register (depth is software).
Backed by the render-only `drm/trident` DRM (uapi `drm-uapi/trident_drm.h`).

## Done (device-interface layer, this directory)
- `trident_cmd.{c,h}` — GE command emitter: 2D fill/copy, 3D target + triangle
  (the RE in docs/trident-3d encoded as {reg,val} record builders).
- `trident_bo.{c,h}` — GEM BO manager over DRM_IOCTL_TRIDENT_GEM_NEW/MMAP/INFO
  + flink (GEM_OPEN) for DRI2 buffer sharing.  Tracks the VRAM `gpu_addr`.
- `trident_cmdbuf.{c,h}` — record accumulation + flush via DRM_IOCTL_TRIDENT_SUBMIT.
- `meson.build` — builds the above; framework files commented out until written.

## To write (framework glue — adapt from `../mach64`, which is the project's
render-node classic driver with the same BO/cmdbuf model)

| file | adapt from | trident-specific changes |
|---|---|---|
| `trident_screen.{c,h}` | `mach64_screen.{c,h}` | `__DriverCreateScreen`, probe via the trident DRM; `trident_bo_manager_init`; driverName "trident"; expose the render node fd |
| `trident_context.{c,h}` | `mach64_context.{c,h}` | context struct holds `trident_cmdbuf`; install `tnl`, `swrast`, `swrast_setup`, `tnl_install_pipeline`; vtbl for tris/state; SW depth/stencil fallback always on |
| `trident_dd.{c,h}` | `mach64_dd.c` | `GetString`, `Clear` → `tr_2d_fill` of the colour buffer, depth clear in SW; `Flush`/`Finish` → `trident_cmdbuf_flush` |
| `trident_vb.{c,h}` | `mach64_vb.{c,h}` | build `struct tr_vertex` from tnl `VERTEX` (x/y 16.16 from win coords, packed diffuse, u/v, 1/w); set up `tnl->Driver.Render` emit funcs |
| `trident_tris.{c,h}` | `mach64_tris.{c,h}` | triangle/line/point → `tr_3d_triangle` (lines/points as degenerate tris); raster fallbacks via `_swsetup_Translate` |
| `trident_state.{c,h}` | `mach64_state.{c,h}` | GL state → the render-state→bit words (docs/trident-3d/3D-NOTES table) emitted as 0x2120/0x2124 state records; blend/alpha/cull/shade; a new `tr_3d_state(tr_cmd*, ...)` helper in trident_cmd |
| `trident_tex.c`, `trident_texstate.c`, `trident_texmem.c`, `trident_tex.h` | `mach64_tex*` | texture BO upload; program the 0x2340-0x2368 block via a new `tr_3d_tex` in trident_cmd; formats per 3D-NOTES (RGB565/1555/4444/8888/332, palette) |
| `trident_span.{c,h}`, `trident_swap.h` | `mach64_span.{c,h}`, `mach64_swap.h` | SW span read/write of VRAM BOs (mmap'd WC); endian swap helpers |

## Wiring (only once the above compile — an incomplete driver breaks the build)
- Add `'trident'` to `src/mesa/drivers/dri/meson.build` (the `_dri_drivers`
  loop / `dri-drivers` handling) and to the `dri-drivers` meson option.
- Loader name `trident_dri.so`; the DDX DRI2 `driverName` is "trident".

## Hardware-trace items that gate the device layer finishing
(see docs/trident-3d/README-RE-SUMMARY): 2D `dest_config`/pitch encoding; 3D
vertex colour-vs-uv field split + 0x21C0 setup-mode bits; texture format detail.
All reachable via `tools/trident-test` on the card; tune `trident_cmd.c`, which
is the single place the whole stack emits through.
