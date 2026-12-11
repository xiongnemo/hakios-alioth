/*
 * Our skel (libhakios_hvx_skel.so) loaded into an unsigned process on the compute DSP by ANDROID's own FastRPC
 * (the phone's /vendor/lib64/libcdsprpc.so), run as root from /data/local/tmp -- the same firmware, the same shell
 * (fastrpc_shell_unsigned_3) and the same skel as the kernel's run (bsd/dev/hakios.cdsp.c, cdsp=1), but Android's
 * side of the calls. Why: when the shell's loader refuses a skel, the kernel's remotectl open gets -1 and no words;
 * libcdsprpc logs the loader's dlerror (logcat), and a skel that opens here but not there points at the kernel.
 *
 * Nothing of Qualcomm's is built in: libcdsprpc.so is dlopen()ed on the phone and its five functions looked up by
 * name; their shapes are the public ones (quic/fastrpc inc/remote.h, BSD-3-Clause). Built by the NDK in CI
 * (.github/workflows/dsp-check.yml); run:
 *   adb push hkdsp_fastrpc_test libhakios_hvx_skel.so /data/local/tmp/hkdsp/
 *   su -c 'cd /data/local/tmp/hkdsp && ADSP_LIBRARY_PATH="/data/local/tmp/hkdsp;/vendor/dsp/cdsp;/vendor/lib/rfsa/adsp"
 *          DSP_LIBRARY_PATH="$ADSP_LIBRARY_PATH" ./hkdsp_fastrpc_test'
 *   logcat -d | grep -i -E 'fastrpc|adsprpc|cdsprpc|dlerror|hakios'
 * Exit: 0 every step passed, 2 the open failed, 3 a call failed or answered wrong, 4 no libcdsprpc.
 */
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "hkdsp_abi.h"

typedef uint64_t remote_handle64;
typedef struct {
	void   *pv;
	size_t  nLen;
} remote_buf;
typedef union {
	remote_buf      buf;
	uint32_t        h;
	remote_handle64 h64;
	struct {
		int32_t         fd;
		uint32_t        offset;
	} dma;
} remote_arg;

#define DSPRPC_CONTROL_UNSIGNED_MODULE  2
#define CDSP_DOMAIN_ID                  3
struct remote_rpc_control_unsigned_module {
	int domain;
	int enable;
};

static int (*session_control)(uint32_t, void *, uint32_t);
static int (*handle_open)(const char *, remote_handle64 *);
static int (*handle_invoke)(remote_handle64, uint32_t, remote_arg *);
static int (*handle_close)(remote_handle64);

static double
now_ms(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

static void *
find(void *lib, const char *name)
{
	void *f = dlsym(lib, name);

	printf("hkdsp-android: %s %s\n", name, f != NULL ? "found" : "NOT FOUND");
	return f;
}

int
main(int argc, char **argv)
{
	const char *uri = argc > 1 ? argv[1] : HKDSP_SKEL_URI;
	const char *paths[] = { "libcdsprpc.so", "/vendor/lib64/libcdsprpc.so" };
	void *lib = NULL;
	remote_handle64 h = 0;
	struct hkdsp_info info;
	remote_arg a[3];
	double t0;
	int r;

	setvbuf(stdout, NULL, _IONBF, 0);
	for (unsigned i = 0; i < 2 && lib == NULL; i++) {
		lib = dlopen(paths[i], RTLD_NOW);
		printf("hkdsp-android: dlopen %s: %s\n", paths[i], lib != NULL ? "ok" : dlerror());
	}
	if (lib == NULL) {
		return 4;
	}
	session_control = find(lib, "remote_session_control");
	handle_open = find(lib, "remote_handle64_open");
	handle_invoke = find(lib, "remote_handle64_invoke");
	handle_close = find(lib, "remote_handle64_close");
	if (handle_open == NULL || handle_invoke == NULL || handle_close == NULL) {
		return 4;
	}
	printf("hkdsp-android: ADSP_LIBRARY_PATH=%s\n", getenv("ADSP_LIBRARY_PATH") ? getenv("ADSP_LIBRARY_PATH") : "(unset)");

	if (session_control != NULL) {
		struct remote_rpc_control_unsigned_module u = { CDSP_DOMAIN_ID, 1 };

		r = session_control(DSPRPC_CONTROL_UNSIGNED_MODULE, &u, sizeof(u));
		printf("hkdsp-android: unsigned process on the cDSP asked for: %d (%#x)\n", r, (unsigned)r);
	}

	t0 = now_ms();
	r = handle_open(uri, &h);
	printf("hkdsp-android: open %s: %d (%#x) in %.1f ms, handle %#llx\n", uri, r, (unsigned)r, now_ms() - t0,
	    (unsigned long long)h);
	if (r != 0) {
		printf("hkdsp-android: OPEN FAILED -- the loader's words are in logcat (dlerror)\n");
		return 2;
	}

	memset(&info, 0, sizeof(info));
	a[0].buf.pv = &info;
	a[0].buf.nLen = sizeof(info);
	t0 = now_ms();
	r = handle_invoke(h, HKDSP_SC_INFO, a);
	printf("hkdsp-android: INFO: %d (%#x) in %.2f ms: magic %#x v%u arch %u, HVX %u bytes, lock %d mode %#x units %#x, "
	    "VTCM %u, calls %u, imports %#x\n", r, (unsigned)r, now_ms() - t0, info.magic, info.version, info.arch,
	    info.hvx_bytes, info.hvx_lock, info.hvx_mode, info.hvx_units, info.vtcm_bytes, info.calls, info.imports);
	int bad = r != 0 || info.magic != HKDSP_MAGIC;

	if (!bad) {
		enum { N = 4096 };
		static uint8_t x[N], y[N], z[N];
		unsigned wrong = 0;

		for (unsigned i = 0; i < N; i++) {
			x[i] = (uint8_t)(i * 7);
			y[i] = (uint8_t)(i * 13 + 5);
		}
		a[0].buf.pv = x;
		a[0].buf.nLen = N;
		a[1].buf.pv = y;
		a[1].buf.nLen = N;
		a[2].buf.pv = z;
		a[2].buf.nLen = N;
		t0 = now_ms();
		r = handle_invoke(h, HKDSP_SC_ADD_U8, a);
		for (unsigned i = 0; i < N; i++) {
			unsigned s = (unsigned)x[i] + y[i];

			wrong += z[i] != (s > 255 ? 255 : s);
		}
		printf("hkdsp-android: ADD_U8 of %u bytes: %d in %.2f ms, %u bytes wrong\n", N, r, now_ms() - t0, wrong);
		bad = r != 0 || wrong != 0;
	}
	r = handle_close(h);
	printf("hkdsp-android: close: %d\n", r);
	printf("hkdsp-android: %s\n", bad ? "A CALL FAILED" : "ALL PASSED");
	return bad ? 3 : 0;
}
