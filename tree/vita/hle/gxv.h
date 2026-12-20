/* gxv - PS Vita GXM device layer of the PS2RC-Vita render path (guest renderer hooks -> GXM).
 * Contract (w, NDC space, z functions, interval alpha test, cull, clear depth value - matching the backend interface:
 * Rnd3Vtx q=1/w, depth bigger = nearer GEQUAL/GREATER):
 *  - vertices already transformed on the CPU: x, y in guest-frame pixels (cfg.guest_w x guest_h, e.g. 640x448),
 *    z in 0..1 (smaller = nearer, depth test LEQUAL), rgba8 (R in low byte), u, v in 0..1, fog factor (1 = no fog);
 *  - triangle lists and line lists; guest blend factors; alpha test; z test / z write; nearest/linear; wrap/mirror/clamp;
 *  - RGBA8 textures with generation tracking (update/destroy safe while the GPU may still read the old contents);
 *  - gxv_clear (colour and/or depth), gxv_frame_end = submit + present (vsync).
 * Threading: NOT thread-safe; call everything from ONE thread/fiber (whichever owns the GXM context).
 * Errors: functions return < 0; gxv_stats() counts dropped draws. */
#ifndef GXV_H
#define GXV_H
#include <stdint.h>

/* x, y in the draw's space (GxvState.space): guest-frame pixels, or NDC -1..1 with y up; z 0..1 (meaning per
 * GxvState.zfunc); w = clip w (1/q of an HLE Rnd3Vtx) for perspective-correct uv/colour, 1 for 2D. */
typedef struct GxvVert { float x, y, z, w; uint32_t rgba; float u, v; float fog; } GxvVert;   /* 32 bytes */

enum { GXV_TRIANGLES = 0, GXV_LINES = 1 };
/* guest renderer blend factor numbering (ZERO = 1 ... SRCALPHASAT = 11) */
enum { GXV_BLEND_ZERO = 1, GXV_BLEND_ONE, GXV_BLEND_SRCCOLOR, GXV_BLEND_INVSRCCOLOR, GXV_BLEND_SRCALPHA,
	GXV_BLEND_INVSRCALPHA, GXV_BLEND_DESTALPHA, GXV_BLEND_INVDESTALPHA, GXV_BLEND_DESTCOLOR, GXV_BLEND_INVDESTCOLOR,
	GXV_BLEND_SRCALPHASAT };
/* guest renderer alpha test function numbering (NEVER = 1 ... ALWAYS = 8) */
enum { GXV_AT_NEVER = 1, GXV_AT_LESS, GXV_AT_EQUAL, GXV_AT_LEQUAL, GXV_AT_GREATER, GXV_AT_NOTEQUAL, GXV_AT_GEQUAL,
	GXV_AT_ALWAYS };
enum { GXV_ADDR_WRAP = 0, GXV_ADDR_MIRROR = 1, GXV_ADDR_CLAMP = 2 };
enum { GXV_AT_INTERVAL = 9 };   /* pass if alo <= a <= ahi (e.g. HLE atest 3: 0 < a < 0x80 -> 1..127) */
enum { GXV_Z_OFF = 0, GXV_Z_LEQUAL = 1, GXV_Z_GEQUAL = 2, GXV_Z_GREATER = 3, GXV_Z_LESS = 4 };
enum { GXV_SPACE_GUEST = 0, GXV_SPACE_NDC = 1 };
enum { GXV_CULL_NONE = 0, GXV_CULL_CW = 1, GXV_CULL_CCW = 2 };   /* screen-space winding culled */

