/*
 * The cameras' frames made into pictures by the processor (see camera_isp.h): one pixel per 2x2
 * cell, the nearest cell for each pixel of the picture (previews), or every pixel by bilinear
 * demosaic (stills); per pixel, in this order: the black level off, lens shading (a grid of gains per
 * colour, when there is one), the white balance's and AE's gains, the colour matrix (identity until
 * one is set), sRGB's curve. Grey-world white balance; no noise reduction yet. The colour matrix and
 * the lens shading can come from the camera's own tuning (isp_load_tuning(), isp_tune()).
 */
#include <fcntl.h>
#include <math.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include "camera_isp.h"

#define WHITE           959             /* 1023 less the black level of 64 */
#define LUT_WHITE       3836            /* WHITE in the gamma table's steps */
#define ISP_AE_LINE_STEP 4              /* (ae_ack) the kernel's exposure is in whole groups of this many lines */
#define ISP_AE_WAITS    8               /* (ae_ack) AE's turns an ask may take to show in the frames */
#define ISP_AE_MISSES   3               /* (ae_ack) asks in a row never seen before AE stops */

void
isp_init(struct isp *isp)
{
	memset(isp, 0, sizeof(*isp));
	isp->wb[0] = isp->wb[1] = isp->wb[2] = 1;
	isp->digital = 1;
	isp->digital_next = 1;
	isp->zoom = 1;
	isp->par = 1;
	for (int i = 0; i < 4; i++) isp->black.site[i] = isp->black.low[i] = 64;
	for (int i = 0; i < 3; i++) {
		isp->ccm[i][i] = 1;
	}
	isp_set_tone(isp, 0);
}

/*
 * The tone curve: sRGB's, then an S of `contrast' (0 none, 1 smoothstep) -- the iPhone's and Samsung's pictures have
 * more contrast than the plain sRGB curve, which looked flat and washed out (user, 2026-11-12: "gamma messed up").
 */
void
isp_set_tone(struct isp *isp, float contrast)
{
	for (int i = 0; i < 4096; i++) {
		double v = i >= LUT_WHITE ? 1 : (double)i / LUT_WHITE;

		v = v <= 0.0031308 ? 12.92 * v : 1.055 * pow(v, 1 / 2.4) - 0.055;
		v = v + contrast * (v * v * (3 - 2 * v) - v);
		v = v < 0 ? 0 : v > 1 ? 1 : v;
		isp->gamma[i] = (uint8_t)(v * 255 + 0.5);
	}
}

/* where red and blue are in a cell (0 top left, 1 top right, 2 bottom left, 3 bottom right) */
static void
cell_places(uint32_t bayer, int *r, int *b)
{
	static const int red[4] = { 0, 1, 2, 3 }, blue[4] = { 3, 2, 1, 0 };

	*r = red[bayer & 3];
	*b = blue[bayer & 3];
}

/* Private module dark calibration. Reject partial, nonfinite or mismatched profiles. */
bool
isp_load_black_calibration(struct isp_black_calibration *cal, const char *path)
{
    FILE *fp = fopen(path, "rb");
    char magic[8];
    memset(cal, 0, sizeof(*cal));
    if (!fp) return false;
    bool ok = fread(magic, 1, 8, fp) == 8 && memcmp(magic, "RWBLK001", 8) == 0 &&
        fread(&cal->width, sizeof(uint32_t), 10, fp) == 10 &&
        cal->width == 2016 && cal->height == 1512 && cal->bayer <= 3 &&
        cal->line_ns == 1468 && cal->frame_lines == 22564 &&
        cal->exposure_lines >= 16 && cal->exposure_lines <= 22524 &&
        cal->profiles >= 2 && cal->profiles <= BLACK_PROFILES &&
        cal->grid_w == BLACK_GRID_W && cal->grid_h == BLACK_GRID_H && cal->gain_unity == 32;
    for (unsigned i = 0; ok && i < cal->profiles; i++) {
        ok = fread(&cal->profile[i].gain, 4, 1, fp) == 1 &&
            fread(cal->profile[i].grid, sizeof(cal->profile[i].grid), 1, fp) == 1 &&
            cal->profile[i].gain >= 32 && cal->profile[i].gain <= 512 &&
            (i == 0 || cal->profile[i].gain > cal->profile[i-1].gain);
        for (unsigned k = 0; ok && k < 4; k++)
            for (unsigned y = 0; ok && y < BLACK_GRID_H; y++)
                for (unsigned x = 0; ok && x < BLACK_GRID_W; x++) {
                    float v = cal->profile[i].grid[k][y][x];
                    ok = isfinite(v) && v >= 0 && v <= 256;
                }
    }
    if (ok) ok = fgetc(fp) == EOF && !ferror(fp);
    fclose(fp);
    if (!ok) memset(cal, 0, sizeof(*cal));
    return ok;
}

bool
isp_apply_black_calibration(struct isp *isp, const struct isp_black_calibration *cal,
    const struct redwood_camera_frame *f)
{
    isp->black.spatial = false;
    if (!cal || cal->profiles < 2 || cal->profiles > BLACK_PROFILES || f->sensor != 1 || f->format != 1 ||
        f->width != cal->width || f->height != cal->height || f->bayer != cal->bayer ||
        f->line_ns != cal->line_ns || f->frame_lines != cal->frame_lines ||
        f->exposure_lines != cal->exposure_lines || f->gain_unity != cal->gain_unity ||
        f->gain < cal->profile[0].gain || f->gain > cal->profile[cal->profiles-1].gain) return false;
    unsigned a = 0;
    while (a + 2 < cal->profiles && f->gain > cal->profile[a+1].gain) a++;
    unsigned b = a + 1;
    float t = (float)(f->gain - cal->profile[a].gain) / (cal->profile[b].gain - cal->profile[a].gain);
    for (unsigned k = 0; k < 4; k++)
        for (unsigned y = 0; y < BLACK_GRID_H; y++)
            for (unsigned x = 0; x < BLACK_GRID_W; x++) {
                float lo = cal->profile[a].grid[k][y][x], hi = cal->profile[b].grid[k][y][x];
                isp->black.grid[k][y][x] = lo + t * (hi - lo);
            }
    isp->black.spatial = true;
    return true;
}

/* Tile-centred coordinates, clamped at outer centres. No scene-derived black estimate. */
static inline int
black_at(const struct isp *isp, const struct redwood_camera_frame *f, unsigned x, unsigned y)
{
    if (!isp) return (int)f->black;
    unsigned site = (y & 1) * 2 + (x & 1);
    if (!isp->black.spatial)
        return (isp->black.band_row && y >= isp->black.band_row ? isp->black.low : isp->black.site)[site];
    float gx = ((float)x + 0.5f) * BLACK_GRID_W / f->width - 0.5f;
    float gy = ((float)y + 0.5f) * BLACK_GRID_H / f->height - 0.5f;
    gx = gx < 0 ? 0 : gx > BLACK_GRID_W-1 ? BLACK_GRID_W-1 : gx;
    gy = gy < 0 ? 0 : gy > BLACK_GRID_H-1 ? BLACK_GRID_H-1 : gy;
    unsigned ix = (unsigned)gx, iy = (unsigned)gy;
    unsigned jx = ix+1 < BLACK_GRID_W ? ix+1 : ix, jy = iy+1 < BLACK_GRID_H ? iy+1 : iy;
    float tx = gx-ix, ty = gy-iy;
    const float (*g)[BLACK_GRID_W] = isp->black.grid[site];
    float top = g[iy][ix] + tx*(g[iy][jx]-g[iy][ix]);
    float bottom = g[jy][ix] + tx*(g[jy][jx]-g[jy][ix]);
    return (int)(top + ty*(bottom-top) + 0.5f);
}

/* Decode a raw 2x2 cell using this frame's immutable black correction. */
static inline void
cell(const struct isp *isp, const struct redwood_camera_frame *f, const uint8_t *raw, uint32_t cy, uint32_t cx, int v[4])
{
    const uint8_t *top = raw + (size_t)cy * 2 * f->stride;
    const uint8_t *g0 = top + (size_t)(cx >> 1) * 5, *g1 = g0 + f->stride;
    unsigned o = (cx & 1) * 2;
    v[0] = (g0[o] << 2 | (g0[4] >> (o * 2) & 3)) - black_at(isp, f, cx*2, cy*2);
    v[1] = (g0[o + 1] << 2 | (g0[4] >> (o * 2 + 2) & 3)) - black_at(isp, f, cx*2+1, cy*2);
    v[2] = (g1[o] << 2 | (g1[4] >> (o * 2) & 3)) - black_at(isp, f, cx*2, cy*2+1);
    v[3] = (g1[o + 1] << 2 | (g1[4] >> (o * 2 + 2) & 3)) - black_at(isp, f, cx*2+1, cy*2+1);
    for (int i = 0; i < 4; i++) v[i] = v[i] < 0 ? 0 : v[i];
}

