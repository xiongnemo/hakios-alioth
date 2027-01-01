/* Host-only IMX582 AE regressions. Link to the K40 userland ISP itself. */
#include "camera_isp.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

static unsigned checks;
#define CHECK(ok) do { if (!(ok)) { fprintf(stderr, "FAIL %d: %s\n", __LINE__, #ok); exit(1); } ++checks; } while (0)

static const struct hakios_camera_frame wide = {
	.sensor = 1, .reserved = { 2 }, .width = 4000, .height = 3000,
	.exposure_lines = 6068, .gain = 4096, .gain_unity = 256, .gain_max = 4096,
	.frame_lines = 6108, .frame_lines_min = 3054, .frame_lines_max = 0xfff0, .margin = 40, .line_ns = 10907
};

static void
options(void)
{
	CHECK(isp_ae30_requested("cam=5 cam_ae30=3"));
	CHECK(isp_ae30_requested("cam_fake=0 cam_ae30=3  cam_pattern=0 cam=5 cam_stats=8"));
	const char *off[] = {
		"", "cam=5", "cam=5 cam_ae30=0", "cam=5 cam_ae30=1", "cam=5 cam_ae30=2",
		"cam=5 cam_ae30=4", "cam=5 cam_ae30=03", "cam=5 cam_ae30=3x", "cam=5 xcam_ae30=3",
		"cam=5 cam_ae30=3 cam_ae30=0", "cam=5 cam_ae30 cam_ae30=3", "cam=5 cam_ae30=3 cam_ae30=3",
		"cam=5 cam_fake=1 cam_ae30=3", "cam=5 cam_pattern=2 cam_ae30=3", "cam=4 cam_ae30=3",
		"cam=5 cam=4 cam_ae30=3", "cam_ae30=3", "cam=5 cam_ae30=3 cam_fake=0x1"
	};
	for (size_t i = 0; i < sizeof(off) / sizeof(off[0]); ++i) CHECK(!isp_ae30_requested(off[i]));
}

static void
settled(void)
{
	struct isp isp;
	struct hakios_camera_command cmd;
	struct isp_stats stats = { .mean = {0, 92, 0} };
	isp_init(&isp);
	isp.digital = 1.56f;
	CHECK(!isp_ae(&isp, &wide, &stats, &cmd)); /* legacy policy */
	isp_ae_feedback(&isp, &wide, 24);
	CHECK(!isp.ae30 && !isp_ae(&isp, &wide, &stats, &cmd));
	struct hakios_camera_frame f = wide;
#define EXCLUDE(field, value) do { \
	f = wide; f.field = value; isp_ae_feedback(&isp, &f, 30); \
	CHECK(!isp.ae30 && !isp_ae(&isp, &f, &stats, &cmd)); \
} while (0)
	EXCLUDE(sensor, 2);
	EXCLUDE(reserved[0], 4); /* an ultra-wide passed off as back */
	EXCLUDE(reserved[0], 0);
	EXCLUDE(frame_lines_min, 3053);
	EXCLUDE(frame_lines_max, 6107);
	EXCLUDE(frame_lines, 6109);
	EXCLUDE(frame_lines, 3053);
	EXCLUDE(gain_unity, 32);
	EXCLUDE(gain_max, 4080);
	EXCLUDE(margin, 39);
	EXCLUDE(line_ns, 0);
	EXCLUDE(height, 2256);
#undef EXCLUDE
	isp_ae_feedback(&isp, &wide, 30);
	CHECK(isp.ae30 && isp_ae(&isp, &wide, &stats, &cmd));
	CHECK(cmd.c == 5502 && cmd.a == 5462 && cmd.b == 4096);
	CHECK(isp.digital == 1.56f && isp.pending_digital > 1.7f);
	isp_ae_refused(&isp);
	CHECK(!isp.asked && !isp.pending_digital && isp.digital == 1.56f);
	CHECK(isp_ae(&isp, &wide, &stats, &cmd));
	f = wide;
	f.exposure_lines = cmd.a;
	isp_ae_feedback(&isp, &f, 30);
	CHECK(isp.asked && isp.digital == 1.56f); /* period still old */
	f.frame_lines = cmd.c;
	f.gain--;
	isp_ae_feedback(&isp, &f, 30);
	CHECK(isp.asked && isp.digital == 1.56f);
	f.gain++;
	isp_ae_feedback(&isp, &f, 24); /* rate cap changed during the write */
	CHECK(!isp.ae30 && !isp.asked && isp.digital > 1.7f && !isp.pending_digital);

	/* With the option off, an extreme low-light request still takes the
	 * longest exposure and applies up to 4x in software immediately. */
	isp_init(&isp);
	stats.mean[1] = 1;
	isp.digital = 2;
	CHECK(isp_ae(&isp, &wide, &stats, &cmd));
	CHECK(cmd.a == 6068 && cmd.b == 4096 && cmd.c == 6108 && isp.digital == 4 && !isp.pending_digital);
}

static double
exposure_ms(const struct hakios_camera_frame *f)
{
	return f->exposure_lines * (double)f->line_ns * f->gain / f->gain_unity / 1e6;
}

/* A fixed scene needs 'ms' of integrated exposure at unity gain. Supply
 * sensor statistics before software gain. Replay a lagging frame per write. */
