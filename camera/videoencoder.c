/*
 * videoencoder.dylib: the H.264 encoder of h264_encoder.c (OpenH264) inside videocodecd, where VideoToolbox runs the
 * encodes of every process that is not videocodecd while CoreMedia's SeparateCodecProcess_Encode is on, as shipped
 * (cameracaptured's recordings among them). The kernel puts this library into videocodecd alone, and only with
 * mp_vcd=1 (kern_exec.c, amfi_stub.c). videocodecd starts its servers after the library's initializer has run.
 */
#include <stdbool.h>

extern bool redwood_h264_register(void);
#ifdef MAPPLE_TILE_HEVC
extern bool mapple_tile_register(void);
#endif

__attribute__((constructor))
static void
videoencoder_start(void)
{
	(void)redwood_h264_register();
#ifdef MAPPLE_TILE_HEVC
	(void)mapple_tile_register();
#endif
}