float
isp_sharpness(const struct isp *isp, const struct redwood_camera_frame *f, const uint8_t *raw, float x0, float y0, float x1, float y1, float *level)
{
	enum { BLOCK = 4, MAX_BLOCKS = 512 };
	uint32_t cells_w = f->width / 2, cells_h = f->height / 2;
	uint32_t cx0 = (uint32_t)(x0 * cells_w), cx1 = (uint32_t)(x1 * cells_w), cy0 = (uint32_t)(y0 * cells_h),
	    cy1 = (uint32_t)(y1 * cells_h);
	float above[MAX_BLOCKS], here[MAX_BLOCKS];
	double steps = 0, sum = 0;
	uint32_t blocks_w, rows = 0, n = 0;
	int r, b;

	cell_places(f->bayer, &r, &b);
	cx1 = cx1 > cells_w ? cells_w : cx1;
	cy1 = cy1 > cells_h ? cells_h : cy1;
	blocks_w = cx1 > cx0 ? (cx1 - cx0) / BLOCK : 0;
	blocks_w = blocks_w > MAX_BLOCKS ? MAX_BLOCKS : blocks_w;
	/*
	 * Green's mean over blocks of 4x4 cells, and the squares of the steps between neighbouring
	 * blocks: a cell's own noise is a quarter of itself in a block's mean, and the picture's edges are
	 * not -- in the dark, at 32x and more, the steps from cell to cell were the noise's alone and the
	 * focus went wherever it liked.
	 */
	for (uint32_t by = cy0; by + BLOCK <= cy1; by += BLOCK, rows++) {
		for (uint32_t bx = 0; bx < blocks_w; bx++) {
			uint32_t g = 0;

			for (uint32_t cy = by; cy < by + BLOCK; cy++) {

				for (uint32_t cx = cx0 + bx * BLOCK; cx < cx0 + bx * BLOCK + BLOCK; cx++) {
					int v[4];

					cell(isp, f, raw, cy, cx, v);
					for (int i = 0; i < 4; i++) {
						g += i != r && i != b ? (uint32_t)v[i] : 0;
					}
				}
			}
			here[bx] = g / (2.0f * BLOCK * BLOCK);
			sum += here[bx];
			n++;
			if (bx > 0) {
				steps += (here[bx] - here[bx - 1]) * (here[bx] - here[bx - 1]);
			}
			if (rows > 0) {
				steps += (here[bx] - above[bx]) * (here[bx] - above[bx]);
			}
		}
		memcpy(above, here, sizeof(float) * blocks_w);
	}
	double mean = n ? sum / n : 0;

	if (level != NULL) {
		*level = (float)mean;
	}
	return mean > 0 ? (float)(steps / n / (mean * mean)) : 0;
}

uint32_t
isp_window_green(const struct isp *isp, const struct redwood_camera_frame *f, const uint8_t *raw,
    float x0, float y0, float x1, float y1, double *mean)
{
    uint32_t count = 0, cw = f->width / 2, ch = f->height / 2;
    double sum = 0;
    int r, b;

    *mean = 0;
    if (!(x0 >= 0 && y0 >= 0 && x1 <= 1 && y1 <= 1 && x0 < x1 && y0 < y1)) return 0;
    cell_places(f->bayer, &r, &b);
    for (uint32_t cy = (uint32_t)(y0 * ch); cy < (uint32_t)(y1 * ch); cy += 6) {
        for (uint32_t cx = (uint32_t)(x0 * cw); cx < (uint32_t)(x1 * cw); cx += 6) {
            int v[4];
            cell(isp, f, raw, cy, cx, v);
            for (int k = 0; k < 4; k++) if (k != r && k != b) sum += v[k] / 2.0;
            count++;
        }
    }
    if (count) *mean = sum / count;
    return count;
}

static inline void lsc_at(const struct isp *isp, float u, float v, float g[3]);

void
isp_measure(const struct isp *isp, const struct redwood_camera_frame *f, const uint8_t *raw, struct isp_stats *s)
{
	uint32_t cells_w = f->width / 2, cells_h = f->height / 2;
	double sum[3] = { 0, 0, 0 }, grey[2] = { 0, 0 }, neutral[2] = { 0, 0 };
	float gains[3] = { 1, 1, 1 };
	int r, b;

	memset(s, 0, sizeof(*s));
	cell_places(f->bayer, &r, &b);
	for (uint32_t cy = 0; cy < cells_h; cy += 4) {
		float v_pos = cells_h > 1 ? (float)cy / (cells_h - 1) : 0;

		for (uint32_t cx = 0; cx < cells_w; cx += 4) {
			int v[4], g = 0, top_v = 0;

			cell(isp, f, raw, cy, cx, v);
			for (int i = 0; i < 4; i++) {
				g += i != r && i != b ? v[i] : 0;
				top_v = v[i] > top_v ? v[i] : top_v;
			}
			g /= 2;
			sum[0] += v[r];
			sum[1] += g;
			sum[2] += v[b];
			/*
			 * The white balance leaves out a cell with a colour near white -- a lamp, a screen:
			 * green, the most sensitive, stops there first and the cell would count as magenta --
			 * and one near black, where noise cut off at the black level is all there is.
			 */
			if (top_v < WHITE * 9 / 10 && g >= 24) {
				float cr = (float)v[r], cg = (float)g, cb = (float)v[b];

				/*
				 * As the picture will have it: the lens shading raises the corners several times, and
				 * the light there counts for that much more than in the frame as it comes.
				 */
				if (isp != NULL && isp->lsc.on) {
					lsc_at(isp, cells_w > 1 ? (float)cx / (cells_w - 1) : 0, v_pos, gains);
					cr *= gains[0];
					cg *= gains[1];
					cb *= gains[2];
				}
				/*
				 * Each cell's colour, not its light: summed, a lamp or a screen in the picture -- tens of
				 * times brighter than the room it is in -- would have the white balance to itself, and
				 * the room would be left the colour of its light.
				 */
				grey[0] += cr / cg;
				grey[1] += cb / cg;
				s->grey_cells++;
				/*
				 * Grey, or within a third of it in red and blue, with the white balance as it is: what
				 * the white balance should make grey, without the coloured things around it (the
				 * colour matrix makes any mistake in it twice as plain).
				 */
				if (isp != NULL) {
					float wr = cr * isp->wb[0] / cg, wb = cb * isp->wb[2] / cg;

					if (wr > 0.75f && wr < 1.33f && wb > 0.75f && wb < 1.33f) {
						neutral[0] += cr / cg;
						neutral[1] += cb / cg;
						s->neutral_cells++;
					}
				}
			}
			s->hist[g >> 4 > 63 ? 63 : g >> 4]++;
			s->cells++;
		}
	}
	for (int c = 0; c < 3; c++) {
		s->mean[c] = s->cells ? sum[c] / s->cells : 0;
	}
	for (int c = 0; c < 2; c++) {
		s->grey[c] = s->grey_cells ? grey[c] / s->grey_cells : 0;
		s->neutral[c] = s->neutral_cells ? neutral[c] / s->neutral_cells : 0;
	}
	for (int i = 63, above = 0; i >= 0; i--) {
		above += s->hist[i];
		if (above * 100 >= (int)s->cells) {
			s->bright = i * 16 + 8;
			break;
		}
	}
}

/*
 * What the kernel will set for an ask (mtk_cam_jn1.h, cam_jn1_ae_clamp): the frame within the mode's, the lines
 * from 4 to the frame less the margin and in whole groups of 4 (hs_video's binning), the gain within its limits.
 * The gain makes up what the rounding takes from the lines.
 */
static void
ae_normalise(const struct redwood_camera_frame *f, uint32_t *lines, uint32_t *gain, uint32_t *frame_lines)
{
	uint32_t fmax = f->frame_lines_max ? f->frame_lines_max : 0xffff;
	uint32_t want = *frame_lines ? *frame_lines : *lines > fmax - f->margin ? fmax : *lines + f->margin;
	uint32_t fl = want < f->frame_lines_min ? f->frame_lines_min : want > fmax ? fmax : want;
	uint32_t l = *lines > fl - f->margin ? fl - f->margin : *lines;
	double g;

	l = (l < ISP_AE_LINE_STEP ? ISP_AE_LINE_STEP : l) / ISP_AE_LINE_STEP * ISP_AE_LINE_STEP;
	g = (double)*gain * *lines / l;
	g = g < f->gain_unity ? f->gain_unity : g > f->gain_max ? f->gain_max : g;
	*lines = l;
	*gain = (uint32_t)g;
	*frame_lines = *frame_lines ? fl : 0;
}

void
isp_ae_sent(struct isp *isp, bool written)
{
	if (!written) {
		isp->asked = false;
		isp->digital_next = isp->digital;
	}
}

/*
 * Green's mean towards 15 % of white, unless that would put 1 % of the picture into white. The
 * exposure, longest first: the frame's lines at the shortest frame, then gain to 16x, then frames up
 * to max_frame_lines, then gain to the most; beyond that, digital gain (up to 4x).
 */
