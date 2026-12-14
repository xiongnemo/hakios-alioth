/*
 * The wire protocol between the kernel (bsd/dev/hakios.cdsp.c, the FastRPC caller) and our skel on the compute DSP
 * (skel/hakios_hvx_skel.c): plain C, no Hexagon SDK and no QAIC -- the method table is written here by hand.
 *
 * FastRPC's "scalars" word says which method of a handle is called and how many buffers and handles go in and out:
 *   bits 31-29 attributes, 28-24 method, 23-16 input buffers, 15-8 output buffers, 7-4 input handles, 3-0 output
 *   handles. The argument array (remote_arg) lists the input buffers first, then the output buffers, then the
 *   handles. On the DSP a buffer is {32-bit address, 32-bit length}, 8 bytes; the caller's side is its own business.
 *
 * Our skel is a "handle64" module (as Xiaomi's libcamera_nn_skel.so on this phone): the DSP's module table loads it by
 * the name in the URI below and calls hakios_hvx_skel_handle_invoke(handle, scalars, args) for every call, method 0
 * being open (in: the URI's length as int32, the URI; out: a 64-bit handle) and method 1 close, the module table's
 * own convention (quic/fastrpc src/mod_table.c, BSD-3-Clause, read for the convention; lightforge-hvx's
 * docs/cdsp-spike.md, MIT, measured it on a cDSP). Our methods start at 2.
 *
 * Every structure here is little-endian, naturally aligned, without pointers: the kernel fills them as bytes.
 */
#ifndef HKDSP_ABI_H
#define HKDSP_ABI_H

#include <stdint.h>

#define HKDSP_SCALARS(attr, method, in, out, hin, hout)                                                              \
	((((uint32_t)(attr) & 0x7) << 29) | (((uint32_t)(method) & 0x1f) << 24) | (((uint32_t)(in) & 0xff) << 16) |   \
	    (((uint32_t)(out) & 0xff) << 8) | (((uint32_t)(hin) & 0xf) << 4) | ((uint32_t)(hout) & 0xf))
#define HKDSP_SC_METHOD(sc)     (((sc) >> 24) & 0x1f)
#define HKDSP_SC_IN(sc)         (((sc) >> 16) & 0xff)
#define HKDSP_SC_OUT(sc)        (((sc) >> 8) & 0xff)
#define HKDSP_SC_HIN(sc)        (((sc) >> 4) & 0xf)
#define HKDSP_SC_HOUT(sc)       ((sc) & 0xf)

/* the skel's file and the URI the kernel opens it by (remotectl's open, handle 0; a bare file name) */
#define HKDSP_SKEL_FILE         "libhakios_hvx_skel.so"
#define HKDSP_SKEL_URI          "file:///libhakios_hvx_skel.so?hakios_hvx_skel_handle_invoke&_modver=1.0&_dom=cdsp"

enum {
	HKDSP_M_OPEN = 0,               /* (the module table's) in: int32 length, URI; out handle: h64 */
	HKDSP_M_CLOSE = 1,
	HKDSP_M_INFO = 2,               /* out: struct hkdsp_info -- the "hello": a constant and what the DSP says */
	HKDSP_M_ADD_U8 = 3,             /* in: a, b (same length); out: a + b saturated, per byte (HVX) */
	HKDSP_M_RAW10_UNPACK = 4,       /* in: struct hkdsp_isp, the frame; out: lines first_row..end_row as uint16 */
	HKDSP_M_PREVIEW_NV12 = 5,       /* in: struct hkdsp_isp, the frame, gamma[4096]; out: Y, CbCr of the rows */
	HKDSP_M_PREVIEW2 = 6,           /* in: struct hkdsp_isp2 + its maps, the frame, gamma[4096]; out: Y, CbCr (skel v2) */
	HKDSP_M_CLOCK = 7,              /* in: struct hkdsp_clock_ask; out: struct hkdsp_clock -- the DSP's clock, read busy (v2) */
	HKDSP_M_COUNT
};

