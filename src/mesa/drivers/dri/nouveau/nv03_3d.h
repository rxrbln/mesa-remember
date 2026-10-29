/* SPDX-License-Identifier: MIT */
/*
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 *
 * NV03 (RIVA 128) D3D textured triangle (class 0x48) and the NV3 surface /
 * 2D methods nouveau_vieux uses, from the vendor nv3ogl.dll / nv3dd32.dll /
 * nv3rm.vxd (docs/nv03/agent-nv3-3d-classes.md).
 */
#ifndef __NV03_3D_H__
#define __NV03_3D_H__

/* surfaces 0x58..0x5b = PGRAPH surface slots 0..3; pitch is executed by the
 * kernel (RM software method) */
#define NV03_SURFACE_COLOR_FORMAT			0x00000300
#define NV03_SURFACE_COLOR_FORMAT_X1R5G5B5		0x01000000
#define NV03_SURFACE_COLOR_FORMAT_Z16			0x01010001
#define NV03_SURFACE_PITCH				0x00000308
#define NV03_SURFACE_OFFSET				0x0000030c

#define NV03_CLIP_POINT					0x00000300
#define NV03_CLIP_SIZE					0x00000304

/* rect 0x1e: x low, y high (unlike the GDI rect) */
#define NV03_RECT_COLOR_FORMAT				0x00000300
#define NV03_RECT_COLOR					0x00000304
#define NV03_RECT_POINT					0x00000400
#define NV03_RECT_SIZE					0x00000404

/* colour format software method of the drawing classes (format index) */
#define NV03_GDI_COLOR_FORMAT_X1R5G5B5			0x00000000
#define NV03_PATTERN_COLOR_FORMAT_X1R5G5B5		0x00100000
#define NV03_PATTERN_SHAPE				0x00000308
#define NV03_PATTERN_MONO_COLOR(i)			(0x00000310 + (i) * 4)
#define NV03_PATTERN_MONO_PATTERN(i)			(0x00000318 + (i) * 4)

/* D3D triangle 0x48 */
#define NV03_D3D_TEXTURE_DMA				0x00000300
#define NV03_D3D_TEXTURE_OFFSET				0x00000304
#define NV03_D3D_TEXTURE_FORMAT				0x00000308
#define  NV03_D3D_TEXTURE_FORMAT_A1R5G5B5		0x00000000
#define  NV03_D3D_TEXTURE_FORMAT_X1R5G5B5		0x00100000
#define  NV03_D3D_TEXTURE_FORMAT_A4R4G4B4		0x00200000
#define  NV03_D3D_TEXTURE_FORMAT_R5G6B5			0x00300000
#define  NV03_D3D_TEXTURE_FORMAT_LEVEL_MIN__SHIFT	24
#define  NV03_D3D_TEXTURE_FORMAT_LEVEL_MAX__SHIFT	28
#define NV03_D3D_TEXTURE_FILTER				0x0000030c
#define  NV03_D3D_TEXTURE_FILTER_DEFAULT		0x00f40000
#define NV03_D3D_FOG_COLOR				0x00000310
#define NV03_D3D_CONTROL				0x00000314
#define  NV03_D3D_CONTROL_BASE				0x00001000
#define  NV03_D3D_CONTROL_LINEAR			0x00000002
#define  NV03_D3D_CONTROL_WRAP_S_REPEAT			0x00000010
#define  NV03_D3D_CONTROL_WRAP_S_CLAMP			0x00000030
#define  NV03_D3D_CONTROL_WRAP_T_REPEAT			0x00000040
#define  NV03_D3D_CONTROL_WRAP_T_CLAMP			0x000000c0
#define  NV03_D3D_CONTROL_ALPHA_TEST			0x00000100
#define  NV03_D3D_CONTROL_BLEND_OFF			0x00000c00
#define  NV03_D3D_CONTROL_ZFUNC__SHIFT			16
#define  NV03_D3D_CONTROL_ZWRITE			0x00300000
#define  NV03_D3D_CONTROL_ZWRITE_ALPHA			0x00200000
#define  NV03_D3D_CONTROL_ZTEST				0x03000000
#define  NV03_D3D_CONTROL_NO_ZTEST			0x04081000
#define NV03_D3D_ALPHA					0x00000318
#define  NV03_D3D_ALPHA_FUNC__SHIFT			8
#define  NV03_D3D_ALPHA_OFF				0x00000800

/* vertices: 8 dwords each, slot word, ARGB, x, y, z, rhw, s, t; the slot
 * word [3:0] stores the vertex, a word naming three slots draws them */
#define NV03_D3D_TLVERTEX(i)				(0x00001000 + (i) * 0x20)
#define NV03_D3D_TLVERTEX_SIZE				8
#define NV03_D3D_TLVERTEX_FOG__SHIFT			24

#endif