bool
isp_ae(struct isp *isp, const struct redwood_camera_frame *f, const struct isp_stats *s, struct redwood_camera_command *c)
{
	double now, ratio, want, target, mean, bright, limit;
	uint32_t fast = f->frame_lines_min - f->margin, longest = isp->max_frame_lines ? isp->max_frame_lines : 2 * f->frame_lines_min;
	uint32_t lines, gain, frame_lines = 0;
	double digital = 1;

	if (isp->ae_held) {
		return false;
	}
	if (isp->asked && (f->exposure_lines != isp->asked_lines || f->gain != isp->asked_gain)) {
		if (!isp->ae_ack || ++isp->ae_waits < ISP_AE_WAITS) {
			return false;           /* (the last change not in the frames yet) */
		}
		/* never seen: the frames' exposure is the one there is, and the next ask starts from it */
		isp->asked = false;
		isp->ae_waits = 0;
		isp->digital_next = isp->digital;
		isp->ae_held = ++isp->ae_misses >= ISP_AE_MISSES;
		return false;
	}
	isp->ae_waits = 0;
	isp->ae_misses = isp->asked ? 0 : isp->ae_misses;
	/*
	 * The digital gain changes with the frame that has the sensor's new exposure, not when it is asked for (two
	 * frames earlier): the picture stepped twice for every change (2026-11-12, "exposure goes in steps").
	 */
	isp->digital = isp->digital_next;
	now = (double)f->exposure_lines * f->gain / f->gain_unity * isp->digital;
	target = (isp->ae_target > 0 ? isp->ae_target : 0.15) * WHITE;
	mean = s->mean[1] * isp->digital > 0.5 ? s->mean[1] * isp->digital : 0.5;
	bright = s->bright * isp->digital;
	/* (the measured levels are the sensor's: digital gain is applied to the picture only) */
	ratio = target / mean;
	if (bright * ratio > 0.9 * WHITE && bright > 0) {
		ratio = 0.9 * WHITE / bright > target / mean * 0.5 ? 0.9 * WHITE / bright : target / mean * 0.5;
	}
	ratio = ratio < 0.25 ? 0.25 : ratio > 4 ? 4 : ratio;
	if (ratio > 0.94 && ratio < 1.06) {
		return false;
	}
	/* small steps, a little larger when far off: up to 2.6 times at once showed as jumps */
	want = pow(ratio, 0.7);
	limit = ratio > 2 || ratio < 0.5 ? 1.5 : 1.15;     /* (the user: "auto exposure is perfect" with these) */
	want = want > limit ? limit : want < 1 / limit ? 1 / limit : want;
	want *= now;
	if (want <= fast) {
		lines = want < 4 ? 4 : (uint32_t)want;
		gain = f->gain_unity;
	} else if (want <= (double)fast * 16) {
		lines = fast;
		gain = (uint32_t)(want / fast * f->gain_unity);
	} else {
		lines = (uint32_t)(want / 16);
		lines = lines > longest - f->margin ? longest - f->margin : lines < fast ? fast : lines;
		frame_lines = lines + f->margin;
		double g = want / lines;

		if (g > (double)f->gain_max / f->gain_unity) {
			digital = g / ((double)f->gain_max / f->gain_unity);
			digital = digital > 2 ? 2 : digital;   /* (2x at the most: beyond it a dark room was only coloured noise, 2026-11-12) */
			g = (double)f->gain_max / f->gain_unity;
		}
		gain = (uint32_t)(g * f->gain_unity);
	}
	/*
	 * Anti-flicker (50 Hz mains: lights pulse every 10 ms): an exposure of whole 10 ms periods sees every row of
	 * the rolling shutter get the same light; anything else shows bands rolling through the picture. So the
	 * lines go down to a whole number of periods and the gain makes up the rest; only a scene too bright for one
	 * period at 1x gets a shorter exposure. (On the S20, 2026-11-11: banding in dim light and AE hunting.)
	 */
	if (f->line_ns > 0) {
		uint32_t band = (uint32_t)(10000000.0 / f->line_ns + 0.5);

		if (band > 4 && lines >= band) {
			uint32_t q = lines / band * band;
			double g = (double)gain * lines / q;
			double gmax = f->gain_max;

			if (g > gmax) {
				digital *= g / gmax;
				digital = digital > 2 ? 2 : digital;   /* (2x at the most: beyond it a dark room was only coloured noise, 2026-11-12) */
				g = gmax;
			}
			gain = (uint32_t)g;
			lines = q;
			if (frame_lines != 0 && frame_lines < lines + f->margin) {
				frame_lines = lines + f->margin;
			}
		} else if (band > 4 && want >= band) {
			/* (bright enough for a whole period only with a little more than 1x: still one period) */
			lines = band;
			gain = f->gain_unity;
		}
	}
	if (isp->ae_ack) {
		ae_normalise(f, &lines, &gain, &frame_lines);
	}
	isp->digital_next = (float)digital;
	isp->asked_lines = lines;
	isp->asked_gain = gain;
	isp->asked_frame_lines = frame_lines;
	isp->asked = true;
	memset(c, 0, sizeof(*c));
	c->command = REDWOOD_CAMERA_EXPOSURE;
	c->a = lines;
	c->b = gain;
	c->c = frame_lines;
	return true;
}

/*
 * The point of the reference lights' line nearest a light seen as red over green rg and blue over
 * green bg, on their logarithms: where along it (segment i and how far into it, 0 to 1).
 */
static void
on_reference_line(const struct isp_tuning *t, float rg, float bg, uint32_t *segment, float *along)
{
	float x = logf(rg), y = logf(bg), best = INFINITY;

	*segment = 0;
	*along = 0;
	for (uint32_t i = 0; i + 1 < t->refs; i++) {
		float x0 = logf(t->ref[i][0]), y0 = logf(t->ref[i][1]), dx = logf(t->ref[i + 1][0]) - x0,
		    dy = logf(t->ref[i + 1][1]) - y0, length = dx * dx + dy * dy;
		float u = length > 0 ? ((x - x0) * dx + (y - y0) * dy) / length : 0, d;

		u = u < 0 ? 0 : u > 1 ? 1 : u;
		d = (x0 + u * dx - x) * (x0 + u * dx - x) + (y0 + u * dy - y) * (y0 + u * dy - y);
		if (d < best) {
			best = d;
			*segment = i;
			*along = u;
		}
	}
}

float
isp_cct(const struct isp *isp)
{
	const struct isp_tuning *t = isp->tuning;
	uint32_t i;
	float u;

	if (t == NULL || t->refs < 2 || isp->wb[0] <= 0 || isp->wb[2] <= 0) {
		return 0;
	}
	on_reference_line(t, 1 / isp->wb[0], 1 / isp->wb[2], &i, &u);
	return t->ref[i][2] + u * (t->ref[i + 1][2] - t->ref[i][2]);
}

void
isp_awb(struct isp *isp, const struct isp_stats *s)
{
	/*
	 * The nearly grey cells, when there are enough of them (1 in 32); else every cell neither near
	 * white nor near black, when there are enough of those (1 in 16); else every cell's light.
	 */
	float r, b;

	if (s->neutral_cells * 32 >= s->cells && s->neutral[0] > 0.01 && s->neutral[1] > 0.01) {
		r = (float)(1 / s->neutral[0]);
		b = (float)(1 / s->neutral[1]);
	} else if (s->grey_cells * 16 >= s->cells && s->grey[0] > 0.01 && s->grey[1] > 0.01) {
		r = (float)(1 / s->grey[0]);
		b = (float)(1 / s->grey[1]);
	} else if (s->mean[0] >= 2 && s->mean[1] >= 2 && s->mean[2] >= 2) {
		r = (float)(s->mean[1] / s->mean[0]);
		b = (float)(s->mean[1] / s->mean[2]);
	} else {
		return;
	}

	/*
	 * Onto the line of the reference lights: a scene's own colours pull grey world off it -- a pink
	 * screen, a green wall -- and off it is what shows as green or magenta, while along it is a
	 * warmer or colder white. (The wide camera under a warm white LED: grey world of the room with a
	 * screen in it 15 % short in both red and blue, the light measured on a white sheet; kept to the
	 * line, 2 % off.)
	 */
	if (isp->tuning != NULL && isp->tuning->refs >= 2) {
		const struct isp_tuning *t = isp->tuning;
		uint32_t i;
		float u;

		on_reference_line(t, 1 / r, 1 / b, &i, &u);
		r = 1 / expf(logf(t->ref[i][0]) + u * (logf(t->ref[i + 1][0]) - logf(t->ref[i][0])));
		b = 1 / expf(logf(t->ref[i][1]) + u * (logf(t->ref[i + 1][1]) - logf(t->ref[i][1])));
	}
	r = r < 0.5f ? 0.5f : r > 4 ? 4 : r;
	b = b < 0.5f ? 0.5f : b > 4 ? 4 : b;
	{
		/* quickly for a stream's first frames (from a guess), then slowly */
		float k = isp->awb_fast > 0 ? 0.45f : 0.1f;

		if (isp->awb_fast > 0) {
			isp->awb_fast--;
		}
		isp->wb[0] = isp->wb[0] * (1 - k) + r * k;
		isp->wb[2] = isp->wb[2] * (1 - k) + b * k;
	}
}

/*
 * the part of the sensor's cells the picture shows: its middle, in the picture's proportions (each cell par times as
 * wide as it is high), 1/zoom of it each way
 */