static unsigned
scene(struct isp *isp, struct hakios_camera_frame *f, double ms)
{
	unsigned changes = 0;
	for (unsigned i = 0; i < 24; ++i) {
		struct hakios_camera_command c;
		struct isp_stats stats = { .mean = {0, 0.15 * 959 * exposure_ms(f) / ms, 0} };
		isp_ae_feedback(isp, f, 30);
		bool write = isp_ae(isp, f, &stats, &c);
		CHECK(isp->ae30 && isp->digital >= 1 && isp->digital <= (f->frame_lines == 6108 ? 4 : 3.2f));
		if (!write) continue;
		++changes;
		CHECK(c.command == HAKIOS_CAMERA_EXPOSURE && c.c >= 3054 && c.c <= 6108 &&
		    c.a >= 4 && c.a + 40 <= c.c && c.b >= 256 && c.b <= 4096);
		CHECK(10 * abs((int)c.c - (int)f->frame_lines) <= (int)f->frame_lines - 40);
		CHECK(isp->pending_digital >= 1 && isp->pending_digital <= (c.c == 6108 ? 4 : 3.2f) &&
		    (isp->pending_digital == 1 || c.b == 4096));
		float applied = isp->digital;
		isp_ae_feedback(isp, f, 30);
		CHECK(isp->pending_digital && isp->digital == applied && !isp_ae(isp, f, &stats, &c));
		f->gain = c.b;
		f->exposure_lines = c.a;
		f->frame_lines = c.c;
		isp_ae_feedback(isp, f, 30);
		CHECK(!isp->asked && !isp->pending_digital);
	}
	return changes;
}

/* Compare the logged long-frame gains at a synthetic steady target.
 * Preserve the legacy high gain only at the 15 Hz limit. A 3.2x cap
 * there would cut a 4x scene's exposure to 80% without gaining any speed. */
static void
long_frame(float original, double min_fps, double max_fps)
{
	struct isp isp;
	struct hakios_camera_frame f = wide;
	isp_init(&isp);
	isp.digital = original;
	double target = exposure_ms(&f) * original;
	unsigned changes = scene(&isp, &f, target);
	double rate = 1e9 / (f.frame_lines * f.line_ns);
	double retained = exposure_ms(&f) * isp.digital / target;
	CHECK(rate >= min_fps && rate <= max_fps);
	CHECK(f.gain == 4096 && fabs(retained - 1) < .001);
	CHECK(!scene(&isp, &f, target));
	if (original > 3.2f) {
		CHECK(!changes && f.frame_lines == 6108 && isp.digital == original);
	} else {
		CHECK(changes && f.frame_lines < 6108 && isp.digital <= 3.2f);
	}
	printf("66.2 ms at 16x, %.2fx digital: %.2f fps, %u lines, %.3fx digital, %.1f%% exposure, %u writes\n",
	    original, rate, f.frame_lines, isp.digital, retained * 100, changes);
}

static void
transitions(void)
{
	struct isp isp;
	struct hakios_camera_frame f = wide;
	isp_init(&isp);
	isp.digital = 1652 / exposure_ms(&f);
	unsigned changes = scene(&isp, &f, 1652);
	CHECK(changes >= 7 && changes <= 9 && 1e9 / (f.frame_lines * f.line_ns) >= 29);
	CHECK(f.gain == 4096 && isp.digital > 3.1 && !scene(&isp, &f, 1652));
	/* Only software gain changes below the fast-frame budget. */
	CHECK(!scene(&isp, &f, 1200) && isp.digital > 2 && isp.digital < 2.5);
	CHECK(scene(&isp, &f, 2450) && f.frame_lines > 4000 && f.frame_lines < 4580);
	CHECK(!scene(&isp, &f, 2400) && !scene(&isp, &f, 2500));
	CHECK(scene(&isp, &f, 3304) && f.frame_lines >= 5550 && f.frame_lines <= 6108);
	scene(&isp, &f, 12000);
	CHECK(f.frame_lines == 6108 && isp.digital == 4 && !scene(&isp, &f, 12000));
	scene(&isp, &f, 220);
	CHECK(f.frame_lines == 3054 && f.exposure_lines == 3014 && isp.digital == 1 && f.gain < 4096);
	scene(&isp, &f, 7);
	CHECK(f.frame_lines == 3054 && f.exposure_lines < 800 && f.gain == 256 && isp.digital == 1);

	/* A 1% reduction inside the period dead zone should cause no write. */
	f = wide;
	isp.digital = 3.2f * .99f;
	CHECK(!scene(&isp, &f, exposure_ms(&f) * isp.digital));
}

int
main(void)
{
	options();
	settled();
	transitions();
	long_frame(1.56f, 29.9, 30.1);
	long_frame(2.64f, 18, 18.4);
	long_frame(3.50f, 14.9, 15.1);
	long_frame(4.00f, 14.9, 15.1);
	unsigned scenes = 0;
	for (unsigned ms = 1652; ms <= 3360; ms += 23) {
		for (unsigned end = 0; end < 2; ++end) {
			struct isp isp;
			struct hakios_camera_frame f = wide;
			isp_init(&isp);
			f.frame_lines = end ? 6108 : 3054;
			f.exposure_lines = f.frame_lines - 40;
			isp.digital = fmin(3.2, ms / exposure_ms(&f));
			CHECK(scene(&isp, &f, ms) <= 9 && !scene(&isp, &f, ms));
			CHECK(f.gain == 4096 && fabs(exposure_ms(&f) * isp.digital / ms - 1) < .061);
			CHECK(f.frame_lines == f.exposure_lines + 40 && f.frame_lines >= 3054 && f.frame_lines <= 6108);
			++scenes;
		}
	}
	printf("PASS: %u AE checks, including %u fixed-scene runs from both ends\n", checks, scenes);
	return 0;
}
