/*
 * What the phone's ISP would do with the cameras' RAW10 frames, done by the processor instead
 * (src/camera_isp.c): the levels of a frame, the exposure for the next ones (AE), the white balance
 * (AWB), and a picture: each 2x2 Bayer cell one pixel of colour, scaled to the size asked for, or
 * every pixel (bilinear demosaic) at the sensor's own size; lens shading (a grid of gains per
 * colour), the white balance's and AE's gains, a colour matrix, a gamma; as 8-bit YCbCr 4:2:0 (NV12,
 * full range: CoreVideo's 420f, or video range: 420v) or BGRA.
 */
#ifndef CAMERA_ISP_H
#define CAMERA_ISP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "redwood_camera.h"

struct isp;
void isp_set_tone(struct isp *isp, float contrast);
/* Copied with each frame's ISP state; never shared with the next frame's reader. */
#define BLACK_GRID_W 17
#define BLACK_GRID_H 13
#define BLACK_PROFILES 8
struct isp_black_calibration {
    uint32_t width, height, bayer, line_ns, frame_lines, exposure_lines, profiles, grid_w, grid_h, gain_unity;
    struct { uint32_t gain; float grid[4][BLACK_GRID_H][BLACK_GRID_W]; } profile[BLACK_PROFILES];
};
bool isp_load_black_calibration(struct isp_black_calibration *cal, const char *path);
bool isp_apply_black_calibration(struct isp *isp, const struct isp_black_calibration *cal,
    const struct redwood_camera_frame *f);
struct isp_black_levels {
    int site[4], low[4]; /* raw 2x2 site order, above and below band_row */
    uint32_t band_row;   /* 0: no lower band; otherwise an even raw-image row */
    bool spatial;
    float grid[4][BLACK_GRID_H][BLACK_GRID_W]; /* additive RAW pedestal at tile centres */
};

struct isp_stats {
	double          mean[3];        /* R, G, B above black, in 10-bit steps */
	double          bright;         /* the level of green that 1 % of the cells are above */
	uint32_t        hist[64];       /* green above black, 16 steps a bin */
	uint32_t        cells;
	/*
	 * Red over green and blue over green, lens-shaded, each cell's counted once however bright it is:
	 * the mean of the cells none of whose colours is near white or near black, and of those of them
	 * that are grey or nearly with the white balance as it is.
	 */
	double          grey[2], neutral[2];
	uint32_t        grey_cells, neutral_cells;
};

/*
 * Lens shading: a gain for each colour at each point of a grid laid over the sensor (corners on its
 * corners), between the points bilinear. Off until it is given one (isp_lsc_from_flat(), isp_tune()).
 */
#define LSC_W           17
#define LSC_H           13
struct isp_lsc {
	bool            on;
	float           gain[3][LSC_H][LSC_W];
};

/*
 * A camera's colour tuning, as tools/camtuning.py makes it out of the camera's tuning file of Android's
 * camera stack: colour matrices and lens shading grids, each per range of the scene's light (a lux
 * index, Qualcomm's measure: higher is darker) and within that per range of the light's colour
 * temperature.
 */
#define TUNE_LIGHTS     6
#define TUNE_CCTS       6
struct isp_tune_set {
	uint32_t        lights;
	struct {
		float           lux_from, lux_to;
		uint32_t        ccts;
		float           cct_from[TUNE_CCTS], cct_to[TUNE_CCTS];
		const float     *v[TUNE_CCTS];  /* a matrix by rows (9), or R, Gr, Gb and B grids (4 x 13 x 17) */
	} light[TUNE_LIGHTS];
};
struct isp_tuning {
	struct isp_tune_set ccm, lsc;
	/*
	 * The white balance's reference lights, from the bluest to the reddest: each as the sensor sees a
	 * grey under it (red over green, blue over green), and the colour temperature its tables are
	 * picked by (tools/camtuning.py). Between them, the line the white balance keeps to.
	 */
	uint32_t        refs;
	float           ref[16][3];
	void            *file;
};

struct isp {
	struct isp_black_levels black;
	float           wb[3];          /* the white balance's gains, green 1 */
	float           trim[3];        /* a fixed correction of the white balance (0: none), per channel */
	int             awb_fast;       /* frames left of a quick white balance (a stream's start) */
	float           digital;        /* more gain, for what AE cannot reach with the sensor's */
	float           digital_next;   /* the digital gain that goes with the exposure asked for, from its first frame */
	float           bias;           /* the exposure slider's, on the picture at once (0: none); AE does not see it */
	float           zoom;           /* the picture is the middle 1/zoom of the sensor each way (1: the whole of it) */
	double          par;            /* a cell's width over its height as the picture shows it (1: square) */
	bool            turned;         /* the picture turned half round (a sensor mounted the other way up) */
	bool            mirror;         /* ... and/or mirrored left to right (each line from its end) */
	float           ccm[3][3];      /* the colour matrix, camera RGB (white balanced) to linear sRGB; rows sum to 1 */
	struct isp_lsc  lsc;
	uint8_t         gamma[4096];    /* linear (959 above black is 3836) to 8 bits, sRGB's curve */
	uint32_t        asked_lines, asked_gain, asked_frame_lines;     /* what AE asked for last */
	bool            asked;
	bool            ae_ack;         /* AE asks only for what the sensor's mode can take, and stops waiting for an answer */
	uint32_t        ae_waits;       /* AE's turns since the last ask, while it isn't in the frames */
	uint32_t        ae_misses;      /* asks in a row never seen in the frames */
	bool            ae_held;        /* AE stopped after too many of those */
	uint32_t        max_frame_lines;        /* the longest frame AE may ask for (0: twice the shortest) */
	struct isp_tuning *tuning;              /* isp_load_tuning()'s, or none */
	float           ae_target;      /* the green level AE holds, a fraction of white (0: 0.15) */
	bool            fixed;          /* the moving pictures drawn in integers, the cells' colours worked out first */
};