static void
crop(const struct isp *isp, const struct redwood_camera_frame *f, uint32_t width, uint32_t height, uint32_t *x0, uint32_t *y0,
    uint32_t *cw, uint32_t *ch)
{
	uint32_t w = f->width / 2, h = f->height / 2;
	float zoom = isp->zoom < 1 ? 1 : isp->zoom;
	double par = isp->par > 0 ? isp->par : 1;

	if ((double)width * h > (double)height * w * par) {
		*cw = w;
		*ch = (uint32_t)(w * par * height / width + 1e-6);
	} else {
		*ch = h;
		*cw = (uint32_t)(h * width / (height * par) + 1e-6);
	}
	*cw = (uint32_t)(*cw / zoom) < 2 ? 2 : (uint32_t)(*cw / zoom);
	*ch = (uint32_t)(*ch / zoom) < 2 ? 2 : (uint32_t)(*ch / zoom);
	*x0 = (w - *cw) / 2;
	*y0 = (h - *ch) / 2;
}

void
isp_set_ccm(struct isp *isp, const float m[9])
{
	for (int i = 0; i < 9; i++) {
		isp->ccm[i / 3][i % 3] = m[i];
	}
}

/*
 * The colour matrix with the white balance's and AE's gains folded in, in the gamma table's steps
 * (per 10-bit step above black): out[c] = sum over j of m[c][j] * value[j] (each value lens-shaded).
 */
struct pipe {
	float           wb[3];          /* white balance, digital gain and the curve's scale, per channel */
	float           sat;            /* where the sensor clipped, after those: no channel above it */
	float           m[3][3];        /* the colour matrix */
	bool            identity;
};

static void
pipe_init(const struct isp *isp, struct pipe *p)
{
	float lo = 1e9f;

	p->identity = true;
	for (int j = 0; j < 3; j++) {
		p->wb[j] = isp->wb[j] * (isp->trim[j] > 0 ? isp->trim[j] : 1) * isp->digital * (isp->bias > 0 ? isp->bias : 1) *
		    (LUT_WHITE / (float)WHITE);
		lo = p->wb[j] < lo ? p->wb[j] : lo;
	}
	/*
	 * Highlights white, not purple (2026-11-12): where the sensor clipped, green stops first and the white
	 * balance's larger red and blue gains carry those past it -- magenta. Every channel stops where the
	 * channel with the smallest gain clipped, so a clipped pixel stays neutral.
	 */
	p->sat = (WHITE - 8) * lo;
	for (int c = 0; c < 3; c++) {
		for (int j = 0; j < 3; j++) {
			p->m[c][j] = isp->ccm[c][j];
			p->identity = p->identity && (c == j ? isp->ccm[c][j] == 1 : isp->ccm[c][j] == 0);
		}
	}
}

static inline uint8_t
curve(const struct isp *isp, float v)
{
	int i = (int)(v + 0.5f);

	return isp->gamma[i < 0 ? 0 : i > 4095 ? 4095 : i];
}

static inline void
pixel(const struct isp *isp, const struct pipe *p, float r, float g, float b, uint8_t *rgb)
{
	r *= p->wb[0];
	g *= p->wb[1];
	b *= p->wb[2];
	r = r > p->sat ? p->sat : r;
	g = g > p->sat ? p->sat : g;
	b = b > p->sat ? p->sat : b;
	if (p->identity) {
		rgb[0] = curve(isp, r);
		rgb[1] = curve(isp, g);
		rgb[2] = curve(isp, b);
		return;
	}
	rgb[0] = curve(isp, p->m[0][0] * r + p->m[0][1] * g + p->m[0][2] * b);
	rgb[1] = curve(isp, p->m[1][0] * r + p->m[1][1] * g + p->m[1][2] * b);
	rgb[2] = curve(isp, p->m[2][0] * r + p->m[2][1] * g + p->m[2][2] * b);
}

/* the lens shading's gains at (u, v), 0 to 1 across the sensor */
static inline void
lsc_at(const struct isp *isp, float u, float v, float g[3])
{
	float gx = u * (LSC_W - 1), gy = v * (LSC_H - 1);
	int x = (int)gx, y = (int)gy;

	x = x < 0 ? 0 : x > LSC_W - 2 ? LSC_W - 2 : x;
	y = y < 0 ? 0 : y > LSC_H - 2 ? LSC_H - 2 : y;
	float fx = gx - x, fy = gy - y;

	for (int c = 0; c < 3; c++) {
		const float (*t)[LSC_W] = isp->lsc.gain[c];

		g[c] = (t[y][x] * (1 - fx) + t[y][x + 1] * fx) * (1 - fy) + (t[y + 1][x] * (1 - fx) + t[y + 1][x + 1] * fx) * fy;
	}
}

/* one line of the picture as 8-bit R, G, B */
static void
render_line(const struct isp *isp, const struct redwood_camera_frame *f, const uint8_t *raw, uint32_t width, uint32_t height,
    uint32_t row, uint8_t *rgb)
{
	uint32_t x0, y0, cw, ch, cells_w = f->width / 2, cells_h = f->height / 2;
	int r, b;
	struct pipe p;

	crop(isp, f, width, height, &x0, &y0, &cw, &ch);
	cell_places(f->bayer, &r, &b);
	pipe_init(isp, &p);
	if (isp->turned) {
		row = height - 1 - row;         /* (and each line from its end, below) */
	}
	if (cw < width && ch < height) {
		/*
		 * Magnified (the zoom): each pixel between the four cells around it. The nearest cell blown up
		 * to a square of pixels showed every cell's own colour, its noise and the colours a 2x2 cell
		 * gets wrong at an edge, as coloured dots.
		 */
		float fy = y0 + (row + 0.5f) * ch / height - 0.5f, ty, v_at;
		uint32_t cy0 = fy < 0 ? 0 : (uint32_t)fy, cy1;

		cy0 = cy0 > cells_h - 1 ? cells_h - 1 : cy0;
		cy1 = cy0 + 1 > cells_h - 1 ? cells_h - 1 : cy0 + 1;
		ty = fy < (float)cy0 ? 0 : fy - cy0;
		v_at = cells_h > 1 ? (float)cy0 / (cells_h - 1) : 0;
		float gains[3] = { 1, 1, 1 };
		/*
		 * The two rows of cells this line is between, decoded once into R, G (the two greens' mean), B (2026-11-12:
		 * decoding four cells for every pixel made the rear main's 2016x1512 frames 50-65 ms to draw). Kept from the
		 * line before when it was between the same rows.
		 */
		static __thread float *rows_rgb[2];
		static __thread uint32_t rows_cap, rows_cy[2] = { ~0u, ~0u };
		static __thread const uint8_t *rows_raw;
		static __thread uint64_t rows_seq, rows_time;
		static __thread struct isp_black_levels rows_black;
		static __thread uint32_t rows_bayer, rows_stride, rows_width, rows_height, rows_sensor;

		if (cells_w > rows_cap) {
			for (int k = 0; k < 2; k++) {
				free(rows_rgb[k]);
				rows_rgb[k] = malloc(sizeof(float) * 3 * cells_w);
			}
			rows_cap = cells_w;
			rows_cy[0] = rows_cy[1] = ~0u;
		}
		if (rows_raw != raw || rows_seq != f->sequence || rows_time != f->time || rows_bayer != f->bayer ||
		    rows_stride != f->stride || rows_width != f->width || rows_height != f->height || rows_sensor != f->sensor || memcmp(&rows_black, &isp->black, sizeof(rows_black)) != 0) {
			rows_black = isp->black;
			rows_bayer = f->bayer;
			rows_stride = f->stride;
			rows_width = f->width;
			rows_height = f->height;
			rows_sensor = f->sensor;
			rows_time = f->time;
			rows_raw = raw;
			rows_seq = f->sequence;
			rows_cy[0] = rows_cy[1] = ~0u;
		}
		for (int k = 0; k < 2 && rows_rgb[0] != NULL && rows_rgb[1] != NULL; k++) {
			uint32_t want = k ? cy1 : cy0;

			if (rows_cy[k] == want) {
				continue;
			}
			if (rows_cy[!k] == want) {          /* (the other buffer has it: swap) */
				float *t = rows_rgb[k];

				rows_rgb[k] = rows_rgb[!k];
				rows_rgb[!k] = t;
				rows_cy[!k] = rows_cy[k];
				rows_cy[k] = want;
				continue;
			}
			float *o = rows_rgb[k];

			for (uint32_t cx = 0; cx < cells_w; cx++, o += 3) {
				int v[4], g = 0;

				cell(isp, f, raw, want, cx, v);
				for (int j = 0; j < 4; j++) {
					g += j != r && j != b ? v[j] : 0;
				}
				o[0] = (float)v[r];
				o[1] = g * 0.5f;
				o[2] = (float)v[b];
			}
			rows_cy[k] = want;
		}

		for (uint32_t x = 0; x < width; x++) {
			float fx = x0 + (x + 0.5f) * cw / width - 0.5f, tx, c[3] = { 0, 0, 0 };
			uint32_t cx0 = fx < 0 ? 0 : (uint32_t)fx, cx1;

			cx0 = cx0 > cells_w - 1 ? cells_w - 1 : cx0;
			cx1 = cx0 + 1 > cells_w - 1 ? cells_w - 1 : cx0 + 1;
			tx = fx < (float)cx0 ? 0 : fx - cx0;
			if (rows_rgb[0] != NULL && rows_rgb[1] != NULL) {
				const float *a0 = rows_rgb[0] + 3 * cx0, *a1 = rows_rgb[0] + 3 * cx1;
				const float *b0 = rows_rgb[1] + 3 * cx0, *b1 = rows_rgb[1] + 3 * cx1;
				float w00 = (1 - tx) * (1 - ty), w01 = tx * (1 - ty), w10 = (1 - tx) * ty, w11 = tx * ty;

				for (int ch = 0; ch < 3; ch++) {
					c[ch] = w00 * a0[ch] + w01 * a1[ch] + w10 * b0[ch] + w11 * b1[ch];
				}
			} else for (int k = 0; k < 4; k++) {
				int v[4];
				float w = (k & 1 ? tx : 1 - tx) * (k & 2 ? ty : 1 - ty);

				cell(isp, f, raw, k & 2 ? cy1 : cy0, k & 1 ? cx1 : cx0, v);
				c[0] += w * v[r];
				c[2] += w * v[b];
				for (int j = 0; j < 4; j++) {
					c[1] += j != r && j != b ? w * v[j] * 0.5f : 0;
				}
			}
			if (isp->lsc.on) {
				lsc_at(isp, cells_w > 1 ? (float)cx0 / (cells_w - 1) : 0, v_at, gains);
			}
			pixel(isp, &p, c[0] * gains[0], c[1] * gains[1], c[2] * gains[2], rgb + 3 * ((isp->turned != isp->mirror) ? width - 1 - x : x));
		}
		return;
	}
	uint32_t cy = y0 + (uint32_t)((uint64_t)row * ch / height);
	uint64_t step = ((uint64_t)cw << 16) / width, at = (uint64_t)x0 << 16;
	float v_pos = cells_h > 1 ? (float)cy / (cells_h - 1) : 0, gains[3] = { 1, 1, 1 };

	for (uint32_t x = 0; x < width; x++, at += step) {
		uint32_t cx = (uint32_t)(at >> 16);
		int v[4], g = 0;

		cell(isp, f, raw, cy, cx, v);
		for (int j = 0; j < 4; j++) {
			g += j != r && j != b ? v[j] : 0;
		}
		if (isp->lsc.on) {
			lsc_at(isp, cells_w > 1 ? (float)cx / (cells_w - 1) : 0, v_pos, gains);
		}
		pixel(isp, &p, v[r] * gains[0], g * 0.5f * gains[1], v[b] * gains[2], rgb + 3 * ((isp->turned != isp->mirror) ? width - 1 - x : x));
	}
}