/* scalars of each of our methods, as the kernel must send them */
#define HKDSP_SC_INFO           HKDSP_SCALARS(0, HKDSP_M_INFO, 0, 1, 0, 0)
#define HKDSP_SC_ADD_U8         HKDSP_SCALARS(0, HKDSP_M_ADD_U8, 2, 1, 0, 0)
#define HKDSP_SC_RAW10_UNPACK   HKDSP_SCALARS(0, HKDSP_M_RAW10_UNPACK, 2, 1, 0, 0)
#define HKDSP_SC_PREVIEW_NV12   HKDSP_SCALARS(0, HKDSP_M_PREVIEW_NV12, 3, 2, 0, 0)
#define HKDSP_SC_PREVIEW2       HKDSP_SCALARS(0, HKDSP_M_PREVIEW2, 3, 2, 0, 0)
#define HKDSP_SC_CLOCK          HKDSP_SCALARS(0, HKDSP_M_CLOCK, 1, 1, 0, 0)

#define HKDSP_MAGIC             0x534b4448u     /* "HDKS" */
#define HKDSP_VERSION           2               /* 2: PREVIEW2, CLOCK */

/* errors of ours (the FastRPC answer's value; 0 is success) */
enum {
	HKDSP_E_SCALARS = 0x4b01,       /* the wrong number of buffers for the method */
	HKDSP_E_SIZE = 0x4b02,          /* a buffer too small for what the parameters say */
	HKDSP_E_PARAM = 0x4b03,         /* parameters out of range */
	HKDSP_E_METHOD = 0x4b0f,
};

struct hkdsp_info {
	uint32_t        magic;          /* HKDSP_MAGIC */
	uint32_t        version;        /* HKDSP_VERSION */
	uint32_t        arch;           /* __HEXAGON_ARCH__ the skel was built for (66) */
	uint32_t        hvx_bytes;      /* the vector length it was built for (128) */
	int32_t         hvx_lock;       /* qurt_hvx_lock(128B)'s answer (-1000: not exported) */
	uint32_t        hvx_mode;       /* qurt_hvx_get_mode() while locked (1: 128B; ~0: not exported) */
	uint32_t        hvx_units;      /* qurt_hvx_get_units() (bits 15-8: 128B contexts; ~0: not exported) */
	uint32_t        vtcm_bytes;     /* VTCM the skel holds for its tables (0: none given) */
	uint64_t        pcycles;        /* the DSP's cycle counter (UPCYCLE) when the call came */
	uint64_t        utimer;         /* its 19.2 MHz timer (UTIMER) */
	uint32_t        calls;          /* calls into the skel since it was loaded */
	uint32_t        imports;        /* bit i: the i-th optional import (hkdsp_rt.h's list) was resolved */
};

/*
 * CLOCK (P6.4 S1): the DSP's clock read inside ONE call that keeps its thread busy -- check 5 read it from two INFOs
 * 100 ms apart and got ~1 MHz, which is not believable (its cycle counter likely counts only while our thread runs):
 * a loop until the 19.2 MHz timer has moved `ticks` (or `loops_max` turns: qemu's timer stands still), the cycles
 * and the timer's ticks it took, and the turns (a loop of a known few instructions: a second reading).
 */
struct hkdsp_clock_ask {
	uint32_t        ticks;          /* of the 19.2 MHz timer to spin for (at most 19,200,000: a second) */
	uint32_t        loops_max;
};
struct hkdsp_clock {
	uint64_t        pcycles;        /* the cycle counter's move over the loop */
	uint64_t        ticks;          /* the timer's */
	uint32_t        loops;
	uint32_t        reserved;
};

/*
 * camera_isp.c's preview road (one pixel per 2x2 cell), as far as the DSP does it today: the RAW10 lines unpacked,
 * the black level off, each cell's R, the mean of its two G and B; the white balance's and AE's gains with the colour
 * matrix's diagonal folded in (identity matrix, no lens shading yet), in 1/256 steps -- the pipe's m[c][c] of
 * camera_isp.c times 256, so that m = gain_q8 / 256 exactly: camera_isp.c's float path is then exact too and the two
 * agree byte for byte (devices/redmi-k40/dsp/test); the gamma table's step, the table, BT.601 NV12. One picture pixel
 * per cell (the picture's size is the crop's: x0, y0 in cells; the scaled roads stay on the CPU for now).
 */
