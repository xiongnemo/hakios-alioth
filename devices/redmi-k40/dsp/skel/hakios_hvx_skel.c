/*
 * Our skel for the compute DSP (cDSP, Hexagon v66 with HVX) of the Redmi K40: libhakios_hvx_skel.so, loaded into an
 * unsigned user process (fastrpc_shell_unsigned_3) by the kernel's FastRPC caller (bsd/dev/hakios.cdsp.c, cdsp=1).
 * The method table is ../hkdsp_abi.h, written by hand; built with upstream clang and ld.lld alone (../build.sh), the
 * way lightforge-hvx (github.com/LibreStatic/lightforge-hvx, MIT) showed it can be done: no Hexagon SDK, no QAIC.
 *
 * Methods: the module table's open/close, INFO (the "hello": a constant, the HVX lock in 128-byte mode, the DSP's
 * counters), ADD_U8 (two buffers added with HVX: the round trip with data), RAW10_UNPACK and PREVIEW_NV12
 * (../isp_hvx.c: camera_isp.c's preview road, one pixel per cell), PREVIEW2 (../isp2_hvx.c: that road whole -- maps,
 * lens shading, the full colour matrix; P6.4). One call at a time (static scratch): the kernel sends them so.
 */
#include <stddef.h>
#include <stdint.h>
#include "hkdsp_rt.h"
#include "../hkdsp_abi.h"
#include "../isp_hvx.h"

static struct hkisp_scratch scratch;
static struct hkisp2_call call2;        /* PREVIEW2's: the call, and its one lane (S3: one per HVX thread) */
static struct hkisp2_lane lane2;
static uint32_t calls, opens;
static uint8_t *vtcm;                   /* VTCM (16 KB unless PREVIEW2 asks for more): the gamma table as halfwords */
static uint32_t vtcm_bytes;             /* (8 KB), then vgather's room (PREVIEW2: its lane's windows of cells) */

static int
hvx_begin(void)
{
	return qurt_hvx_lock != 0 ? qurt_hvx_lock(QURT_HVX_MODE_128B) : -1000;
}

static void
hvx_end(int locked)
{
	if (locked == 0 && qurt_hvx_unlock != 0) {
		qurt_hvx_unlock();
	}
}

static uint32_t
imports(void)
{
	uint32_t bits = 0, i = 0;

#define HKDSP_BIT(name) bits |= (name != 0 ? 1u : 0u) << i++;
	HKDSP_IMPORTS(HKDSP_BIT)
#undef HKDSP_BIT
	return bits;
}

static void
copy(void *to, const void *from, uint32_t n)
{
	uint8_t *t = to;
	const uint8_t *f = from;

	while (n-- > 0) {
		*t++ = *f++;
	}
}

static int
info(hkdsp_remote_arg *out)
{
	struct hkdsp_info i;
	int locked;

	if (out->buf.len < sizeof(i)) {
		return HKDSP_E_SIZE;
	}
	i.magic = HKDSP_MAGIC;
	i.version = HKDSP_VERSION;
	i.arch = __HEXAGON_ARCH__;
	i.hvx_bytes = __HVX_LENGTH__;
	i.pcycles = hkdsp_pcycles();
	i.utimer = hkdsp_utimer();
	locked = hvx_begin();
	i.hvx_lock = locked;
	i.hvx_mode = qurt_hvx_get_mode != 0 ? (uint32_t)qurt_hvx_get_mode() : ~0u;
	hvx_end(locked);
	i.hvx_units = qurt_hvx_get_units != 0 ? (uint32_t)qurt_hvx_get_units() : ~0u;
	i.vtcm_bytes = vtcm_bytes;
	i.calls = calls;
	i.imports = imports();
	copy(out->buf.pv, &i, sizeof(i));
	return 0;
}

/*
 * VTCM of `want' bytes (16 KB .. 256 KB, the cDSP's whole), held until the last close: asked for again only when a call
 * wants another size; 16 KB when the size wanted is refused (what an unsigned process was given on 12-13)
 */
static void
vtcm_hold(uint32_t want)
{
	want = want < 16384 ? 16384 : want > (256u << 10) ? 256u << 10 : (want + 4095) & ~4095u;
	if (vtcm != NULL && vtcm_bytes == want) {
		return;
	}
	if (vtcm != NULL && HAP_release_VTCM != 0) {
		HAP_release_VTCM(vtcm);
		vtcm = NULL;
		vtcm_bytes = 0;
		scratch.gamma16 = NULL;
		scratch.gather16 = NULL;
	}
	if (vtcm == NULL && HAP_request_VTCM != 0) {
		vtcm = HAP_request_VTCM(want, 1);
		vtcm_bytes = vtcm != NULL ? want : 0;
		if (vtcm == NULL && want != 16384) {
			vtcm = HAP_request_VTCM(16384, 1);
			vtcm_bytes = vtcm != NULL ? 16384 : 0;
		}
		HKDSP_LOG("hakios_hvx: VTCM %p, %u bytes", (void *)vtcm, (unsigned)vtcm_bytes);
	}
}

