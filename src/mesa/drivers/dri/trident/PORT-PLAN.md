# Trident classic DRI driver

Copyright 2026 René Rebe <rene@exactco.de>.

Chip: Trident 3DImage 9750/9850, rasterizer only (software T&L through
`tnl` + `swrast_setup`), one texture unit, 16 bit hardware depth.  Kernel
side: the render-only `drm/trident` driver (uapi `drm-uapi/trident_drm.h`),
built after the s3virge driver; the kernel validates every packet and owns
the register encoding (docs/trident-3d/3D-NOTES.md).

| file | role |
|---|---|
| `trident_screen.{c,h}` | screen, GETPARAM probe, FBConfigs (16/32 bpp, 16 bit depth) |
| `trident_context.{c,h}` | context, DRI2 buffers, depth buffer allocation at the colour pixel pitch |
| `trident_bo.{c,h}` | GEM buffers: create, mmap, flink open, wait/busy |
| `trident_cmdbuf.{c,h}` | packet stream and buffer table (s3v_cmdbuf) |
| `trident_ioctl.{c,h}` | submission, state emission, triangle batches, clears, blits, Flush/Finish |
| `trident_state.{c,h}` | state validation in RunPipeline: depth, cull, draw buffer, clip and fallbacks |
| `trident_tris.{c,h}` | conversion to kernel vertices, render functions, fallback transitions |
| `trident_vb.{c,h}` | `_tnl_install_attrs` vertex: viewport position, colour, one texcoord |
| `trident_tex.{c,h}` | texture objects, target-format texels, upload into VRAM buffers |
| `trident_span.{c,h}`, `trident_swap.h` | swrast access to the buffers, big-endian swaps |
| `trident_dd.{c,h}` | GetString |

## Software fallbacks
Blending, alpha test, fog, logic ops, stencil, partial colour masks,
separate specular, lines and points, scissors or viewports leaving the
render target, textures other than one 2^n 2D level in the target format
with REPLACE, MODULATE or DECAL (RGB), and buffers the engine cannot
address.  They are decided in state validation, so each ends with its state.

## To tune on the card
Through `tools/trident-drm-test` and `tools/trident-bringup.sh`: the open
items of 3D-NOTES §5, then whether the traced 2D ROP and blend state words
allow lifting the blend and logic op fallbacks.