void isp_init(struct isp *isp);
/*
 * How sharp the picture is in a part of the frame (fractions of it, x0 < x1, y0 < y1): the squares of
 * green's steps between neighbouring blocks of 4x4 cells, over green's level squared -- higher is sharper,
 * the same scene at any exposure the same; and green's mean level there (level, may be NULL).
 */
float isp_sharpness(const struct isp *isp, const struct redwood_camera_frame *f, const uint8_t *raw, float x0, float y0, float x1, float y1, float *level);
/* Tap meter: sparse green mean above this frame's per-site black (0 cells for an invalid window). */
uint32_t isp_window_green(const struct isp *isp, const struct redwood_camera_frame *f, const uint8_t *raw,
    float x0, float y0, float x1, float y1, double *mean);
/* the levels, from every 4th cell of every 4th pair of lines (with the processor's lens shading and white balance, if isp) */
void isp_measure(const struct isp *isp, const struct redwood_camera_frame *f, const uint8_t *raw, struct isp_stats *s);
/* the exposure for the frames to come: true, and the command filled in, when it should change */
bool isp_ae(struct isp *isp, const struct redwood_camera_frame *f, const struct isp_stats *s, struct redwood_camera_command *c);
/* with ae_ack: whether isp_ae's command was written whole; one that wasn't is not waited for */
void isp_ae_sent(struct isp *isp, bool written);
/*
 * The white balance: grey world -- of the nearly grey, when enough is -- kept to the line of the
 * tuning's reference lights when there is one, a little of the way at a time.
 */
void isp_awb(struct isp *isp, const struct isp_stats *s);
/*
 * A picture of the frame, width x height, of the sensor's middle part with the picture's proportions
 * (rows from first_row to end_row only, for doing it in pieces). NV12: y and uv planes, full range (420f) or video
 * range (420v); BGRA: y only.
 */
void isp_render_nv12(const struct isp *isp, const struct redwood_camera_frame *f, const uint8_t *raw, uint8_t *y, size_t y_stride,
    uint8_t *uv, size_t uv_stride, uint32_t width, uint32_t height, uint32_t first_row, uint32_t end_row, bool video_range);
/*
 * A smaller NV12 picture of a bigger one (the same proportions), each pixel between the four nearest of the bigger;
 * rows from first_row to end_row (even).
 */
void isp_scale_nv12(const uint8_t *sy, size_t sy_stride, const uint8_t *suv, size_t suv_stride, uint32_t sw, uint32_t sh,
    uint8_t *y, size_t y_stride, uint8_t *uv, size_t uv_stride, uint32_t width, uint32_t height, uint32_t first_row,
    uint32_t end_row);
/* Luma sharpened: each pixel pushed away from its 3x3 neighbourhood's mean by amount/16 of the difference. */
void isp_sharpen_y(const uint8_t *src, size_t src_stride, uint8_t *y, size_t y_stride, uint32_t width, uint32_t height,
    uint32_t first_row, uint32_t end_row, int amount);
void isp_render_bgra(const struct isp *isp, const struct redwood_camera_frame *f, const uint8_t *raw, uint8_t *out, size_t stride,
    uint32_t width, uint32_t height, uint32_t first_row, uint32_t end_row);
/*
 * Every pixel at the sensor's own size (f->width x f->height): the two colours a site does not have
 * from the same colour's sites around it (bilinear); rows from first_row to end_row (even), NV12.
 */
/*
 * A photograph, width x height: every pixel of the sensor's part the picture shows (the zoom's, turned as the
 * moving pictures are) demosaiced as isp_render_full_nv12() does, and scaled to the picture between the
 * two nearest lines and pixels; rows from first_row to end_row (even), NV12.
 */
void isp_render_still_nv12(const struct isp *isp, const struct redwood_camera_frame *f, const uint8_t *raw, uint8_t *y,
    size_t y_stride, uint8_t *uv, size_t uv_stride, uint32_t width, uint32_t height, uint32_t first_row, uint32_t end_row,
    bool video_range);
void isp_render_full_nv12(const struct isp *isp, const struct redwood_camera_frame *f, const uint8_t *raw, uint8_t *y, size_t y_stride,
    uint8_t *uv, size_t uv_stride, uint32_t first_row, uint32_t end_row, bool video_range);
/*
 * Lens shading measured from a frame of a flat field (a white sheet held over the lens, evenly lit):
 * each colour's level at each grid point (a block's mean) over the brightest of its own; false if
 * the frame is too dark or clipped for it. min_ratio: the darkest point's level over the brightest's.
 */
bool isp_lsc_from_flat(struct isp *isp, const struct redwood_camera_frame *f, const uint8_t *raw, float *min_ratio);
void isp_set_ccm(struct isp *isp, const float m[9]);
/* the tuning in PATH (tools/camtuning.py's) in place of the one there was: false, and none, if it is not one */
bool isp_load_tuning(struct isp *isp, const char *path);
/* the colour matrix and lens shading for a scene of this lux index and colour temperature, from the tuning */
void isp_tune(struct isp *isp, float lux_index, float cct);
/* the colour temperature the white balance is at, by the tuning's reference lights (0: there are none) */
float isp_cct(const struct isp *isp);

#endif
