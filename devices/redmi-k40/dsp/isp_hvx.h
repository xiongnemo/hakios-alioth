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

/* where R, G0, G1 and B are in a 2x2 cell (0 top left .. 3 bottom right) for a Bayer order */
void hkisp_cell_sites(uint32_t bayer, int site[4]);

/* two rows of R, G, B planes (n pixels) as NV12 (y1 NULL: no second Y row), camera_isp.c's nv12_planes() exactly */
void hkisp_nv12(const uint8_t *const p0[3], const uint8_t *const p1[3], uint32_t n, uint8_t *y0, uint8_t *y1, uint8_t *uv,
    int video, int scalar);

/* ---- PREVIEW2 (isp2_hvx.c) ------------------------------------------------------------------------------------- */

#define HKISP2_MAX_WIDTH        4096    /* the picture's pixels across */
#define HKISP2_MAX_HEIGHT       8192
#define HKISP2_STRIP            128     /* picture pixels a step (a byte vector) */
#define HKISP2_STRIPS           (HKISP2_MAX_WIDTH / HKISP2_STRIP)
#define HKISP2_WPAD             (HKISP2_MAX_WIDTH + HKISP2_STRIP)
#define HKISP2_DSTS             6       /* vgather destinations a lane has in VTCM */
#define HKISP2_VTCM_GAMMA       8192    /* the gamma table as halfwords, at the start of VTCM */

/* the call: its parameters checked and what follows from them -- read-only while the lanes work */
struct hkisp2_call {
	struct hkdsp_isp2 p;
	const uint16_t  *rowmap;        /* (in the parameters' buffer) */
	uint16_t        col[HKISP2_WPAD] __attribute__((aligned(128)));    /* colmap, the last strip filled with its last */
	/* each picture column's lens shading grid column lx (0..16) << 16 | how far on to the next (Q16), even / odd */
	uint32_t        lxfx[HKISP2_WPAD] __attribute__((aligned(128)));
	uint8_t         lxlo[HKISP2_WPAD / 32], lxhi[HKISP2_WPAD / 32];  /* each 32 of lxfx: its lowest and highest lx */
	uint16_t        smin[HKISP2_STRIPS + 1], smax[HKISP2_STRIPS + 1];      /* each strip's lowest and highest cell */
	uint8_t         direct[HKISP2_STRIPS + 1];      /* its cells are smin, smin + 1, ... (128 of them): no gather */
	uint32_t        cmin, cmax, xa;         /* the cells the picture takes; the lines unpacked from cell xa (even) */
	uint32_t        strips, wpad;           /* whole strips; their pixels */
	size_t          raw_len;
	int             site[4];
	int32_t         mh[3][3];               /* m's whole steps (signed) ... */
	uint32_t        ml[3][3];               /* ... and its 1/65536ths (0..65535): m = mh + ml / 65536 */
	int             scalar, video, lsc, ascending, no_vtcm;
	const uint8_t   *gamma;
	const uint16_t  *gamma16;               /* the table as halfwords in VTCM (NULL: plain loads) */
};

/*
 * A lane: one worker's memory, for a band of rows (S3: one per HVX thread). Its VTCM: three windows of a cell row's
 * R, G0 + G1, B (win_cells each; 0: no VTCM, plain gathers) and the vgather destinations.
 */
struct hkisp2_lane {
	uint16_t        l0[2 * HKISP_MAX_CELLS + 512] __attribute__((aligned(128)));       /* the cell row's two lines */
	uint16_t        l1[2 * HKISP_MAX_CELLS + 512] __attribute__((aligned(128)));
	/* the lens shading along the picture's row at grid row ly (h0, Q20 + 8) and on to ly + 1 (d), per 64 columns: even, odd */
	int32_t         h0[3][HKISP2_WPAD] __attribute__((aligned(128)));
	int32_t         d[3][HKISP2_WPAD] __attribute__((aligned(128)));
	int32_t         ly;             /* -1: none yet */
	uint16_t        cells[3][HKISP2_STRIP] __attribute__((aligned(128)));  /* a strip's R, G0 + G1, B (plain gather) */
	uint16_t        step[3][HKISP2_STRIP] __attribute__((aligned(128)));   /* their steps (plain gamma) */
	uint8_t         plane[2][3][HKISP2_WPAD] __attribute__((aligned(128)));        /* two picture rows' R, G, B */
	uint16_t        *win[3];        /* VTCM */
	uint32_t        win_cells;
	uint32_t        w0, w1;         /* the cells in the windows now (w0 = w1: none) */
	void            *dst;           /* HKISP2_DSTS vectors of VTCM (NULL: none) */
};

/*
 * The call checked (params: in0, params_len bytes; the other buffers' lengths) and worked out; gamma16: VTCM for the
 * gamma table as halfwords (HKISP2_VTCM_GAMMA bytes, filled here) or NULL; scalar: no HVX here (the plain road, and
 * not a vector instruction). 0 or an HKDSP_E_*.
 */
int hkisp2_prepare(struct hkisp2_call *k, const void *params, size_t params_len, const uint8_t *gamma, size_t raw_len,
    size_t y_len, size_t uv_len, uint16_t *gamma16, int scalar);
/* a lane's VTCM: `bytes' at vtcm (128-aligned; NULL or too few: none) */
void hkisp2_lane_vtcm(struct hkisp2_lane *lane, uint8_t *vtcm, uint32_t bytes);
/* the picture's rows row0 .. row1 (row0 even, row1 even or out_height, within the call's) by one lane */
void hkisp2_rows(const struct hkisp2_call *k, struct hkisp2_lane *lane, const uint8_t *raw, uint8_t *y, uint8_t *uv,
    uint32_t row0, uint32_t row1);

#endif