struct hkdsp_isp {
	uint32_t        width, height;  /* the frame, in pixels */
	uint32_t        stride;         /* bytes from one RAW10 line to the next */
	uint32_t        bayer;          /* 0 RGGB, 1 GRBG, 2 GBRG, 3 BGGR (hakios.camera.h) */
	uint32_t        black;          /* the black level, 10-bit steps */
	uint32_t        gain_q8[3];     /* R, G, B: the gamma table's steps per 10-bit step above black, times 256 */
	uint32_t        x0, y0;         /* the picture's first cell */
	uint32_t        out_width;      /* the picture's width = cells across (even) */
	uint32_t        first_row, end_row;     /* the rows asked for (picture rows; even first_row) */
	uint32_t        y_stride, uv_stride;    /* bytes per line of the two planes in the output buffers */
	uint32_t        flags;          /* HKDSP_ISP_* */
};
#define HKDSP_ISP_VIDEO_RANGE   0x1     /* 420v (16-235) rather than 420f */
#define HKDSP_ISP_SCALAR        0x2     /* the plain C road, to compare */
#define HKDSP_ISP_GATHER        0x4     /* the gamma table by vgather (needs it in VTCM on the DSP) */

/*
 * PREVIEW2 (P6.4): camera_isp.c's whole preview road by cells (preview_setup / preview_row / nv12_planes), which the
 * CPU fills in from its own state (camera_isp.c isp_dsp_preview2()): each picture pixel takes the nearest cell by the
 * column and row maps (the crop, the scaling and the half turn are in them), each cell's R, G0 + G1, B lens-shaded
 * (a 17x13 grid per colour, bilinear between its points), then the colour matrix with the white balance's, AE's
 * digital and the saturation's gains folded in (all 3x3), the gamma table's step (+ 0.5, 0..4095), the table, BT.601
 * NV12. Fixed point (the DSP has no float vectors): its pictures are within a step of the gamma table of
 * camera_isp.c's float road (1-2 codes: dsp/test/compare.py measures it on every change).
 *   in0  struct hkdsp_isp2, then uint16_t colmap[out_width] and uint16_t rowmap[out_height] (from byte `size' on):
 *        picture pixel x of row r is cell colmap[x] (0 .. width / 2 - 1) of cell row rowmap[r] (0 .. height / 2 - 1)
 *   in1  the frame (RAW10)          in2  the gamma table, 4096 bytes
 *   out0 Y                          out1 CbCr (the rows first_row .. end_row of the picture's planes)
 */
struct hkdsp_isp2 {
	uint32_t        size;           /* sizeof(struct hkdsp_isp2): where the maps start */
	uint32_t        width, height;  /* the frame, in pixels */
	uint32_t        stride;         /* bytes from one RAW10 line to the next */
	uint32_t        bayer;          /* 0 RGGB, 1 GRBG, 2 GBRG, 3 BGGR */
	uint32_t        black;          /* the black level, 10-bit steps */
	uint32_t        out_width, out_height;  /* the picture (an even width, at most 4096) */
	uint32_t        first_row, end_row;     /* the rows asked for: an even first_row, end_row even or out_height */
	uint32_t        y_stride, uv_stride;    /* bytes per line of the two planes in the output buffers */
	uint32_t        flags;          /* HKDSP_ISP_VIDEO_RANGE, HKDSP_ISP_SCALAR, HKDSP_ISP2_* */
	uint32_t        vtcm_bytes;     /* VTCM to ask for (0: 16 KB, what an unsigned process was given on 12-13) */
	/*
	 * The gamma table's steps per 10-bit step above black, 1/65536ths: m[c][j] = camera_isp.c's pipe m[c][j], halved
	 * in column 1 (it takes G0 + G1, not their mean). |m| below 128 (column 1: 64) times 65536.
	 */
	int32_t         m[3][3];
	/* the lens shading grid's columns per cell, 16 / (cells across - 1), and rows per cell row, 12 / (cells down - 1), Q32 */
	uint32_t        lsc_dx, lsc_dy;
	uint32_t        lsc[3][13][17]; /* R, G, B gains at the grid's points (corners on the frame's corners), Q20, below 16 */
};
#define HKDSP_ISP2_LSC          0x100   /* lens shading by lsc[] (else none) */
#define HKDSP_ISP2_NO_VTCM      0x200   /* gather cells and gamma by plain loads, VTCM or not (to compare) */