/* the gamma table in VTCM for vgather (false when there is no VTCM for us) */
static int
gather_table(const uint8_t *gamma)
{
	if (vtcm == NULL) {
		vtcm_hold(16384);
	}
	if (vtcm == NULL) {
		return 0;
	}
	uint16_t *t = (uint16_t *)vtcm;

	for (int i = 0; i < 4096; i++) {
		t[i] = gamma[i];
	}
	scratch.gamma16 = t;
	scratch.gather16 = (uint16_t *)(vtcm + 8192);
	return 1;
}

static int
preview(uint32_t sc, hkdsp_remote_arg *a)
{
	struct hkdsp_isp p;
	int locked, rc;

	if (HKDSP_SC_IN(sc) != 3 || HKDSP_SC_OUT(sc) != 2) {
		return HKDSP_E_SCALARS;
	}
	if (a[0].buf.len < sizeof(p) || a[2].buf.len < 4096) {
		return HKDSP_E_SIZE;
	}
	copy(&p, a[0].buf.pv, sizeof(p));
	if ((p.flags & HKDSP_ISP_GATHER) != 0 && !gather_table(a[2].buf.pv)) {
		p.flags &= ~HKDSP_ISP_GATHER;
	}
	locked = hvx_begin();
	if (locked != 0) {
		p.flags |= HKDSP_ISP_SCALAR;            /* (no HVX for us: the plain road, never a vector instruction) */
	}
	rc = hkisp_preview_nv12(&p, a[1].buf.pv, a[1].buf.len, a[2].buf.pv, a[3].buf.pv, a[3].buf.len, a[4].buf.pv,
	    a[4].buf.len, &scratch);
	hvx_end(locked);
	return rc;
}

/* CLOCK: a busy loop of `ticks' of the 19.2 MHz timer (or loops_max turns), the cycles and ticks it took */
static int
clock_read(uint32_t sc, hkdsp_remote_arg *a)
{
	struct hkdsp_clock_ask ask;
	struct hkdsp_clock out;
	volatile uint32_t turns = 0;
	uint64_t c0, t0, t = 0;

	if (HKDSP_SC_IN(sc) != 1 || HKDSP_SC_OUT(sc) != 1) {
		return HKDSP_E_SCALARS;
	}
	if (a[0].buf.len < sizeof(ask) || a[1].buf.len < sizeof(out)) {
		return HKDSP_E_SIZE;
	}
	copy(&ask, a[0].buf.pv, sizeof(ask));
	if (ask.ticks > 19200000u) {
		return HKDSP_E_PARAM;
	}
	t0 = hkdsp_utimer();
	c0 = hkdsp_pcycles();
	while ((t = hkdsp_utimer() - t0) < ask.ticks && turns < ask.loops_max) {
		turns = turns + 1;
	}
	out.pcycles = hkdsp_pcycles() - c0;
	out.ticks = t;
	out.loops = turns;
	out.reserved = 0;
	copy(a[1].buf.pv, &out, sizeof(out));
	return 0;
}

/* PREVIEW2: in struct hkdsp_isp2 + maps, the frame, gamma[4096]; out Y, CbCr (isp2_hvx.c) */
static int
preview2(uint32_t sc, hkdsp_remote_arg *a)
{
	struct hkdsp_isp2 head;
	int locked, rc;

	if (HKDSP_SC_IN(sc) != 3 || HKDSP_SC_OUT(sc) != 2) {
		return HKDSP_E_SCALARS;
	}
	if (a[0].buf.len < sizeof(head) || a[2].buf.len < 4096) {
		return HKDSP_E_SIZE;
	}
	copy(&head, a[0].buf.pv, sizeof(head));
	if ((head.flags & (HKDSP_ISP2_NO_VTCM | HKDSP_ISP_SCALAR)) == 0) {
		vtcm_hold(head.vtcm_bytes);
	}
	locked = hvx_begin();
	rc = hkisp2_prepare(&call2, a[0].buf.pv, a[0].buf.len, a[2].buf.pv, a[1].buf.len, a[3].buf.len, a[4].buf.len,
	    vtcm != NULL && vtcm_bytes >= HKISP2_VTCM_GAMMA ? (uint16_t *)vtcm : NULL, locked != 0);
	if (rc == 0) {
		/* (the lane's VTCM: what the gamma table leaves; S3 splits it between the lanes) */
		hkisp2_lane_vtcm(&lane2, vtcm != NULL && vtcm_bytes > HKISP2_VTCM_GAMMA ? vtcm + HKISP2_VTCM_GAMMA : NULL,
		    vtcm != NULL && vtcm_bytes > HKISP2_VTCM_GAMMA ? vtcm_bytes - HKISP2_VTCM_GAMMA : 0);
		hkisp2_rows(&call2, &lane2, a[1].buf.pv, a[3].buf.pv, a[4].buf.pv, call2.p.first_row, call2.p.end_row);
	}
	hvx_end(locked);
	return rc;
}