/*
 * Two lines of 8-bit R, G, B as NV12 (BT.601's matrix, which CoreVideo's 420f and 420v and
 * tools/camraw.py take): each pixel's Y (y1 NULL: the second line has none, the picture's last of an
 * odd height), each 2x2's Cb and Cr from the sum of its four. The coefficients in 1/65536ths, video
 * range's scaled to its 219 steps of luma (16 to 235) and 224 of chroma (16 to 240); every value
 * rounded to the nearest step, so that the primaries come back within one step of 0 and 255 (red's and
 * blue's cannot be exact: no 8-bit Y, Cb, Cr is both).
 */
static void
nv12_pair(const uint8_t *rgb0, const uint8_t *rgb1, uint32_t width, uint8_t *y0, uint8_t *y1, uint8_t *uv, bool video_range)
{
	static const int32_t full[9] = { 19595, 38470, 7471, -11058, -21710, 32768, 32768, -27439, -5329 };
	static const int32_t video[9] = { 16829, 33039, 6416, -9714, -19070, 28784, 28784, -24103, -4681 };
	const int32_t *k = video_range ? video : full;
	int32_t oy = (video_range ? 16 << 16 : 0) + (1 << 15);

	for (int l = 0; l < 2; l++) {
		const uint8_t *p = l ? rgb1 : rgb0;
		uint8_t *out = l ? y1 : y0;

		for (uint32_t x = 0; out != NULL && x < width; x++, p += 3) {
			out[x] = (uint8_t)((k[0] * p[0] + k[1] * p[1] + k[2] * p[2] + oy) >> 16);
		}
	}
	for (uint32_t x = 0; x < width; x += 2) {
		uint32_t x1 = x + 1 < width ? x + 1 : x;
		int32_t R = rgb0[3 * x] + rgb0[3 * x1] + rgb1[3 * x] + rgb1[3 * x1];
		int32_t G = rgb0[3 * x + 1] + rgb0[3 * x1 + 1] + rgb1[3 * x + 1] + rgb1[3 * x1 + 1];
		int32_t B = rgb0[3 * x + 2] + rgb0[3 * x1 + 2] + rgb1[3 * x + 2] + rgb1[3 * x1 + 2];
		/*
		 * (the sums are four pixels': 18 bits off, with 128 added and just under half a step to round;
		 * a tie goes down, so that chroma's -127.5, a full colour's, comes out 0 as its +127.5 does 255)
		 */
		int32_t cb = (k[3] * R + k[4] * G + k[5] * B + (128 << 18) + (1 << 17) - 1) >> 18;
		int32_t cr = (k[6] * R + k[7] * G + k[8] * B + (128 << 18) + (1 << 17) - 1) >> 18;

		uv[x] = (uint8_t)(cb < 0 ? 0 : cb > 255 ? 255 : cb);
		uv[x + 1] = (uint8_t)(cr < 0 ? 0 : cr > 255 ? 255 : cr);
	}
}

/*
 * A row of cells in the gamma table's steps: lens shading, white balance, the clip and the colour matrix, everything
 * before the curve, worked out once a cell rather than once a pixel. Kept below 0 and above 4095 where the matrix
 * takes them there: the curve's clamp comes after the pixels between cells, as in the float drawing.
 */
static void
cell_row_steps(const struct isp *isp, const struct pipe *p, const struct redwood_camera_frame *f, const uint8_t *raw,
    uint32_t cy, int r, int b, int16_t *o)
{
	uint32_t cells_w = f->width / 2, cells_h = f->height / 2;
	float gains[3] = { 1, 1, 1 }, v_at = cells_h > 1 ? (float)cy / (cells_h - 1) : 0;

	for (uint32_t cx = 0; cx < cells_w; cx++, o += 3) {
		int v[4], g = 0;
		float c[3], m[3];

		cell(isp, f, raw, cy, cx, v);
		for (int j = 0; j < 4; j++) {
			g += j != r && j != b ? v[j] : 0;
		}
		if (isp->lsc.on) {
			lsc_at(isp, cells_w > 1 ? (float)cx / (cells_w - 1) : 0, v_at, gains);
		}
		c[0] = v[r] * gains[0] * p->wb[0];
		c[1] = g * 0.5f * gains[1] * p->wb[1];
		c[2] = v[b] * gains[2] * p->wb[2];
		for (int k = 0; k < 3; k++) {
			c[k] = c[k] > p->sat ? p->sat : c[k];
		}
		for (int k = 0; k < 3; k++) {
			m[k] = p->identity ? c[k] : p->m[k][0] * c[0] + p->m[k][1] * c[1] + p->m[k][2] * c[2];
			int i = (int)(m[k] + 0.5f);

			o[k] = (int16_t)(i < -32768 ? -32768 : i > 32767 ? 32767 : i);
		}
	}
}

/*
 * isp_render_nv12 with isp->fixed, for a picture bigger than its cells: each pixel between the four cells around it
 * in integers (weights in 1/256ths), then the curve. False where the picture is not bigger (the float drawing does it).
 */
