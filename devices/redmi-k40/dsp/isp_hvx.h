/*
 * camera_isp.c's preview road on the compute DSP's vector unit (HVX, 128-byte vectors, Hexagon v66): the same
 * source builds into the skel (skel/hakios_hvx_skel.c, for the DSP's unsigned process) and into a Linux program for
 * qemu-hexagon (test/isp_hvx_test.c), which CI compares byte for byte with camera_isp.c built for the computer.
 * Freestanding: no C library, no division (Hexagon has none in hardware), no floating point.
 */
#ifndef HKISP_HVX_H
#define HKISP_HVX_H

#include <stddef.h>
#include <stdint.h>
#include "hkdsp_abi.h"

#define HKISP_MAX_CELLS 4096            /* cells across (8192 pixels), as camera_isp.c's PV_CELLS */

/* the scratch one call uses (128-aligned; static in the skel: one call at a time) */
struct hkisp_scratch {
	uint16_t        l0[2 * HKISP_MAX_CELLS + 256] __attribute__((aligned(128)));
	uint16_t        l1[2 * HKISP_MAX_CELLS + 256] __attribute__((aligned(128)));
	uint16_t        step[3][128] __attribute__((aligned(128)));
	uint16_t        gath[128] __attribute__((aligned(128)));   /* vgather's destination (VTCM on the DSP: gather16) */
	uint8_t         plane[2][3][HKISP_MAX_CELLS + 128] __attribute__((aligned(128)));   /* two rows' R, G, B */
	const uint16_t  *gamma16;       /* the gamma table as halfwords, for HKDSP_ISP_GATHER (in VTCM on the DSP) */
	uint16_t        *gather16;      /* where vgather writes (VTCM on the DSP; NULL: gath above) */
};

/* once, before anything else (builds the unpacking networks' masks and checks them; 0 when they are right) */
int hkisp_init(void);

/*
 * n pixels of a RAW10 line from pixel `first' (a multiple of 4), the black level off (not below 0); `end' is the
 * end of the readable memory (the vector road reads up to 256 bytes ahead and stops short of it). scalar: plain C.
 */
void hkisp_unpack_raw10(const uint8_t *line, const uint8_t *end, uint32_t first, uint32_t n, uint32_t black,
    uint16_t *out, int scalar);

/* the rows p->first_row .. p->end_row of the picture (struct hkdsp_isp); 0 or an HKDSP_E_* */
int hkisp_preview_nv12(const struct hkdsp_isp *p, const uint8_t *raw, size_t raw_len, const uint8_t *gamma,
    uint8_t *y, size_t y_len, uint8_t *uv, size_t uv_len, struct hkisp_scratch *s);

/* out[i] = a[i] + b[i] saturated at 255 (n any) */
void hkisp_add_u8(const uint8_t *a, const uint8_t *b, uint8_t *out, uint32_t n, int scalar);

#endif
