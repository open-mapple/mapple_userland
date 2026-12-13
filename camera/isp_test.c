/*
 * camera_isp.c on the Mac: the integer drawing against the float one on a made-up RAW10 frame (the JN1's 1200x1080,
 * GRBG, black 64), the second scaler's picture scaled from the first, the luma sharpening and AE's target; the two
 * drawings timed on one thread.
 *   cc -O2 -Wall camera/isp_test.c camera/camera_isp.c -o isp_test && ./isp_test
 */
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "camera_isp.h"

#define W       1200
#define H       1080
#define STRIDE  1500

static uint8_t raw[STRIDE * H];
static struct redwood_camera_frame f;

static void
make_frame(void)
{
	uint32_t seed = 12345;

	for (int y = 0; y < H; y++) {
		for (int x = 0; x < W; x += 4) {
			uint8_t *g = raw + (size_t)y * STRIDE + x / 4 * 5;

			g[4] = 0;
			for (int i = 0; i < 4; i++) {
				int xx = x + i, site = (y & 1) * 2 + (xx & 1);     /* GRBG: 1 R, 2 B */
				double base = 0.5 + 0.45 * sin(xx * 0.013) * cos(y * 0.011) + 0.04 * sin(xx * 0.9 + y * 0.7);
				double gain = site == 1 ? 0.7 : site == 2 ? 0.5 : 1.0;

				seed = seed * 1103515245u + 12345u;
				int v = 64 + (int)(base * gain * 1100) + (int)(seed >> 28) - 8;    /* some of it clipped */

				v = v < 0 ? 0 : v > 1023 ? 1023 : v;
				g[i] = (uint8_t)(v >> 2);
				g[4] |= (uint8_t)((v & 3) << (2 * i));
			}
		}
	}
	memcpy(f.magic, "RWFRAME1", 8);
	f.width = W;
	f.height = H;
	f.stride = STRIDE;
	f.format = 1;
	f.bayer = 1;
	f.black = 64;
	f.sequence = 1;
	f.sensor = 1;
	f.exposure_lines = 2000;
	f.line_ns = 7093;
	f.gain = 0x40;
	f.gain_unity = 0x20;
	f.gain_max = 0x800;
	f.frame_lines = f.frame_lines_min = 4699;
	f.frame_lines_max = 0xffff;
	f.margin = 8;
}

static void
setup(struct isp *isp, bool fixed)
{
	static const float ccm[9] = { 1.6f, -0.4f, -0.2f, -0.3f, 1.5f, -0.2f, -0.1f, -0.5f, 1.6f };

	isp_init(isp);
	isp_set_tone(isp, 0.35f);
	isp->wb[0] = 1.4f;
	isp->wb[2] = 1.9f;
	isp->digital = 1.2f;
	isp_set_ccm(isp, ccm);
	isp->lsc.on = true;
	for (int c = 0; c < 3; c++) {
		for (int y = 0; y < LSC_H; y++) {
			for (int x = 0; x < LSC_W; x++) {
				double dx = x - (LSC_W - 1) / 2.0, dy = y - (LSC_H - 1) / 2.0;

				isp->lsc.gain[c][y][x] = (float)(1 + 0.004 * (dx * dx + dy * dy));
			}
		}
	}
	isp->fixed = fixed;
}