static bool
render_nv12_fixed(const struct isp *isp, const struct redwood_camera_frame *f, const uint8_t *raw, uint8_t *y, size_t y_stride,
    uint8_t *uv, size_t uv_stride, uint32_t width, uint32_t height, uint32_t first_row, uint32_t end_row, bool video_range)
{
	uint32_t x0, y0, cw, ch, cells_w = f->width / 2, cells_h = f->height / 2;
	int r, b;
	struct pipe p;
	static __thread int16_t *rows[2];
	static __thread uint16_t *xs;
	static __thread uint32_t rows_cap, xs_cap;
	int64_t have[2] = { -1, -1 };
	uint8_t line[2][3 * 8192];

	crop(isp, f, width, height, &x0, &y0, &cw, &ch);
	if (!(cw < width && ch < height) || width > 8192 || cells_w == 0 || cells_h == 0) {
		return false;
	}
	if (cells_w > rows_cap) {
		for (int k = 0; k < 2; k++) {
			free(rows[k]);
			rows[k] = malloc(sizeof(int16_t) * 3 * cells_w);
		}
		rows_cap = cells_w;
	}
	if (width > xs_cap) {
		free(xs);
		xs = malloc(sizeof(uint16_t) * 3 * width);
		xs_cap = width;
	}
	if (rows[0] == NULL || rows[1] == NULL || xs == NULL) {
		rows_cap = xs_cap = 0;
		return false;
	}
	cell_places(f->bayer, &r, &b);
	pipe_init(isp, &p);
	/* each pixel's two columns of cells and its weight toward the second, in the picture's order (mirrored or not) */
	for (uint32_t x = 0; x < width; x++) {
		float fx = x0 + (x + 0.5f) * cw / width - 0.5f, tx;
		uint32_t cx0 = fx < 0 ? 0 : (uint32_t)fx, at = (isp->turned != isp->mirror) ? width - 1 - x : x;

		cx0 = cx0 > cells_w - 1 ? cells_w - 1 : cx0;
		tx = fx < (float)cx0 ? 0 : fx - cx0;
		xs[3 * at] = (uint16_t)cx0;
		xs[3 * at + 1] = (uint16_t)(cx0 + 1 > cells_w - 1 ? cells_w - 1 : cx0 + 1);
		xs[3 * at + 2] = (uint16_t)(tx * 256 + 0.5f);
	}
	for (uint32_t row = first_row & ~1u; row < end_row && row < height; row += 2) {
		bool second = row + 1 < height;

		for (int k = 0; k < 2; k++) {
			uint32_t at = second || k == 0 ? row + k : row;
			if (isp->turned) {
				at = height - 1 - at;
			}
			float fy = y0 + (at + 0.5f) * ch / height - 0.5f, ty;
			uint32_t cy0 = fy < 0 ? 0 : (uint32_t)fy, cy1;

			cy0 = cy0 > cells_h - 1 ? cells_h - 1 : cy0;
			cy1 = cy0 + 1 > cells_h - 1 ? cells_h - 1 : cy0 + 1;
			ty = fy < (float)cy0 ? 0 : fy - cy0;
			for (int n = 0; n < 2; n++) {
				uint32_t want = n ? cy1 : cy0;

				if (have[n] == want) {
					continue;
				}
				if (have[!n] == want) {
					int16_t *t = rows[n];

					rows[n] = rows[!n];
					rows[!n] = t;
					have[!n] = have[n];
					have[n] = want;
					continue;
				}
				cell_row_steps(isp, &p, f, raw, want, r, b, rows[n]);
				have[n] = want;
			}
			const int16_t *a = rows[0], *c = rows[1];
			int32_t wy = (int32_t)(ty * 256 + 0.5f);
			uint8_t *o = line[k];

			for (uint32_t x = 0; x < width; x++, o += 3) {
				uint32_t i0 = 3u * xs[3 * x], i1 = 3u * xs[3 * x + 1];
				int32_t wx = xs[3 * x + 2], w00 = (256 - wx) * (256 - wy), w01 = wx * (256 - wy), w10 = (256 - wx) * wy, w11 = wx * wy;

				for (int ch3 = 0; ch3 < 3; ch3++) {
					int32_t v = a[i0 + ch3] * w00 + a[i1 + ch3] * w01 + c[i0 + ch3] * w10 + c[i1 + ch3] * w11;

					v = (v + 32768) >> 16;
					o[ch3] = isp->gamma[v < 0 ? 0 : v > 4095 ? 4095 : v];
				}
			}
		}
		nv12_pair(line[0], line[1], width, y + (size_t)row * y_stride, second ? y + (size_t)(row + 1) * y_stride : NULL,
		    uv + (size_t)(row / 2) * uv_stride, video_range);
	}
	return true;
}

void
isp_render_nv12(const struct isp *isp, const struct redwood_camera_frame *f, const uint8_t *raw, uint8_t *y, size_t y_stride,
    uint8_t *uv, size_t uv_stride, uint32_t width, uint32_t height, uint32_t first_row, uint32_t end_row, bool video_range)
{
	uint8_t line[2][3 * 8192];

	if (width > 8192) {
		return;
	}
	if (isp->fixed && render_nv12_fixed(isp, f, raw, y, y_stride, uv, uv_stride, width, height, first_row, end_row, video_range)) {
		return;
	}
	for (uint32_t row = first_row & ~1u; row < end_row && row < height; row += 2) {
		bool second = row + 1 < height;

		render_line(isp, f, raw, width, height, row, line[0]);
		render_line(isp, f, raw, width, height, second ? row + 1 : row, line[1]);
		nv12_pair(line[0], line[1], width, y + (size_t)row * y_stride, second ? y + (size_t)(row + 1) * y_stride : NULL,
		    uv + (size_t)(row / 2) * uv_stride, video_range);
	}
}

/* one plane's row of samples (ch interleaved), each between the four nearest of the source's (16.16 steps) */
static void
scale_row(const uint8_t *s0, const uint8_t *s1, int32_t wy, uint32_t sw, uint32_t ch, uint32_t width, uint32_t step, uint8_t *o)
{
	uint32_t at = step / 2 > 32768 ? step / 2 - 32768 : 0;

	for (uint32_t x = 0; x < width; x++, at += step, o += ch) {
		uint32_t x0 = at >> 16, x1 = x0 + 1 < sw ? x0 + 1 : sw - 1;
		int32_t wx = (at >> 8) & 255;

		x0 = x0 < sw ? x0 : sw - 1;
		for (uint32_t c = 0; c < ch; c++) {
			int32_t top = s0[ch * x0 + c] * (256 - wx) + s0[ch * x1 + c] * wx;
			int32_t bottom = s1[ch * x0 + c] * (256 - wx) + s1[ch * x1 + c] * wx;

			o[c] = (uint8_t)((top * (256 - wy) + bottom * wy + 32768) >> 16);
		}
	}
}

/* row `row' of `height' from a plane of sh rows: its two rows and the weight toward the second */
static void
scale_rows(uint32_t row, uint32_t height, uint32_t sh, uint32_t *r0, uint32_t *r1, int32_t *wy)
{
	uint64_t step = ((uint64_t)sh << 16) / height, at = step * row + step / 2;

	at = at > 32768 ? at - 32768 : 0;
	*r0 = (uint32_t)(at >> 16) < sh ? (uint32_t)(at >> 16) : sh - 1;
	*r1 = *r0 + 1 < sh ? *r0 + 1 : sh - 1;
	*wy = (int32_t)((at >> 8) & 255);
}

void
isp_scale_nv12(const uint8_t *sy, size_t sy_stride, const uint8_t *suv, size_t suv_stride, uint32_t sw, uint32_t sh,
    uint8_t *y, size_t y_stride, uint8_t *uv, size_t uv_stride, uint32_t width, uint32_t height, uint32_t first_row,
    uint32_t end_row)
{
	uint32_t ystep = (uint32_t)(((uint64_t)sw << 16) / width), cw = (width + 1) / 2, scw = (sw + 1) / 2, sch = (sh + 1) / 2;
	uint32_t cstep = (uint32_t)(((uint64_t)scw << 16) / cw), r0, r1;
	int32_t wy;

	for (uint32_t row = first_row & ~1u; row < end_row && row < height; row++) {
		scale_rows(row, height, sh, &r0, &r1, &wy);
		scale_row(sy + r0 * sy_stride, sy + r1 * sy_stride, wy, sw, 1, width, ystep, y + (size_t)row * y_stride);
		if ((row & 1) == 0) {
			scale_rows(row / 2, (height + 1) / 2, sch, &r0, &r1, &wy);
			scale_row(suv + r0 * suv_stride, suv + r1 * suv_stride, wy, scw, 2, cw, cstep, uv + (size_t)(row / 2) * uv_stride);
		}
	}
}

void
isp_sharpen_y(const uint8_t *src, size_t src_stride, uint8_t *y, size_t y_stride, uint32_t width, uint32_t height,
    uint32_t first_row, uint32_t end_row, int amount)
{
	for (uint32_t row = first_row; row < end_row && row < height; row++) {
		const uint8_t *a = src + (size_t)(row > 0 ? row - 1 : 0) * src_stride, *m = src + (size_t)row * src_stride;
		const uint8_t *c = src + (size_t)(row + 1 < height ? row + 1 : row) * src_stride;
		uint8_t *o = y + (size_t)row * y_stride;

		for (uint32_t x = 0; x < width; x++) {
			uint32_t l = x > 0 ? x - 1 : 0, r = x + 1 < width ? x + 1 : x;
			int32_t blur = a[l] + 2 * a[x] + a[r] + 2 * (m[l] + 2 * m[x] + m[r]) + c[l] + 2 * c[x] + c[r];
			int32_t v = m[x] + (((16 * m[x] - blur) * amount + (1 << 7)) >> 8);

			o[x] = (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v);
		}
	}
}

void
isp_render_bgra(const struct isp *isp, const struct redwood_camera_frame *f, const uint8_t *raw, uint8_t *out, size_t stride,
    uint32_t width, uint32_t height, uint32_t first_row, uint32_t end_row)
{
	uint8_t line[3 * 8192];

	if (width > 8192) {
		return;
	}
	for (uint32_t row = first_row; row < end_row && row < height; row++) {
		uint8_t *o = out + (size_t)row * stride;

		render_line(isp, f, raw, width, height, row, line);
		for (uint32_t x = 0; x < width; x++) {
			o[4 * x] = line[3 * x + 2];
			o[4 * x + 1] = line[3 * x + 1];
			o[4 * x + 2] = line[3 * x];
			o[4 * x + 3] = 255;
		}
	}
}