typedef struct GxvState {
	int tex;                 /* texture handle from gxv_tex_create, 0 = untextured (white) */
	uint8_t linear;          /* 0 nearest, 1 linear (mag and min) */
	uint8_t addr_u, addr_v;  /* GXV_ADDR_* */
	uint8_t blend;           /* 0 = opaque, 1 = src/dst factors below */
	uint8_t src, dst;        /* GXV_BLEND_* */
	uint8_t atest;           /* GXV_AT_* (0 treated as ALWAYS) */
	uint8_t aref;            /* 0..255 */
	uint8_t alo, ahi;        /* GXV_AT_INTERVAL bounds, inclusive */
	uint8_t zfunc, zwrite;   /* GXV_Z_*; z test off = always pass */
	uint8_t space, cull;     /* GXV_SPACE_*, GXV_CULL_* */
	uint8_t fog;             /* 1 = use per-vertex fog with fog_rgba */
	uint8_t color_write;     /* 1 = write colour (normal); 0 = depth-only draw */
	uint32_t fog_rgba;
	uint8_t blend_op;        /* v1.10: GXV_BLEND_OP_* (0 = ADD as before); e.g. the PS2 radiosity bright pass */
} GxvState;
enum { GXV_BLEND_OP_ADD = 0, GXV_BLEND_OP_SUB = 1 /* src - dst */, GXV_BLEND_OP_REVSUB = 2 /* dst - src */,
	GXV_BLEND_OP_MIN = 3, GXV_BLEND_OP_MAX = 4 };

typedef struct GxvConfig {
	unsigned guest_w, guest_h;                 /* guest frame size mapped onto the 960x544 display */
	const void *vp_gxp, *fp_gxp;               /* gxv_v.gxp / gxv_f.gxp (16-byte aligned, kept alive) */
	unsigned vertex_arena_bytes;               /* v1.2.2: vertex memory PER FRAME (3 frames in flight -> 3x allocated, LPDDR uncached); v1.2/v1.2.1: total for 3 frames */
	float clear_depth;                         /* depth at scene start: 1.0 for LEQUAL use, 0.0 for GEQUAL (HLE 3D) */
	/* v1.3: GXM ring buffer sizes (0 = SCE default: VDM 128 KiB, vertex 2 MiB, fragment 512 KiB, fragment USSE 16 KiB)
	 * and debug flags (GXV_DBG_*); zero-initialised configs keep the v1.2 behaviour */
	unsigned vdm_ring, vertex_ring, fragment_ring, fusse_ring;
	unsigned debug;
	unsigned vsync_interval;                   /* v1.3: flip every N vblanks (0/1 = 60 Hz, 2 = stable 30 Hz) */
	unsigned tex_pool_bytes;                   /* v1.4: texture pool chunk (0 = 16 MiB); CDRAM first, LPDDR when CDRAM is full */
	/* v1.5: fragment program WITHOUT the alpha-test discard (gxv_fo.gxp: tex, uFog; NULL = v1.4 behaviour), used for every
	 * draw whose atest is ALWAYS (0) - lets the GPU's hidden-surface removal / early depth work for opaque draws;
	 * GXM parameter buffer size (0 = SCE default 16 MiB; rounded up to 1 MiB) */
	const void *fp_opaque_gxp;
	unsigned param_buffer_bytes;
	/* v1.6: multisample anti-aliasing: 0 = off (v1.5 behaviour), 2 = 2x, 4 = 4x (other values -> off). The scene is
	 * rendered with N samples per pixel and down-sampled when the tiles are written to the display buffer
	 * (SCE_GXM_COLOR_SURFACE_SCALE_MSAA_DOWNSCALE): display buffers, readback and guest coordinates are unchanged;
	 * the depth/stencil surface holds N samples per pixel (4x: ~8.4 MB instead of ~2.1 MB). */
	unsigned msaa;
	/* texture pools when memory runs short (0 = off, the v1.4 behaviour): tex_pool_max_bytes caps the bytes of all
	 * pools (a test switch: a short run then reaches the "pools full" branch that otherwise takes hours of play);
	 * tex_lpddr_floor_bytes keeps that much main memory free when a pool falls back from CDRAM to main memory (the
	 * GPU driver takes render targets and other blocks from the same budget, and refuses them first) */
	unsigned tex_pool_max_bytes, tex_lpddr_floor_bytes;
} GxvConfig;
enum { GXV_DBG_NO_VSYNC = 1,    /* display callback does not wait for vblank (tearing; measurement only) */
	GXV_DBG_FINISH = 2,         /* sceGxmFinish after each scene: us_gpu = pure GPU time of the frame (measurement only) */
	GXV_DBG_NO_STATE_CACHE = 4,  /* v1.3: re-send every render state per draw like v1.2 (measurement only) */
	GXV_DBG_DOUBLE_BUFFER = 8,   /* v1.3: 2 display buffers / 1 pending flip like v1.2 (default now 3 / 2) */
	GXV_DBG_FUB_EVERY_DRAW = 16, /* v1.3: cache state but reserve the fragment uniform buffer on every draw (measurement) */
	GXV_DBG_NO_OPAQUE_FP = 32 }; /* v1.5: ignore fp_opaque_gxp (always the discard program, as v1.4; measurement) */

