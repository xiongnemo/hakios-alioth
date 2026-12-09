/*
 * What our skel takes from the DSP's user process, declared here by hand (no Hexagon SDK): the unsigned shell
 * (/vendor/dsp/cdsp/fastrpc_shell_unsigned_3 on this phone, CDSP.HT.2.3-00584-SM8250-1.418756.2.440287.1) exports
 * these names -- its 3047 dynamic symbols were read with llvm-readelf, nothing else of it -- and its loader resolves
 * them when it loads the skel. Every one is a weak import, so that a missing one is a NULL to test rather than a
 * refused load. The prototypes are the conventions open sources use (lightforge-hvx dsp/dsp_common.h, MIT; Halide's
 * mini_qurt.h, MIT): qurt_hvx_lock(1) asks for the 128-byte mode; HAP_request_VTCM(size, single page) gives a block
 * of the vector unit's own memory or NULL.
 */
#ifndef HKDSP_RT_H
#define HKDSP_RT_H

#include <stdint.h>

#define HKDSP_EXPORT __attribute__((visibility("default")))

/* a FastRPC argument as the DSP sees it: a buffer {address, length} or a handle (8 bytes) */
typedef union {
	struct {
		void            *pv;
		uint32_t        len;
	} buf;
	uint32_t        h;
	uint64_t        h64;
} hkdsp_remote_arg;
_Static_assert(sizeof(hkdsp_remote_arg) == 8, "remote_arg is 8 bytes on the DSP");

#define QURT_HVX_MODE_128B      1

extern int qurt_hvx_lock(int mode) __attribute__((weak));
extern int qurt_hvx_unlock(void) __attribute__((weak));
extern int qurt_hvx_get_mode(void) __attribute__((weak));
extern int qurt_hvx_get_units(void) __attribute__((weak));
extern void *HAP_request_VTCM(unsigned int size, unsigned int single_page) __attribute__((weak));
extern int HAP_release_VTCM(void *p) __attribute__((weak));
extern void HAP_debug_v2(int level, const char *file, int line, const char *format, ...) __attribute__((weak));

/* bit i of hkdsp_info.imports: the i-th of these resolved */
#define HKDSP_IMPORTS(X) X(qurt_hvx_lock) X(qurt_hvx_unlock) X(qurt_hvx_get_mode) X(qurt_hvx_get_units) \
	X(HAP_request_VTCM) X(HAP_release_VTCM) X(HAP_debug_v2)

#define HKDSP_LOG(...)                                                                          \
	do {                                                                                    \
		if (HAP_debug_v2 != 0) {                                                        \
			HAP_debug_v2(2, __FILE__, __LINE__, __VA_ARGS__);                       \
		}                                                                               \
	} while (0)

/* the cycle counter and the 19.2 MHz timer, user registers (0 in the Linux test build under qemu) */
static inline uint64_t
hkdsp_pcycles(void)
{
#ifdef HKDSP_QEMU
	return 0;
#else
	uint64_t v;

	__asm__ volatile("%0 = upcycle" : "=r"(v));
	return v;
#endif
}

static inline uint64_t
hkdsp_utimer(void)
{
#ifdef HKDSP_QEMU
	return 0;
#else
	uint64_t v;

	__asm__ volatile("%0 = utimer" : "=r"(v));
	return v;
#endif
}

#endif