/* ---- every pixel: bilinear demosaic -------------------------------------------------------------------- */

/* the colour of each site of a 2x2 cell (0 R, 1 G, 2 B), position y * 2 + x */
static void
cfa(uint32_t bayer, int colour[4])
{
	int r, b;

	cell_places(bayer, &r, &b);
	for (int i = 0; i < 4; i++) {
		colour[i] = i == r ? 0 : i == b ? 2 : 1;
	}
}

/* line y of the frame as values above black (y clamped into the frame) */
static void
unpack_line(const struct isp *isp, const struct redwood_camera_frame *f, const uint8_t *raw, int y, int *out)
{
	y = y < 0 ? 0 : y >= (int)f->height ? (int)f->height - 1 : y;
	const uint8_t *line = raw + (size_t)y * f->stride;

	for (uint32_t x = 0; x + 3 < f->width + 3 && x < f->width; x += 4) {
		const uint8_t *g = line + (x >> 2) * 5;

		for (int i = 0; i < 4 && x + i < f->width; i++) {
			int v = (g[i] << 2 | (g[4] >> (i * 2) & 3)) - black_at(isp, f, x + i, (unsigned)y);

			out[x + i] = v < 0 ? 0 : v;
		}
	}
}

/* one line (y) at full size as 8-bit R, G, B, from the lines y - 1, y, y + 1 (l[0..2]) */
static void
full_line(const struct isp *isp, const struct redwood_camera_frame *f, const int *const l[3], uint32_t y, const int colour[4],
    const struct pipe *p, uint8_t *rgb)
{
	int w = (int)f->width;
	float v_pos = f->height > 1 ? (float)y / (f->height - 1) : 0, gains[3] = { 1, 1, 1 };

	for (int x = 0; x < w; x++) {
		float sum[3] = { 0, 0, 0 };
		int n[3] = { 0, 0, 0 };

		/* each colour: its own value where the site has it, else the mean of its sites in the 3x3 around */
		for (int dy = -1; dy <= 1; dy++) {
			const int *line = l[dy + 1];
			int yy = (int)y + dy;

			yy = yy < 0 ? 0 : yy >= (int)f->height ? (int)f->height - 1 : yy;
			for (int dx = -1; dx <= 1; dx++) {
				int xx = x + dx < 0 ? 0 : x + dx >= w ? w - 1 : x + dx;
				int c = colour[(yy & 1) * 2 + (xx & 1)];

				if (dx == 0 && dy == 0) {
					sum[c] = (float)line[xx] * 64;          /* (its own value wins over the neighbours') */
					n[c] = 64;
				} else if (n[c] < 64) {
					sum[c] += (float)line[xx];
					n[c]++;
				}
			}
		}
		if (isp->lsc.on) {
			lsc_at(isp, w > 1 ? (float)x / (w - 1) : 0, v_pos, gains);
		}
		pixel(isp, p, sum[0] / (n[0] ? n[0] : 1) * gains[0], sum[1] / (n[1] ? n[1] : 1) * gains[1],
		    sum[2] / (n[2] ? n[2] : 1) * gains[2], rgb + 3 * x);
	}
}

void
isp_render_full_nv12(const struct isp *isp, const struct redwood_camera_frame *f, const uint8_t *raw, uint8_t *y, size_t y_stride,
    uint8_t *uv, size_t uv_stride, uint32_t first_row, uint32_t end_row, bool video_range)
{
	uint32_t width = f->width;
	int colour[4];
	struct pipe p;
	static __thread int *lines[4];
	static __thread uint8_t *rgb[2];
	static __thread uint32_t have;

	if (width > have) {
		for (int i = 0; i < 4; i++) {
			free(lines[i]);
			lines[i] = malloc(sizeof(int) * width);
		}
		for (int i = 0; i < 2; i++) {
			free(rgb[i]);
			rgb[i] = malloc(3 * (size_t)width);
		}
		have = width;
	}
	cfa(f->bayer, colour);
	pipe_init(isp, &p);
	for (uint32_t row = first_row & ~1u; row < end_row && row < f->height; row += 2) {
		for (int i = 0; i < 4; i++) {
			unpack_line(isp, f, raw, (int)row - 1 + i, lines[i]);
		}
		const int *const above[3] = { lines[0], lines[1], lines[2] }, *const below[3] = { lines[1], lines[2], lines[3] };

		bool second = row + 1 < f->height;

		full_line(isp, f, above, row, colour, &p, rgb[0]);
		full_line(isp, f, below, second ? row + 1 : row, colour, &p, rgb[1]);
		nv12_pair(rgb[0], rgb[1], width, y + (size_t)row * y_stride, second ? y + (size_t)(row + 1) * y_stride : NULL,
		    uv + (size_t)(row / 2) * uv_stride, video_range);
	}
}

/* one line (y) of the sensor demosaiced, as 8-bit R, G, B (the unpacked lines around it in this thread's l) */
static void
demosaic_row(const struct isp *isp, const struct redwood_camera_frame *f, const uint8_t *raw, uint32_t row, const int colour[4],
    const struct pipe *p, int *const l[3], uint8_t *rgb)
{
	for (int i = 0; i < 3; i++) {
		unpack_line(isp, f, raw, (int)row - 1 + i, l[i]);
	}
	full_line(isp, f, (const int *const *)l, row, colour, p, rgb);
}

void
isp_render_still_nv12(const struct isp *isp, const struct redwood_camera_frame *f, const uint8_t *raw, uint8_t *y, size_t y_stride,
    uint8_t *uv, size_t uv_stride, uint32_t width, uint32_t height, uint32_t first_row, uint32_t end_row, bool video_range)
{
	uint32_t x0, y0, cw, ch, fw = f->width;
	int colour[4];
	struct pipe p;
	static __thread int *lines[3];
	static __thread uint8_t *rows[2], *out[2];
	static __thread uint32_t have_fw, have_width;
	int32_t cached[2] = { -1, -1 };

	if (fw > have_fw) {
		for (int i = 0; i < 3; i++) {
			free(lines[i]);
			lines[i] = malloc(sizeof(int) * fw);
		}
		for (int i = 0; i < 2; i++) {
			free(rows[i]);
			rows[i] = malloc(3 * (size_t)fw);
		}
		have_fw = fw;
	}
	if (width > have_width) {
		for (int i = 0; i < 2; i++) {
			free(out[i]);
			out[i] = malloc(3 * (size_t)width);
		}
		have_width = width;
	}
	if (lines[2] == NULL || rows[1] == NULL || out[1] == NULL) {
		return;
	}
	crop(isp, f, width, height, &x0, &y0, &cw, &ch);
	cfa(f->bayer, colour);
	pipe_init(isp, &p);
	float sx_step = 2.0f * cw / width, sy_step = 2.0f * ch / height;

	for (uint32_t row = first_row & ~1u; row < end_row && row < height; row += 2) {
		for (int k = 0; k < 2; k++) {
			uint32_t r = row + k < height ? row + k : row, at = isp->turned ? height - 1 - r : r;
			float sy = 2.0f * y0 + (at + 0.5f) * sy_step - 0.5f, ty;
			uint32_t sy0 = sy < 0 ? 0 : (uint32_t)sy, sy1, slot[2];

			sy0 = sy0 > f->height - 1 ? f->height - 1 : sy0;
			sy1 = sy0 + 1 > f->height - 1 ? f->height - 1 : sy0 + 1;
			ty = sy < (float)sy0 ? 0 : sy - sy0;
			/* the two lines of the sensor it is between, demosaiced (kept from the line before where they are the same) */
			for (int n = 0; n < 2; n++) {
				uint32_t want = n ? sy1 : sy0;

				if (cached[0] == (int32_t)want || cached[1] == (int32_t)want) {
					slot[n] = cached[0] == (int32_t)want ? 0 : 1;
					continue;
				}
				/* (into the slot the other line does not need: sy0's for sy1, and sy1's kept for sy0) */
				slot[n] = n == 1 ? slot[0] ^ 1 : cached[0] == (int32_t)sy1 ? 1 : 0;
				demosaic_row(isp, f, raw, want, colour, &p, lines, rows[slot[n]]);
				cached[slot[n]] = (int32_t)want;
			}
			const uint8_t *a = rows[slot[0]], *b = rows[slot[1]];
			uint8_t *o = out[k];

			for (uint32_t x = 0; x < width; x++) {
				float sx = 2.0f * x0 + (x + 0.5f) * sx_step - 0.5f, tx;
				uint32_t sx0 = sx < 0 ? 0 : (uint32_t)sx, sx1;

				sx0 = sx0 > fw - 1 ? fw - 1 : sx0;
				sx1 = sx0 + 1 > fw - 1 ? fw - 1 : sx0 + 1;
				tx = sx < (float)sx0 ? 0 : sx - sx0;
				uint8_t *px = o + 3 * ((isp->turned != isp->mirror) ? width - 1 - x : x);

				for (int c = 0; c < 3; c++) {
					float top = a[3 * sx0 + c] + tx * (a[3 * sx1 + c] - a[3 * sx0 + c]);
					float bottom = b[3 * sx0 + c] + tx * (b[3 * sx1 + c] - b[3 * sx0 + c]);

					px[c] = (uint8_t)(top + ty * (bottom - top) + 0.5f);
				}
			}
		}
		bool second = row + 1 < height;

		nv12_pair(out[0], out[1], width, y + (size_t)row * y_stride, second ? y + (size_t)(row + 1) * y_stride : NULL,
		    uv + (size_t)(row / 2) * uv_stride, video_range);
	}
}

