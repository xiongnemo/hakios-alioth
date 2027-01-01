/* SPDX-License-Identifier: MIT
 * The H.264 encoder behind userland/src/avc_encoder.c on the PC: avc_core.h with openh264 itself. Writes what it coded as a plain
 * stream (argv[1]), for a decoder that is not ours to look at (test-avc.py). */
#include <math.h>
#include <stdio.h>
#include "../overlays/userland/src/avc_core.h"

static unsigned checks;
#define CHECK(x) do { ++checks; if (!(x)) { fprintf(stderr, "test-avc.c:%d: %s\n", __LINE__, #x); exit(1); } } while (0)

/* A picture one can tell apart after coding: bars of eight colours, a bright square that moves eight pixels a picture, padding of another value. */
static void
paint(uint8_t *y, size_t ys, uint8_t *c, size_t cs, int w, int h, int n)
{
	memset(y, 0xee, ys * (size_t)h);
	memset(c, 0x11, cs * (size_t)h / 2);
	for (int i = 0; i < h; i++) for (int j = 0; j < w; j++) {
		const int bar = j * 8 / w, sx = 8 * n % (w - 32), sy = h / 2;

		y[(size_t)i * ys + (size_t)j] = (uint8_t)(j >= sx && j < sx + 32 && i >= sy && i < sy + 32 ? 235 : 40 + 20 * bar);
	}
	for (int i = 0; i < h / 2; i++) for (int j = 0; j < w / 2; j++) {
		const int bar = j * 16 / w;

		c[(size_t)i * cs + 2 * (size_t)j] = (uint8_t)(60 + 18 * bar);
		c[(size_t)i * cs + 2 * (size_t)j + 1] = (uint8_t)(200 - 18 * bar);
	}
}

static void
run(FILE *f, int w, int h, int threads, bool baseline, int pictures)
{
	const size_t ys = (size_t)w + 64, cs = (size_t)w + 32;
	uint8_t *y = malloc(ys * (size_t)h), *c = malloc(cs * (size_t)h / 2), record[512], before[sizeof(record)];
	struct avc_settings as = { .width = w, .height = h, .fps = 30, .bitrate = 4000000, .key_frames = 0, .key_seconds = 1, .baseline = baseline, .threads = threads };
	struct avc_coded out;
	struct avc a;
	unsigned keys = 0;
	size_t total = 0;

	CHECK(avc_open(&a, &as) == 0);
	CHECK(avc_record(&a, record, sizeof(record)) == 0);
	for (int n = 0; n < pictures; n++) {
		const struct avc_picture p = { y, c, ys, cs };
		size_t at = 0;
		unsigned slices = 0;

		paint(y, ys, c, cs, w, h, n);
		CHECK(avc_encode(&a, &p, n / 30.0, n == 40, &out) == 0 && !out.dropped && out.bytes > 8);
		/* the lengths lead from NAL to NAL and end at the end; no start code and no parameter set is left in it */
		while (at < out.bytes) {
			const size_t bytes = (size_t)out.data[at] << 24 | (size_t)out.data[at + 1] << 16 | (size_t)out.data[at + 2] << 8 | out.data[at + 3];
			const unsigned kind = out.data[at + 4] & 31;

			CHECK(at + 4 + bytes <= out.bytes && bytes > 1 && (kind == 1 || kind == 5) && (kind == 5) == out.key);
			if (f != NULL) {
				if (out.key && slices == 0) {
					fwrite("\0\0\0\1", 4, 1, f), fwrite(a.sps, a.sps_bytes, 1, f);
					fwrite("\0\0\0\1", 4, 1, f), fwrite(a.pps, a.pps_bytes, 1, f);
				}
				fwrite("\0\0\0\1", 4, 1, f), fwrite(out.data + at + 4, bytes, 1, f);
			}
			at += 4 + bytes;
			slices++;
		}
		CHECK(at == out.bytes && slices == (unsigned)threads);
		keys += out.key;
		CHECK((n == 0 || n == 40 || n == 30 || n == 70) == out.key || n > 70);
		total += out.bytes;
		if (n == 0) {
			const size_t k = avc_record(&a, record, sizeof(record));

			CHECK(k > 10 && record[0] == 1 && record[1] == (baseline ? 66 : 100) && record[4] == 0xff && record[5] == 0xe1);
			CHECK((size_t)(record[6] << 8 | record[7]) == a.sps_bytes && !memcmp(record + 8, a.sps, a.sps_bytes));
			CHECK(!memcmp(record + 8 + a.sps_bytes + 3, a.pps, a.pps_bytes) && k == 11 + a.sps_bytes + a.pps_bytes + (baseline ? 0u : 4u));
			CHECK(avc_record(&a, record, k - 1) == 0 && avc_record(&a, record, k) == k);
			memcpy(before, record, sizeof(before));
		}
	}
	/* one pair of parameter sets for the whole file */
	CHECK(avc_record(&a, record, sizeof(record)) != 0 && !memcmp(before, record, 11 + a.sps_bytes + a.pps_bytes));
	CHECK(keys >= 2 && a.split_bytes == (uint64_t)w * (uint64_t)h / 2 * (uint64_t)pictures);
	CHECK(total * 8.0 / (pictures / 30.0) < 2.5 * 4000000);
	CHECK(avc_set_bitrate(&a, 1000000) == 0 && a.as.bitrate == 1000000);
	avc_close(&a);
	free(y);
	free(c);
}

int
main(int n, char **v)
{
	static const int odd[][2] = { { 0, 0 }, { 721, 1558 }, { 720, 1559 }, { 8, 720 }, { 8192, 720 }, { -720, 720 } };
	struct avc a;
	uint8_t pairs[2 * 37 * 3], cb[37 * 3], cr[37 * 3];
	FILE *f = n > 1 ? fopen(v[1], "wb") : NULL;

	for (size_t i = 0; i < sizeof(pairs); i++) pairs[i] = (uint8_t)(i * 7);
	avc_split(pairs, 74, cb, cr, 37, 3);
	for (size_t i = 0; i < 37 * 3; i++) CHECK(cb[i] == pairs[2 * i] && cr[i] == pairs[2 * i + 1]);
	for (size_t i = 0; i < sizeof(odd) / sizeof(odd[0]); i++) {
		struct avc_settings as = { .width = odd[i][0], .height = odd[i][1], .threads = 1 };

		CHECK(avc_open(&a, &as) == -1 && a.encoder == NULL && a.chroma == NULL);
	}
	CHECK(avc_default_bitrate(1280, 720, 30) == 2764800 && avc_default_bitrate(64, 64, 0) == 500000);
	run(f, 720, 1558, 4, false, 90);        /* the recording's size */
	if (f != NULL) fclose(f);
	run(NULL, 720, 1558, 1, true, 72);
	run(NULL, 1920, 1080, 4, false, 72);
	printf("test-avc: %u checks passed\n", checks);
	return 0;
}