/*
 * (P6.4 S1) The kernel's self-test picture (boot-arg cdsp_selftest=1, bsd/dev/hakios.cdsp.c), made by this one
 * function there and in dsp-check (dsp/test/isp_hvx_test.c), so that CI says what the phone's DSP must give:
 * PREVIEW2 of synth.h's 4000x3000 frame 0 (synth_frame(), seed 0x9e3779b9; the gamma table synth_gamma()) to a
 * 1504x1128 420f picture, turned, lens-shaded (corners ~4x) and through a colour matrix; Y from byte 0, CbCr right
 * after it, both with lines of 1504 bytes. HKDSP_SELFTEST_SUM: FNV-1a (hkdsp_fnv1a()) of the Y, then the CbCr bytes.
 */
#define HKDSP_SELFTEST_W        1504u
#define HKDSP_SELFTEST_H        1128u
#define HKDSP_SELFTEST_PARAMS   ((uint32_t)sizeof(struct hkdsp_isp2) + 2 * (HKDSP_SELFTEST_W + HKDSP_SELFTEST_H))
#define HKDSP_SELFTEST_SUM      0xf5c59650u

static inline void
hkdsp_selftest_params(void *params)     /* HKDSP_SELFTEST_PARAMS bytes, 4-aligned */
{
	static const int32_t m[3][3] = { { 260000, -40000, -10000 }, { -20000, 90000, -15000 }, { 5000, -50000, 200000 } };
	struct hkdsp_isp2 *p = (struct hkdsp_isp2 *)params;
	uint16_t *colmap = (uint16_t *)(p + 1), *rowmap = colmap + HKDSP_SELFTEST_W;
	uint8_t *b = (uint8_t *)params;
	uint32_t step = (2000u << 16) / HKDSP_SELFTEST_W;     /* (camera_isp.c's crop: the whole 2000x1500 cells) */

	for (uint32_t i = 0; i < (uint32_t)sizeof(*p); i++) {
		b[i] = 0;
	}
	p->size = (uint32_t)sizeof(*p);
	p->width = 4000, p->height = 3000, p->stride = 5000, p->bayer = 0, p->black = 64;
	p->out_width = HKDSP_SELFTEST_W, p->out_height = HKDSP_SELFTEST_H;
	p->first_row = 0, p->end_row = HKDSP_SELFTEST_H;
	p->y_stride = HKDSP_SELFTEST_W, p->uv_stride = HKDSP_SELFTEST_W;
	p->flags = HKDSP_ISP2_LSC;
	for (int c = 0; c < 3; c++) {
		for (int j = 0; j < 3; j++) {
			p->m[c][j] = m[c][j];
		}
		for (int gy = 0; gy < 13; gy++) {
			for (int gx = 0; gx < 17; gx++) {
				uint32_t r2 = (uint32_t)((gx - 8) * (gx - 8) * 36 + (gy - 6) * (gy - 6) * 64);

				p->lsc[c][gy][gx] = (1u << 20) + r2 * (600u + 50u * (uint32_t)c);
			}
		}
	}
	p->lsc_dx = (uint32_t)((16ull << 32) / 1999);
	p->lsc_dy = (uint32_t)((12ull << 32) / 1499);
	for (uint32_t x = 0; x < HKDSP_SELFTEST_W; x++) {
		colmap[HKDSP_SELFTEST_W - 1 - x] = (uint16_t)((x * step) >> 16);
	}
	for (uint32_t r = 0; r < HKDSP_SELFTEST_H; r++) {
		rowmap[r] = (uint16_t)((HKDSP_SELFTEST_H - 1 - r) * 1500u / HKDSP_SELFTEST_H);
	}
}

static inline uint32_t
hkdsp_fnv1a(uint32_t h, const uint8_t *p, uint32_t n)
{
	for (uint32_t i = 0; i < n; i++) {
		h = (h ^ p[i]) * 16777619u;
	}
	return h;
}
#define HKDSP_FNV1A_START       2166136261u

#endif