/* ---- lens shading from a flat field --------------------------------------------------------------------- */

bool
isp_lsc_from_flat(struct isp *isp, const struct redwood_camera_frame *f, const uint8_t *raw, float *min_ratio)
{
	uint32_t cells_w = f->width / 2, cells_h = f->height / 2, half_w = cells_w / (LSC_W - 1) / 2, half_h = cells_h / (LSC_H - 1) / 2;
	float level[3][LSC_H][LSC_W], top[3] = { 0, 0, 0 };
	uint32_t clipped = 0, seen = 0;
	int r, b;

	cell_places(f->bayer, &r, &b);
	for (int gy = 0; gy < LSC_H; gy++) {
		for (int gx = 0; gx < LSC_W; gx++) {
			int cx0 = (int)((uint64_t)gx * (cells_w - 1) / (LSC_W - 1)) - (int)half_w;
			int cy0 = (int)((uint64_t)gy * (cells_h - 1) / (LSC_H - 1)) - (int)half_h;
			double sum[3] = { 0, 0, 0 };
			uint32_t n = 0;

			for (int cy = cy0; cy <= cy0 + 2 * (int)half_h; cy += 2) {
				for (int cx = cx0; cx <= cx0 + 2 * (int)half_w; cx += 2) {
					int v[4];

					if (cx < 0 || cy < 0 || cx >= (int)cells_w || cy >= (int)cells_h) {
						continue;
					}
					cell(isp, f, raw, (uint32_t)cy, (uint32_t)cx, v);
					sum[0] += v[r];
					sum[2] += v[b];
					for (int j = 0; j < 4; j++) {
						sum[1] += j != r && j != b ? v[j] / 2.0 : 0;
						clipped += v[j] > WHITE - 30;
					}
					seen += 4;
					n++;
				}
			}
			for (int c = 0; c < 3; c++) {
				level[c][gy][gx] = n ? (float)(sum[c] / n) : 0;
				top[c] = level[c][gy][gx] > top[c] ? level[c][gy][gx] : top[c];
			}
		}
	}
	/* bright enough to tell shading from noise, and not clipped anywhere that counts */
	if (top[1] < 100 || clipped * 1000 > seen) {
		return false;
	}
	float darkest = 1;

	for (int c = 0; c < 3; c++) {
		for (int gy = 0; gy < LSC_H; gy++) {
			for (int gx = 0; gx < LSC_W; gx++) {
				float l = level[c][gy][gx] > 1 ? level[c][gy][gx] : 1;

				isp->lsc.gain[c][gy][gx] = top[c] / l;
				if (c == 1 && l / top[c] < darkest) {
					darkest = l / top[c];
				}
			}
		}
	}
	isp->lsc.on = true;
	if (min_ratio != NULL) {
		*min_ratio = darkest;
	}
	return true;
}

/* one module's part of a tuning file (tools/camtuning.py): its ranges, and where each range's values are */
static bool
tune_set(const uint8_t **p, const uint8_t *end, struct isp_tune_set *set, size_t floats)
{
	uint32_t n;

	if (end - *p < 4) {
		return false;
	}
	memcpy(&n, *p, 4);
	*p += 4;
	if (n == 0 || n > TUNE_LIGHTS) {
		return false;
	}
	set->lights = n;
	for (uint32_t i = 0; i < n; i++) {
		if (end - *p < 12) {
			return false;
		}
		memcpy(&set->light[i].lux_from, *p, 4);
		memcpy(&set->light[i].lux_to, *p + 4, 4);
		memcpy(&set->light[i].ccts, *p + 8, 4);
		*p += 12;
		if (set->light[i].ccts == 0 || set->light[i].ccts > TUNE_CCTS) {
			return false;
		}
		for (uint32_t j = 0; j < set->light[i].ccts; j++) {
			if ((size_t)(end - *p) < (2 + floats) * 4) {
				return false;
			}
			memcpy(&set->light[i].cct_from[j], *p, 4);
			memcpy(&set->light[i].cct_to[j], *p + 4, 4);
			set->light[i].v[j] = (const float *)(const void *)(*p + 8);     /* (every field is 4 bytes) */
			*p += (2 + floats) * 4;
		}
	}
	return true;
}

bool
isp_load_tuning(struct isp *isp, const char *path)
{
	struct isp_tuning *t = calloc(1, sizeof(*t));
	int fd = open(path, O_RDONLY);
	struct stat st;
	const uint8_t *p, *end;
	bool good = false;

	if (isp->tuning != NULL) {
		free(isp->tuning->file);
		free(isp->tuning);
		isp->tuning = NULL;
	}
	if (t != NULL && fd >= 0 && fstat(fd, &st) == 0 && st.st_size > 8 && st.st_size < (16 << 20) &&
	    (t->file = malloc((size_t)st.st_size)) != NULL && read(fd, t->file, (size_t)st.st_size) == st.st_size) {
		p = t->file;
		end = p + st.st_size;
		good = memcmp(p, "RWCISP02", 8) == 0;
		p += 8;
		good = good && tune_set(&p, end, &t->ccm, 9) && tune_set(&p, end, &t->lsc, 4 * LSC_W * LSC_H) && end - p >= 4;
		if (good) {
			memcpy(&t->refs, p, 4);
			p += 4;
			good = t->refs <= 16 && (size_t)(end - p) >= t->refs * 12;
		}
		if (good) {
			memcpy(t->ref, p, t->refs * 12);
		}
	}
	if (fd >= 0) {
		close(fd);
	}
	if (!good) {
		if (t != NULL) {
			free(t->file);
		}
		free(t);
		return false;
	}
	isp->tuning = t;
	return true;
}

/*
 * Where x falls among ascending ranges [from[i], to[i]]: in one (a = b), or between two (a, b and how
 * far from a's end to b's start, 0 to 1); before the first, the first; after the last, the last.
 */
static void
pick(const float *from, const float *to, uint32_t n, float x, uint32_t *a, uint32_t *b, float *t)
{
	*a = *b = n - 1;
	*t = 0;
	for (uint32_t i = 0; i < n; i++) {
		if (x <= to[i]) {
			*a = *b = i;
			if (i > 0 && x < from[i]) {
				*a = i - 1;
				*t = (x - to[i - 1]) / (from[i] - to[i - 1]);
			}
			return;
		}
	}
}

/* a module's values for this light and temperature: those of the ranges they fall in, or between */
static void
tune_blend(const struct isp_tune_set *set, float lux_index, float cct, size_t floats, float *out)
{
	float from[TUNE_LIGHTS], to[TUNE_LIGHTS], tl;
	uint32_t la, lb;

	for (uint32_t i = 0; i < set->lights; i++) {
		from[i] = set->light[i].lux_from;
		to[i] = set->light[i].lux_to;
	}
	pick(from, to, set->lights, lux_index, &la, &lb, &tl);
	memset(out, 0, floats * sizeof(float));
	for (int k = 0; k < 2; k++) {
		uint32_t l = k ? lb : la, ca, cb;
		float w = k ? tl : 1 - tl, tc;

		if (w == 0) {
			continue;
		}
		pick(set->light[l].cct_from, set->light[l].cct_to, set->light[l].ccts, cct, &ca, &cb, &tc);
		for (size_t i = 0; i < floats; i++) {
			out[i] += w * ((1 - tc) * set->light[l].v[ca][i] + tc * set->light[l].v[cb][i]);
		}
	}
}

void
isp_tune(struct isp *isp, float lux_index, float cct)
{
	const struct isp_tuning *t = isp->tuning;
	float m[9], g[4 * LSC_H * LSC_W];
	const int grid = LSC_H * LSC_W;

	if (t == NULL) {
		return;
	}
	tune_blend(&t->ccm, lux_index, cct, 9, m);
	isp_set_ccm(isp, m);
	tune_blend(&t->lsc, lux_index, cct, 4 * (size_t)grid, g);
	for (int gy = 0; gy < LSC_H; gy++) {
		for (int gx = 0; gx < LSC_W; gx++) {
			int at = gy * LSC_W + gx;

			isp->lsc.gain[0][gy][gx] = g[at];
			isp->lsc.gain[1][gy][gx] = (g[grid + at] + g[2 * grid + at]) / 2;
			isp->lsc.gain[2][gy][gx] = g[3 * grid + at];
		}
	}
	isp->lsc.on = true;
}