static double
ms(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

/* the frame drawn width x height; the time it took */
static double
draw(const struct isp *isp, uint32_t width, uint32_t height, uint8_t **y, uint8_t **uv)
{
	*y = malloc((size_t)width * height);
	*uv = malloc((size_t)width * ((height + 1) / 2) + 2);
	double t = ms();

	isp_render_nv12(isp, &f, raw, *y, width, *uv, width, width, height, 0, height, false);
	return ms() - t;
}

static void
compare(const char *what, uint32_t width, uint32_t height, double par, float zoom, bool turned, bool mirror)
{
	struct isp a, b;
	uint8_t *ya, *uva, *yb, *uvb;
	size_t n = (size_t)width * height, big = 0;
	uint64_t sum = 0;
	int worst = 0;

	setup(&a, false);
	setup(&b, true);
	a.par = b.par = par;
	a.zoom = b.zoom = zoom;
	a.turned = b.turned = turned;
	a.mirror = b.mirror = mirror;
	double ta = draw(&a, width, height, &ya, &uva), tb = draw(&b, width, height, &yb, &uvb);

	for (size_t i = 0; i < n; i++) {
		int d = abs(ya[i] - yb[i]);

		sum += d;
		big += d > 2;
		worst = d > worst ? d : worst;
	}
	for (size_t i = 0; i < (size_t)width * (height / 2); i++) {
		int d = abs(uva[i] - uvb[i]);

		big += d > 2;
		worst = d > worst ? d : worst;
	}
	printf("%s %ux%u: float %.1f ms, integer %.1f ms (%.1fx); luma off by %.3f on average, %zu samples more than 2, at most %d\n",
	    what, width, height, ta, tb, ta / tb, (double)sum / n, big, worst);
	assert((double)sum / n < 0.5 && big * 1000 < n && worst <= 12);
	free(ya);
	free(uva);
	free(yb);
	free(uvb);
}

static void
scale_check(void)
{
	struct isp isp;
	uint8_t *py, *puv, *dy, *duv;
	uint32_t pw = 3264, ph = 2448, w = 1500, h = 1124;
	uint8_t *sy = malloc((size_t)w * h), *suv = malloc((size_t)w * (h / 2));
	uint64_t sum = 0;

	setup(&isp, true);
	draw(&isp, pw, ph, &py, &puv);
	draw(&isp, w, h, &dy, &duv);
	double t = ms();

	isp_scale_nv12(py, pw, puv, pw, pw, ph, sy, w, suv, w, w, h, 0, h);
	t = ms() - t;
	for (size_t i = 0; i < (size_t)w * h; i++) {
		sum += abs(sy[i] - dy[i]);
	}
	printf("scaled %ux%u from %ux%u in %.1f ms: luma off the drawn picture by %.3f on average\n", w, h, pw, ph, t,
	    (double)sum / ((size_t)w * h));
	/* (softer than the drawn picture, scaled twice, and its field 0.1% taller: a pixel's shift would be far more) */
	assert((double)sum / ((size_t)w * h) < 2.5);

	/* a flat picture stays flat, chroma too */
	memset(py, 77, (size_t)pw * ph);
	memset(puv, 140, (size_t)pw * (ph / 2));
	isp_scale_nv12(py, pw, puv, pw, pw, ph, sy, w, suv, w, w, h, 0, h);
	for (size_t i = 0; i < (size_t)w * h; i++) {
		assert(sy[i] == 77);
	}
	for (size_t i = 0; i < (size_t)w * (h / 2); i++) {
		assert(suv[i] == 140);
	}
	/* in pieces as the device does it: the same as all at once */
	uint8_t *ay = malloc((size_t)w * h), *auv = malloc((size_t)w * (h / 2));

	isp_scale_nv12(dy, w, duv, w, w, h, ay, w / 2, auv, w / 2, w / 2, h / 2, 0, h / 2);
	for (uint32_t first = 0; first < h / 2; first += 50) {
		isp_scale_nv12(dy, w, duv, w, w, h, sy, w / 2, suv, w / 2, w / 2, h / 2, first, first + 50);
	}
	assert(memcmp(ay, sy, (size_t)(w / 2) * (h / 2)) == 0 && memcmp(auv, suv, (size_t)(w / 2) * (h / 4)) == 0);
	free(py);
	free(puv);
	free(dy);
	free(duv);
	free(sy);
	free(suv);
	free(ay);
	free(auv);
}

static void
sharpen_check(void)
{
	enum { SW = 64, SH = 32 };
	uint8_t src[SW * SH], out[SW * SH];

	memset(src, 90, sizeof(src));
	isp_sharpen_y(src, SW, out, SW, SW, SH, 0, SH, 6);
	assert(memcmp(src, out, sizeof(src)) == 0);             /* flat: nothing */
	for (int y = 0; y < SH; y++) {
		for (int x = 0; x < SW; x++) {
			src[y * SW + x] = x < SW / 2 ? 60 : 200;
		}
	}
	isp_sharpen_y(src, SW, out, SW, SW, SH, 0, SH, 0);
	assert(memcmp(src, out, sizeof(src)) == 0);             /* amount 0: nothing */
	isp_sharpen_y(src, SW, out, SW, SW, SH, 0, SH, 6);
	for (int y = 0; y < SH; y++) {
		const uint8_t *o = out + y * SW;

		assert(o[SW / 2 - 1] < 60 && o[SW / 2] > 200);          /* the edge steeper */
		assert(o[0] == 60 && o[SW - 1] == 200 && o[SW / 2 - 3] == 60 && o[SW / 2 + 2] == 200);
	}
	memset(src, 255, sizeof(src));
	src[5 * SW + 5] = 0;
	isp_sharpen_y(src, SW, out, SW, SW, SH, 0, SH, 16);
	assert(out[5 * SW + 5] == 0 && out[5 * SW + 6] == 255);   /* held within 0 and 255 */
	printf("sharpen: ok\n");
}

static void
ae_check(void)
{
	struct isp isp;
	struct isp_stats st;
	struct redwood_camera_command c;

	memset(&st, 0, sizeof(st));
	st.mean[0] = st.mean[1] = st.mean[2] = 0.15 * 959;
	st.bright = 0.3 * 959;
	isp_init(&isp);
	memset(&c, 0, sizeof(c));
	assert(!isp_ae(&isp, &f, &st, &c));                     /* at the usual target already */
	isp_init(&isp);
	isp.ae_target = 0.2f;
	memset(&c, 0, sizeof(c));
	assert(isp_ae(&isp, &f, &st, &c));
	assert((uint64_t)c.a * c.b > (uint64_t)f.exposure_lines * f.gain);    /* more light asked for */
	printf("AE target: ok (0.20 asks %u lines, gain %#x)\n", c.a, c.b);
}

/* the kernel's exposure clamp (mtk_cam_jn1.h), with or without its whole groups of 4 lines */
static void
kernel_sets(struct redwood_camera_frame *k, const struct redwood_camera_command *c, bool groups_of_4)
{
	uint32_t want = c->c ? c->c : c->a > 0xffff - 8 ? 0xffff : c->a + 8;
	uint32_t fl = want < 0x125b ? 0x125b : want > 0xffff ? 0xffff : want;
	uint32_t l = c->a < 4 ? 4 : c->a > fl - 8 ? fl - 8 : c->a;

	k->exposure_lines = groups_of_4 ? l & ~3u : l;
	k->gain = c->b < 0x20 ? 0x20 : c->b > 0x800 ? 0x800 : c->b;
	k->frame_lines = fl;
}

static void
ae_ack_check(void)
{
	struct redwood_camera_frame k0 = { .line_ns = 7093, .exposure_lines = 1000, .gain = 32, .gain_unity = 32,
	    .gain_max = 2048, .frame_lines = 4699, .frame_lines_min = 4699, .frame_lines_max = 65535, .margin = 8 }, k;
	struct isp_stats dark = { .mean = { 5, 5, 5 }, .bright = 10 };
	struct redwood_camera_command c, first;
	struct isp isp;
	int n;

	/* without the switch, as on the phone: 1410 asked, 1408 set, and AE waits for 1410 that never comes */
	k = k0;
	isp_init(&isp);
	isp.max_frame_lines = 4699;
	assert(isp_ae(&isp, &k, &dark, &c) && c.a == 1410 && c.b == 34);
	kernel_sets(&k, &c, true);
	assert(k.exposure_lines == 1408);
	for (n = 0; n < 100; n++) {
		assert(!isp_ae(&isp, &k, &dark, &c));
	}
	printf("AE ack off: asked 1410/34, set 1408/34, 100 turns refused\n");

	/* with it, against both kernels: what is asked is what is set, and the next turn goes on */
	for (int r = 0; r < 2; r++) {
		k = k0;
		isp_init(&isp);
		isp.max_frame_lines = 4699;
		isp.ae_ack = true;
		assert(isp_ae(&isp, &k, &dark, &c) && c.a == 1408 && c.b == 34);
		isp_ae_sent(&isp, true);
		kernel_sets(&k, &c, r == 0);
		assert(k.exposure_lines == c.a && k.gain == c.b);
		for (n = 0; n < 20 && isp_ae(&isp, &k, &dark, &c); n++) {
			assert(c.a % 4 == 0 && c.b >= 0x20 && c.b <= 0x800 && (c.c == 0 || c.a <= c.c - 8));
			isp_ae_sent(&isp, true);
			kernel_sets(&k, &c, r == 0);
			assert(k.exposure_lines == c.a && k.gain == c.b);
		}
		assert(n > 1 && !isp.ae_held);
		printf("AE ack on, kernel %s: 1408/34 first, %d asks in a row each set as asked (last %u/%#x)\n",
		    r == 0 ? "in groups of 4" : "by the line", n + 1, k.exposure_lines, k.gain);
	}

	/* a write that failed is not waited for: the same ask again at the next turn */
	k = k0;
	isp_init(&isp);
	isp.max_frame_lines = 4699;
	isp.ae_ack = true;
	assert(isp_ae(&isp, &k, &dark, &first));
	isp_ae_sent(&isp, false);
	assert(isp_ae(&isp, &k, &dark, &c) && c.a == first.a && c.b == first.b);
	printf("AE ack on, write failed: asked again at once, %u/%#x\n", c.a, c.b);

	/* never in the frames: given up after ISP_AE_WAITS turns, asked again from the frames' exposure, never more */
	isp_ae_sent(&isp, true);
	int asks = 1, turns = 0;
	while (!isp.ae_held && turns < 1000) {
		turns++;
		if (isp_ae(&isp, &k, &dark, &c)) {
			assert(c.a == first.a && c.b == first.b);       /* the gain never climbs on a missing answer */
			isp_ae_sent(&isp, true);
			asks++;
		}
	}
	assert(isp.ae_held && asks == 3 && !isp_ae(&isp, &k, &dark, &c));
	printf("AE ack on, no answer: %d asks of %u/%#x over %d turns, then AE stopped\n", asks, first.a, first.b, turns);
}

int
main(void)
{
	make_frame();
	compare("16:9 video, cells 1.6 wide", 1920, 1080, 1.6, 1, false, false);
	compare("photo", 3264, 2448, 1, 1, false, false);
	compare("preview", 1500, 1124, 1, 1, true, false);
	compare("zoomed 2x, mirrored", 2112, 1584, 1, 2, false, true);
	scale_check();
	sharpen_check();
	ae_check();
	ae_ack_check();
	printf("isp: ok\n");
	return 0;
}
