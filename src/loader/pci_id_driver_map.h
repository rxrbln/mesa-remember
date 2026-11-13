/* Copyright (C) 2026 René Rebe <rene@exactco.de> */
#ifndef _PCI_ID_DRIVER_MAP_H_
#define _PCI_ID_DRIVER_MAP_H_

#include <stdbool.h>
#include <stddef.h>

#ifndef __IS_LOADER
#  error "Only include from loader.c"
#endif

static const int i830_chip_ids[] = {
#define CHIPSET(chip, desc, name) chip,
#include "pci_ids/i830_pci_ids.h"
#undef CHIPSET
};

static const int i915_chip_ids[] = {
#define CHIPSET(chip, desc, name) chip,
#include "pci_ids/i915_pci_ids.h"
#undef CHIPSET
};

static const int i965_chip_ids[] = {
#define CHIPSET(chip, family, family_str, name) chip,
#include "pci_ids/i965_pci_ids.h"
#undef CHIPSET
};

static const int crocus_chip_ids[] = {
#define CHIPSET(chip, family, family_str, name) chip,
#include "pci_ids/crocus_pci_ids.h"
#undef CHIPSET
};

static const int r100_chip_ids[] = {
#define CHIPSET(chip, name, family) chip,
#include "pci_ids/radeon_pci_ids.h"
#undef CHIPSET
};

static const int r200_chip_ids[] = {
#define CHIPSET(chip, name, family) chip,
#include "pci_ids/r200_pci_ids.h"
#undef CHIPSET
};

static const int r300_chip_ids[] = {
#define CHIPSET(chip, name, family) chip,
#include "pci_ids/r300_pci_ids.h"
#undef CHIPSET
};

static const int r600_chip_ids[] = {
#define CHIPSET(chip, name, family) chip,
#include "pci_ids/r600_pci_ids.h"
#undef CHIPSET
};

static const int virtio_gpu_chip_ids[] = {
#define CHIPSET(chip, name, family) chip,
#include "pci_ids/virtio_gpu_pci_ids.h"
#undef CHIPSET
};

static const int vmwgfx_chip_ids[] = {
#define CHIPSET(chip, name, family) chip,
#include "pci_ids/vmwgfx_pci_ids.h"
#undef CHIPSET
};

static const int glint_chip_ids[] = {
   0x0008, /* GLINT Gamma */
};

static const int permedia_chip_ids[] = {
   0x0007, /* 3Dlabs Permedia 2 */
   0x0009, /* 3Dlabs Permedia 2v */
   0x000a, /* 3Dlabs GLINT R3 / Permedia 3 */
};

static const int ti_permedia_chip_ids[] = {
   0x3d07, /* TI TVP4020 Permedia 2 */
};

static const int mystique_chip_ids[] = {
   0x051a, /* MGA-1064SG Mystique */
   0x051e, /* MGA-1064SG Mystique AGP */
   0x051b, /* MGA-2164W Millennium II */
   0x051f, /* MGA-2164W Millennium II AGP */
};

static const int pcx_chip_ids[] = {
   0x002a, /* PowerVR PCX1 */
   0x0046, /* PowerVR PCX2 */
};

static const int i810_chip_ids[] = {
   0x7121, /* i810 */
   0x7123, /* i810 DC-100 */
   0x7125, /* i810E */
   0x1132, /* i815 */
};

bool is_nouveau_vieux(int fd);
bool is_kernel_i915(int fd);
bool is_kernel_mga(int fd);
bool is_kernel_mach64(int fd);
bool is_kernel_r128(int fd);
bool is_kernel_s3virge(int fd);
bool is_kernel_laguna(int fd);
bool is_kernel_i810(int fd);
bool is_kernel_sis(int fd);
bool is_kernel_sis315(int fd);
bool is_kernel_lynx3d(int fd);
bool is_kernel_via(int fd);
bool is_kernel_savage(int fd);
bool is_kernel_tdfx(int fd);
bool is_kernel_i128(int fd);
bool is_kernel_verite(int fd);

static const struct {
   int vendor_id;
   const char *driver;
   const int *chip_ids;
   int num_chips_ids;
   bool (*predicate)(int fd);
} driver_map[] = {
   { 0x8086, "i810", i810_chip_ids, ARRAY_SIZE(i810_chip_ids), is_kernel_i810 },
   { 0x8086, "i830", i830_chip_ids, ARRAY_SIZE(i830_chip_ids) },
   { 0x8086, "i915", i915_chip_ids, ARRAY_SIZE(i915_chip_ids) },
   { 0x8086, "i965", i965_chip_ids, ARRAY_SIZE(i965_chip_ids) },
   { 0x8086, "crocus", crocus_chip_ids, ARRAY_SIZE(crocus_chip_ids) },
   { 0x8086, "iris", NULL, -1, is_kernel_i915 },
   { 0x1002, "mach64", NULL, -1, is_kernel_mach64 },
   { 0x1002, "r128", NULL, -1, is_kernel_r128 },
   { 0x1002, "radeon", r100_chip_ids, ARRAY_SIZE(r100_chip_ids) },
   { 0x1002, "r200", r200_chip_ids, ARRAY_SIZE(r200_chip_ids) },
   { 0x1002, "r300", r300_chip_ids, ARRAY_SIZE(r300_chip_ids) },
   { 0x1002, "r600", r600_chip_ids, ARRAY_SIZE(r600_chip_ids) },
   { 0x1002, "radeonsi", NULL, -1 },
   { 0x10de, "nouveau_vieux", NULL, -1, is_nouveau_vieux },
   { 0x10de, "nouveau", NULL, -1, },
   { 0x1af4, "virtio_gpu", virtio_gpu_chip_ids, ARRAY_SIZE(virtio_gpu_chip_ids) },
   { 0x15ad, "vmwgfx", vmwgfx_chip_ids, ARRAY_SIZE(vmwgfx_chip_ids) },
   { 0x102b, "mystique", mystique_chip_ids, ARRAY_SIZE(mystique_chip_ids), is_kernel_mga },
   { 0x102b, "mga", NULL, -1, is_kernel_mga },
   { 0x3d3d, "glint", glint_chip_ids, ARRAY_SIZE(glint_chip_ids) },
   { 0x3d3d, "permedia", permedia_chip_ids, ARRAY_SIZE(permedia_chip_ids) },
   { 0x104c, "permedia", ti_permedia_chip_ids, ARRAY_SIZE(ti_permedia_chip_ids) },
   { 0x5333, "s3virge", NULL, -1, is_kernel_s3virge },
   { 0x1013, "laguna", NULL, -1, is_kernel_laguna },
   { 0x1039, "sis", NULL, -1, is_kernel_sis },
   { 0x1039, "sis315", NULL, -1, is_kernel_sis315 },
   { 0x126f, "lynx3d", NULL, -1, is_kernel_lynx3d },
   { 0x1033, "pcx", pcx_chip_ids, ARRAY_SIZE(pcx_chip_ids) },
   { 0x1106, "unichrome", NULL, -1, is_kernel_via },
   { 0x5333, "savage", NULL, -1, is_kernel_savage },
   { 0x121a, "tdfx", NULL, -1, is_kernel_tdfx },
   { 0x105d, "i128", NULL, -1, is_kernel_i128 },
   { 0x1163, "verite", NULL, -1, is_kernel_verite },
};

#endif /* _PCI_ID_DRIVER_MAP_H_ */