static int
unpack(uint32_t sc, hkdsp_remote_arg *a)
{
	struct hkdsp_isp p;
	int locked;

	if (HKDSP_SC_IN(sc) != 2 || HKDSP_SC_OUT(sc) != 1) {
		return HKDSP_E_SCALARS;
	}
	if (a[0].buf.len < sizeof(p)) {
		return HKDSP_E_SIZE;
	}
	copy(&p, a[0].buf.pv, sizeof(p));
	if (p.width == 0 || p.width > 16384 || (p.width & 3) != 0 || p.end_row <= p.first_row || p.end_row > p.height ||
	    p.stride < (p.width >> 2) * 5) {
		return HKDSP_E_PARAM;
	}
	if ((uint64_t)p.end_row * p.stride > a[1].buf.len ||
	    (uint64_t)(p.end_row - p.first_row) * p.width * 2 > a[2].buf.len) {
		return HKDSP_E_SIZE;
	}
	const uint8_t *raw = a[1].buf.pv, *end = raw + a[1].buf.len;
	uint16_t *out = a[2].buf.pv;

	hkisp_init();
	locked = hvx_begin();
	for (uint32_t y = p.first_row; y < p.end_row; y++, out += p.width) {
		hkisp_unpack_raw10(raw + (size_t)y * p.stride, end, 0, p.width, p.black, out, locked != 0);
	}
	hvx_end(locked);
	return 0;
}

HKDSP_EXPORT int
hakios_hvx_skel_handle_invoke(uint64_t handle, uint32_t sc, hkdsp_remote_arg *a)
{
	uint32_t in = HKDSP_SC_IN(sc), out = HKDSP_SC_OUT(sc);

	(void)handle;
	calls++;
	switch (HKDSP_SC_METHOD(sc)) {
	case HKDSP_M_OPEN:
		/* in: int32 length, the URI; out handle: a[2] */
		if (in != 2 || out != 0 || HKDSP_SC_HOUT(sc) != 1) {
			return HKDSP_E_SCALARS;
		}
		hkisp_init();
		a[2].h64 = 0x484b0000u | (++opens & 0xffff);
		HKDSP_LOG("hakios_hvx: open #%u", (unsigned)opens);
		return 0;
	case HKDSP_M_CLOSE:
		if (opens > 0 && --opens == 0 && vtcm != NULL && HAP_release_VTCM != 0) {
			HAP_release_VTCM(vtcm);
			vtcm = NULL;
			vtcm_bytes = 0;
			scratch.gamma16 = NULL;
			scratch.gather16 = NULL;
		}
		return 0;
	case HKDSP_M_INFO:
		if (in != 0 || out != 1) {
			return HKDSP_E_SCALARS;
		}
		return info(&a[0]);
	case HKDSP_M_ADD_U8: {
		if (in != 2 || out != 1) {
			return HKDSP_E_SCALARS;
		}
		uint32_t n = a[0].buf.len;
		int locked;

		if (a[1].buf.len != n || a[2].buf.len < n) {
			return HKDSP_E_SIZE;
		}
		locked = hvx_begin();
		hkisp_add_u8(a[0].buf.pv, a[1].buf.pv, a[2].buf.pv, n, locked != 0);
		hvx_end(locked);
		return 0;
	}
	case HKDSP_M_RAW10_UNPACK:
		return unpack(sc, a);
	case HKDSP_M_PREVIEW_NV12:
		return preview(sc, a);
	case HKDSP_M_PREVIEW2:
		return preview2(sc, a);
	case HKDSP_M_CLOCK:
		return clock_read(sc, a);
	default:
		return HKDSP_E_METHOD;
	}
}