typedef struct GxvStats {
	unsigned frames, draws, verts, dropped_draws, tex_live, tex_deferred_free, fp_variants;
	int last_error;
	/* v1.2: gxm_draws = real sceGxmDraw calls after batching; times in microseconds (wrap after ~71 min) */
	unsigned gxm_draws, us_draw, us_flush, us_wait, us_tex;
	/* v1.2.2: first dropped draw (0 if none): rc -1 bad args/outside frame, -2 frame vertex arena full,
	 * -3 fragment variant cache full, else GXM error; frame = gxv frame index */
	int first_drop_rc; unsigned first_drop_frame;
	/* v1.3 frame timers (us): sceGxmBeginScene, sceGxmEndScene, sceGxmDisplayQueueAddEntry, sceGxmFinish (GXV_DBG_FINISH),
	 * time inside the display callback (vblank wait, other thread), flips done and vblanks elapsed between first and last flip */
	unsigned us_begin, us_end, us_dq, us_gpu, us_cb, flips, vblanks;
	/* v1.4 textures: bytes in live textures (+ deferred), pool bytes (CDRAM, LPDDR), pools, first failure rc / frame */
	unsigned tex_bytes, tex_pool_cdram, tex_pool_lpddr, tex_pools;
	int first_tex_fail_rc; unsigned first_tex_fail_frame;
	/* v1.5: state applications (= GXM draws after batching) with the discard / the opaque fragment program; parameter buffer */
	unsigned fp_discard_draws, fp_opaque_draws, param_buffer_bytes;
	unsigned msaa, depth_bytes;   /* v1.6: active samples per pixel (1, 2, 4) and depth/stencil surface bytes */
	unsigned tex_live_p8, tex_live_p4;   /* v1.9: live palette textures (included in tex_live) */
	unsigned rt_scenes, rt_live;         /* v1.10: render-to-texture scenes begun (= frame splits), live render textures */
	/* every texture memory failure (first_tex_fail_* keeps only the first), pools refused by the cap or the floor,
	 * updates of a texture the GPU still read that waited for the GPU because no new memory was left (written in
	 * place instead of dropped) */
	unsigned tex_fails, tex_pool_refused, tex_update_waits;
} GxvStats;

int gxv_init(const GxvConfig *cfg);
void gxv_shutdown(void);
int gxv_frame_begin(void);
int gxv_clear(uint32_t rgba, int color, int depth, float depth_value);
int gxv_draw(int prim, const GxvVert *v, unsigned n, const GxvState *st);
int gxv_frame_end(void);                       /* flush batch, end scene (+GPU fence), present (vsync); no GPU wait in v1.2 */
int gxv_tex_create(unsigned w, unsigned h);    /* returns handle > 0 */
/* v1.9 palette textures (GPU-side CLUT lookup: no RGBA8 expansion on the CPU, 4x / 8x less texture memory):
 *  GXV_TEX_P8: 1 byte index per texel, palette of 256 RGBA8 entries; GXV_TEX_P4: 4-bit indices, two per byte, the
 *  LOW nibble is the left texel (the PS2 PSMT4 order), palette of 16 entries. Palette entries RGBA8 with R in the low byte
 *  (as gxv_tex_update's RGBA8; alpha 0..255 - the caller scales the PS2 0..0x80 range). A palette texture draws as black
 *  until gxv_tex_palette is called. gxv_tex_update(tex, indices, pitch_bytes) uploads the indices (pitch in bytes of the
 *  source rows). Updates of indices or palette while the GPU may read them use a new generation (as RGBA8 textures). */
