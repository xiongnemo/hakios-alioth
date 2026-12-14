/*
 * (P6.4) What the camera asks of the compute DSP's driver (bsd/dev/hakios.cdsp.c; boot-args cdsp=1 camera_dsp=1;
 * notes/cdsp-camera-p64-design.md): its state, its fixed slots of addresses -- three of 16 MB for the camera's ring
 * of frames, twelve of 4 MB for the pictures' surfaces -- and PREVIEW2 (devices/redmi-k40/dsp/hkdsp_abi.h) through
 * the camera's own slot of calls. Used by bsd/dev/hakios.camera.c.
 */
#ifndef _SYS_HAKIOS_CDSP_H_
#define _SYS_HAKIOS_CDSP_H_

#include <stdint.h>
#include <mach/vm_types.h>

enum {
	HAKIOS_CDSP_CAMERA_OFF,         /* camera_dsp=1 not given, or cdsp=1 not */
	HAKIOS_CDSP_CAMERA_STARTING,    /* the checks still run: the CPU makes the pictures until ... */
	HAKIOS_CDSP_CAMERA_READY,       /* ... service mode is up */
	HAKIOS_CDSP_CAMERA_GONE,        /* not in this boot: the checks failed, a call was not answered, the DSP gave up */
};

#define HAKIOS_CDSP_RING_SLOTS          3
#define HAKIOS_CDSP_RING_SLOT_BYTES     (16u << 20)
#define HAKIOS_CDSP_SURFACE_SLOTS       12
#define HAKIOS_CDSP_SURFACE_SLOT_BYTES  (4u << 20)

int hakios_cdsp_camera_state(void);
/*
 * Fixed slot n (0-2 the ring's, 3-14 the surfaces') made `bytes' of wired kernel memory at `memory' (4 KB-aligned,
 * at most the slot's size), whatever it held before: the DSP's address of it, 0 if it cannot be. Unmapped: nothing.
 */
uint64_t hakios_cdsp_map_fixed(unsigned n, vm_offset_t memory, uint64_t bytes);
void hakios_cdsp_unmap_fixed(unsigned n);
/*
 * PREVIEW2 through the camera's slot: the parameters (struct hkdsp_isp2 and its maps) and the 4096-byte gamma table
 * copied, the frame and the two planes in fixed slots already (their kernel address and the DSP's) -- the frame one
 * the processors never wrote (no cache upkeep for it), the planes cleaned and invalidated around the call. 0, or an
 * errno (ENXIO: not now, ETIMEDOUT: no answer within timeout_ms -- then not in this boot); the skel's answer in *result.
 */
int hakios_cdsp_camera_render(const void *params, uint32_t params_bytes, const uint8_t *gamma, vm_offset_t frame,
    uint64_t frame_at, uint32_t frame_bytes, vm_offset_t y, uint64_t y_at, uint32_t y_bytes, vm_offset_t uv, uint64_t uv_at,
    uint32_t uv_bytes, uint32_t timeout_ms, int32_t *result);

#endif /* _SYS_HAKIOS_CDSP_H_ */
