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

## Framework glue (DONE — compiles and links into trident_dri.so)

Written modeled on `../i810` (the simplest `_tnl_install_attrs` classic driver)
with the device emission redirected through `trident_cmd`/`trident_cmdbuf`:

| file | role |
|---|---|
| `trident_screen.{c,h}` | DRI screen + `__driDriverGetExtensions_trident`; probes PCI id via `drmGetDevice2`; `trident_bo_manager_init`; FBConfigs (16/32bpp, SW depth/stencil) |
| `trident_context.{c,h}` | context lifecycle; DRI2 renderbuffer attach by flink; tnl/swrast/swsetup install; the hardware vertex union + all shared typedefs/prototypes |
| `trident_dd.{c,h}` | `glGetString` vendor/renderer |
| `trident_vb.{c,h}` | `_tnl_install_attrs` vertex: `EMIT_4F_VIEWPORT` pos + packed BGRA(==ARGB) diffuse + optional `EMIT_2F` texcoord |
| `trident_tris.{c,h}` | `tnl_dd/t_dd_tritmp.h` render funcs; triangles/quads → `tr_3d_triangle`; CPU cull; lines/points + any HW-missing state → swrast |
| `trident_state.{c,h}` | viewport (r128-style baked y-flip), draw buffer, cull, and the HW-limit fallbacks (depth/blend/stencil/logicop/texture → swrast) |
| `trident_span.{c,h}`, `trident_swap.h` | swrast span map/unmap of VRAM BOs (synchronous submit = flush is a full wait); big-endian element swap |
| `trident_tex.{c,h}` | placeholder; HW texture (0x2340 block) is the next milestone, texture falls back to swrast until then |

Wired into `dri-drivers` (meson option + `with_dri_trident` + the dri
`_dri_drivers`/`_dri_link` block).  Builds to `trident_dri.so`; DDX DRI2
`driverName` is "trident".

## Deliberate software fallbacks (documented hardware limits, not hacks)
- **Depth test**: no hardware Z buffer → `TRIDENT_FALLBACK_DEPTH` (depth-using
  apps, incl. glxgears, render via swrast but correctly).
- **Blend / stencil / logicop / scissor**: no verified HW path yet → swrast.
- **Texture**: HW 0x2340 texture block not yet programmed → swrast.
So the accelerated GE path currently serves depth-off, untextured, unblended
gouraud triangles + the 2D clear; the rest is correct via swrast.  Each limit
is one `FALLBACK()` line to lift as the HW path is proven on the card.

## Hardware-trace items to tune on the card (via tools/trident-test)
All funnel through `trident_cmd.c` — the single emission point:
- 2D `dest_config`/pitch encoding; 3D render-target pitch register.
- 3D vertex field split (colour vs u/v) + `0x21C0` setup-mode bits, and the
  16.16 screen-coord / origin convention assumed in `trident_tris.c`.
- texture format + 0x2340-0x2368 programming (to lift the texture fallback).
- then lift TRIDENT_FALLBACK_DEPTH/BLEND once a HW path is confirmed (if any).