enum { GXV_TEX_RGBA8 = 0, GXV_TEX_P8 = 1, GXV_TEX_P4 = 2 };
int gxv_tex_create_fmt(unsigned w, unsigned h, int fmt);   /* v1.9; gxv_tex_create(w, h) = GXV_TEX_RGBA8 */
int gxv_tex_palette(int tex, const uint32_t *rgba8, unsigned n);   /* v1.9: n = 256 (P8) or 16 (P4); fewer -> rest black */
/* v1.10 render-to-texture (PS2 radiosity / shadow rasters / mirrors / env maps):
 *  gxv_rt_create: an RGBA8 texture that can also be rendered into (handle usable as GxvState.tex; gxv_tex_update refuses it;
 *    free with gxv_tex_destroy). flags GXV_RT_DEPTH = own depth buffer (cleared to cfg.clear_depth at every rt_begin).
 *  gxv_rt_begin(rt, rgba, clear): inside a frame - ends the frame's current scene and starts one on the texture; every
 *    gxv_draw / gxv3d draw goes there; guest-space coordinates (0..guest_w, 0..guest_h) cover the whole texture and NDC
 *    covers it too. clear = 1 fills it with rgba first.
 *  gxv_rt_end: back to the frame: its colour so far is kept (GXM reloads the surface); its depth only with
 *    gxv_rt_keep_depth(1) set BEFORE gxv_frame_begin (depth stored at the split and reloaded: costs a depth write + read).
 *  gxv_frame_tex: texture handle of the frame being drawn (the back display buffer, 960x544, no copy). Sample it only after
 *    a split (between rt_begin and rt_end, or after rt_end for what was drawn before the split).
 *  Composite: an ordinary gxv_draw full-screen quad with blend (ONE/ONE additive, SRCALPHA/INVSRCALPHA ...). */
enum { GXV_RT_DEPTH = 1 };
int gxv_rt_create(unsigned w, unsigned h, unsigned flags);
int gxv_rt_begin(int rt, uint32_t clear_rgba, int clear);
int gxv_rt_end(void);
int gxv_frame_tex(void);
void gxv_rt_keep_depth(int on);
/* v1.10: the guest frame (2D guest space and 3D NDC) is shown in the display rectangle x, y, w, h (960x544 display
 * pixels) instead of the whole screen; the rest is cleared to black at every gxv_frame_begin. w = 0 or h = 0 = whole
 * screen (default, v1.9 behaviour). Takes effect at the next gxv_frame_begin. */
void gxv_set_view(int x, int y, int w, int h);
/* v1.10: copy of the frame drawn so far into render texture rt (scaled to its size, LINEAR) - a split
 * (rt_begin + full-screen quad of gxv_frame_tex + rt_end); the frame continues. With a view rectangle only that rectangle
 * is copied. Then e.g. draw rt full-screen with blend ONE/ONE for radiosity. */
int gxv_grab(int rt);
int gxv_tex_update(int tex, const void *rgba8, unsigned pitch_bytes);
void gxv_tex_destroy(int tex);
int gxv_readback(void *dst_960x544_rgba8);     /* copy of the last presented frame (tests) */
void gxv_stats(GxvStats *out);
/* v1.3 (for gxv3d / w3d epochs): gxv_epoch() = index of the frame being recorded; gxv_gpu_done_epoch() = number of
 * frames whose GPU work is complete (a resource used in frame E is free again when gxv_gpu_done_epoch() > E). */
unsigned gxv_epoch(void);
unsigned gxv_gpu_done_epoch(void);

#endif
