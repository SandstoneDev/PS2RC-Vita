/* hle_raster_vita.c - the render boundary's draw backend (hle_render.h hle_raster_*) on the PS Vita.
 *
 * The pack's host software rasteriser (engine/render/host/hle_raster.c) is #included UNMODIFIED from the build dir
 * (not copied into this repository; its texture decoder contains MIT-adapted code, see the pack's NOTICE.md) with its
 * public functions renamed sw_raster_*. Two screen modes (hle_vita.c --screen):
 *   gxv (default): every draw goes to the GXM device layer gxv:
 *        2D (RndVtx, guest pixels): blend src/dst (default SRCALPHA / INVSRCALPHA), alpha > 0 test when the source
 *        factor is SRCALPHA - as sw put(); 3D (Rnd3Vtx, NDC, GE depth 0..65535 bigger = nearer, q = 1/w): depth
 *        GEQUAL (ztest 2 = GREATER), atest 1/2/3, blend, fog; textures = the sw decoder's RGBA8, one gxv texture per
 *        raster (re-created when the decoded copy changes); the colour filter = full-screen DESTCOLOR passes; the
 *        radiosity is not drawn yet (returns 0 passes).
 *   sw: the software raster into its RGBA frame, shown with sceDisplay (hle_vita.c hle_plat_present), CPU only.
 * --frames DIR turns the render boundary on (hle_render.c), --frame-max 0 = no PNG files.
 * Every call comes from guest code (SceFiber contexts on the main thread) or the boot (the main thread itself).
 * New file, written for PS2RC-Vita. */
#define hle_raster_open sw_raster_open
#define hle_raster_set_screen sw_raster_set_screen
#define hle_raster_clear sw_raster_clear
#define hle_raster_tris sw_raster_tris
#define hle_raster_lines sw_raster_lines
#define hle_raster_frame_end sw_raster_frame_end
#define hle_raster_close sw_raster_close
#define hle_raster_texture_name sw_raster_texture_name
#define hle_raster_forget sw_raster_forget
#define hle_raster_tris3d sw_raster_tris3d
#define hle_raster_alpha_class sw_raster_alpha_class
#define hle_raster_is_open sw_raster_is_open
#define hle_raster_postfx_mul sw_raster_postfx_mul
#define hle_raster_postfx_radiosity sw_raster_postfx_radiosity
#include "hle_raster.c"
#undef hle_raster_open
#undef hle_raster_set_screen
#undef hle_raster_clear
#undef hle_raster_tris
#undef hle_raster_lines
#undef hle_raster_frame_end
#undef hle_raster_close
#undef hle_raster_texture_name
#undef hle_raster_forget
#undef hle_raster_tris3d
#undef hle_raster_alpha_class
#undef hle_raster_is_open
#undef hle_raster_postfx_mul
#undef hle_raster_postfx_radiosity
#include "gxv.h"
#ifndef VITA_GXV_DEV_GXP
/* the GXP programs are compiled on the player's Vita at the first start (gxv_shaders_rt.c) and cached;
   no compiled program is linked. vita_shaders is filled in hle_raster_open before gxv_init (w3d_be_vita.c uses it too). */
#include "gxv_shaders.h"
#include <psp2/kernel/processmgr.h>                         /* sceKernelExitProcess */
#ifndef VITA_ROOT                                           /* the data root (as hle_vita.c) */
#define VITA_ROOT "ux0:data/PS2RCC001/"
#endif
GxvShaderSet vita_shaders;
#define GXV_GXP_V (vita_shaders.vp)
#define GXV_GXP_F (vita_shaders.fp)
#define GXV_GXP_FO (vita_shaders.fo)
#endif

void hle_plat_present(const uint8_t *rgba, int w, int h);   /* hle_vita.c: sceDisplay (sw mode) */
extern int vita_present_every;
int vita_screen_gxv = 1;
int vita_gx_arena_mb = 16;                                   /* --gx-arena-mb: gxv vertex arena (v1.2.1: all 3 frames; v1.2.2+: per frame) */
void vita_w3d_shutdown(void) __attribute__((weak));
void vita_w3d_prof(double frames) __attribute__((weak));   /* w3d_be_vita.c (G3D builds) */        /* w3d_be_vita.c: gxv3d_shutdown before gxv_shutdown */                                     /* hle_vita.c --screen gxv|sw */
static int gx_on;                                            /* gxv initialised and in a frame */
int vita_shot_every = 300, vita_shot_max = 8;                /* hle_vita.c --shot-every N --shot-max N (gxv frames) */
static int shots;
/* profile: real time in gxv_draw, in gxv_frame_end (GPU idle wait + vsync) and in texture uploads */
static double t_draw, t_end, t_tex, t_mark;
static uint64_t n_draw_calls, n_flush_state, n_flush_full;
#define TNOW() hle_host_seconds()
__attribute__((weak)) double vita_t_w3d_draw, vita_t_w3d_tex;
int vita_msaa = 0;                                           /* hle_vita.c --msaa 0|2|4 (gxv v1.6 builds; 0 = v1.5) */
int vita_gxdbg = 0;                                          /* hle_vita.c --gxdbg N (GxvConfig.debug, measurement) */   /* w3d_be_vita.c (G3D builds) owns the real ones */
static void pb_flush(void);
/* every gxv draw / clear goes through the render-thread queue (gxq.c); direct when the queue is off */
#include "gxq.h"
#include "vita_sampler.h"
#include "vita_cpuload.h"
#include <psp2/ctrl.h>
#include <psp2/io/fcntl.h>                                  /* shots via sceIo */                                       /* the screenshot button combo */
typedef struct { int prim; unsigned n; GxvState st; GxvVert v[]; } QDraw;
static void x_draw(void *p) { QDraw *d = p; gxv_draw(d->prim, d->v, d->n, &d->st); }
static int q_draw(int prim, const GxvVert *v, unsigned n, const GxvState *st)
{
    if (!gxq_on()) return gxv_draw(prim, v, n, st);
    QDraw *d = gxq_alloc(x_draw, (uint32_t)(sizeof *d + n * sizeof(GxvVert)));
    d->prim = prim; d->n = n; d->st = *st;
    memcpy(d->v, v, n * sizeof(GxvVert));
    gxq_commit();
    return 0;
}
typedef struct { uint32_t rgba; int color, depth; float zv; } QClear;
static void x_clear(void *p) { QClear *c = p; gxv_clear(c->rgba, c->color, c->depth, c->zv); }
static int q_clear(uint32_t rgba, int color, int depth, float zv)
{
    if (!gxq_on()) return gxv_clear(rgba, color, depth, zv);
    QClear *c = gxq_alloc(x_clear, sizeof *c);
    c->rgba = rgba; c->color = color; c->depth = depth; c->zv = zv;
    gxq_commit();
    return 0;
}
static uint64_t gx_frames, gx_draws2d, gx_draws3d, gx_tex_made, gx_tex_fail, gx_skip;
static uint64_t gx_tex_retry_ok;                             /* textures made on a later try after a failure */

/* ------------------------------------------------------------------ textures: raster -> gxv handle */
#define GT_MAX 8192
static struct { uint32_t raster; const uint8_t *rgba; int w, h, handle; uint64_t fail_frame; } gt[GT_MAX];
static int gt_n;
static uint32_t gt_gen = 1;                                  /* bumped at every gxv texture destroy (vita_gx_tex cache) */
/* (measured: driving through the city 15-16 fps; the w3d hook's texture stage 1.3-1.5 -> 2.7-5.5 ms/frame and the
   handle cache hit rate ~90 % -> ~45 %): gt_gen and n_forget were global, so every texture destroyed or raster
   forgotten while the world streams (~1.4 per frame when driving) emptied all three texture caches (vita_gx_tex,
   alpha class, w3d memo) and each miss walked tex_get and gt[] linearly. HLE_TEX_RGEN=1 (default): a generation per
   raster (hash slot rg[], bumped when that raster's texture is destroyed or the raster is forgotten; gt_all only when
   everything is dropped), so only that raster's entries go stale; gt[] found through a hash index (gti) before the
   linear scan. HLE_TEX_QDESTROY=1 (default): a destroyed texture goes away on the render thread in queue order (after
   every draw queued before it) instead of the main core draining the queue (gxq_sync) for it. 0 / 0: as 074. */
#define RG_N 4096
static uint32_t rg[RG_N], gt_all = 1;
static int gti[RG_N];                                         /* gt[] index + 1 of the raster last seen in this slot */
static int rg_on = -1, qd_on = -1;
static uint64_t n_gt_destroy, n_gt_qdestroy, n_gt_idx_hit, n_gt_scan, n_forget_r, n_clears;
static uint64_t u_tget, u_gxtex, u_acls;                     /* texture misses: decode / GPU create + upload / alpha class (us) */
static inline unsigned rg_ix(uint32_t r) { return (r >> 4 ^ r >> 15) & (RG_N - 1); }
static void rg_init(void)
{
    const char *e = getenv("HLE_TEX_RGEN");
    rg_on = e && *e ? atoi(e) != 0 : 1;
    e = getenv("HLE_TEX_QDESTROY");
    qd_on = e && *e ? atoi(e) != 0 : 1;
    LOG("vita screen: HLE_TEX_RGEN=%d HLE_TEX_QDESTROY=%d (075: texture caches invalidated per raster; textures "
        "destroyed in queue order on the render thread)\n", rg_on, qd_on);
}
static uint32_t tgen(uint32_t raster)                         /* the generation an entry for this raster is valid in */
{
    if (rg_on < 0) rg_init();
    return rg_on ? gt_all + rg[rg_ix(raster)] : gt_gen;
}
typedef struct { int h; } QTexDel;
static void x_texdel(void *p) { gxv_tex_destroy(((QTexDel *)p)->h); }   /* render thread, gxq lock held */
static void gt_destroy(int h, uint32_t raster)               /* queued draws may still name it: drain first */
{
    if (rg_on < 0) rg_init();
    gt_gen++;
    rg[rg_ix(raster)]++;
    n_gt_destroy++;
    if (qd_on && gxq_on()) {                                  /* 075: after every draw already queued */
        QTexDel *q = gxq_alloc(x_texdel, sizeof *q);
        q->h = h;
        gxq_commit();
        n_gt_qdestroy++;
        return;
    }
    gxq_sync();
    gxq_lock();
    gxv_tex_destroy(h);
    gxq_unlock();
}
static uint64_t n_vc_hit, n_vc_miss;                         /* vita_gx_tex cache */
static int gx_texture(const Tex *t)
{
    int i;
    if (rg_on < 0) rg_init();
    unsigned gx = rg_ix(t->raster);
    i = gti[gx] - 1;                                          /* 075: the hash index first */
    if (rg_on && i >= 0 && i < gt_n && gt[i].raster == t->raster) n_gt_idx_hit++;
    else {
        n_gt_scan++;
        for (i = 0; i < gt_n; i++) if (gt[i].raster == t->raster) break;
    }
    if (i < gt_n) gti[gx] = i + 1;
    /* a texture that failed (no texture memory) is tried again once per frame, not kept untextured until its raster
       changes: memory freed meanwhile (destroyed or evicted textures) makes it on the next frame */
    if (i < gt_n && gt[i].rgba == t->rgba && gt[i].w == t->w && gt[i].h == t->h &&
        (gt[i].handle > 0 || gt[i].fail_frame == gx_frames + 1)) return gt[i].handle;
    int retry = i < gt_n && gt[i].handle <= 0 && gt[i].fail_frame;
    if (i < gt_n && gt[i].handle > 0) { pb_flush(); gt_destroy(gt[i].handle, gt[i].raster); }
    if (i == gt_n) {
        if (gt_n == GT_MAX) {                                  /* full: drop everything (as the sw cache does) */
            pb_flush();
            for (int k = 0; k < gt_n; k++) if (gt[k].handle > 0) gt_destroy(gt[k].handle, gt[k].raster);
            gt_n = i = 0;
            gt_all++;
            memset(gti, 0, sizeof gti);
        }
        gt_n++;
        gti[gx] = i + 1;
    }
    gt[i].raster = t->raster;
    gt[i].rgba = t->rgba;
    gt[i].w = t->w;
    gt[i].h = t->h;
    double tt0 = TNOW();
    gxq_lock();                                              /* gxv state: not while the render thread is in it */
    gt[i].handle = gxv_tex_create((unsigned)t->w, (unsigned)t->h);
    int urc = 0;
    if (gt[i].handle > 0) urc = gxv_tex_update(gt[i].handle, t->rgba, (unsigned)t->w * 4u);
    gxq_unlock();
    if (gt[i].handle <= 0 || urc < 0) {
        gx_tex_fail++;
        static int said;
        if (said++ < 3) {
            extern const char *vita_mem_line(void);
            LOG("vita screen: texture %08x %dx%d FAILED (create %d update %d, %llu made); %s\n", t->raster, t->w,
                t->h, gt[i].handle, urc, (unsigned long long)gx_tex_made, vita_mem_line());
        }
        if (gt[i].handle > 0) gt_destroy(gt[i].handle, gt[i].raster);
        gt[i].handle = 0;
        gt[i].fail_frame = gx_frames + 1;
        return 0;
    }
    gt[i].fail_frame = 0;
    if (retry) gx_tex_retry_ok++;
    gx_tex_made++;
    t_tex += TNOW() - tt0;
    return gt[i].handle;
}
/* measured: tex_get (linear scan of up to 4096 decoded rasters) + gx_texture (scan of the handle table) for EVERY
   triangle grew to hundreds of ms per frame as textures accumulated. Fast path: the last raster's Tex and handle,
   valid while that Tex entry still holds the same raster, is decoded (ok > 0), its pixel / palette words are
   unchanged (tex_get's own "moved" check) and its RGBA copy is the one the handle was made from. */
static uint32_t lt_raster;
static const Tex *lt_tex;
static const uint8_t *lt_rgba;
static int lt_handle;
static uint64_t n_tex_fast, n_tex_slow;
static const Tex *tex_fast(uint32_t raster, int *handle)
{
    if (!raster) { *handle = 0; return NULL; }
    const Tex *t = lt_tex;
    if (raster == lt_raster && lt_handle > 0 && t && t >= texs && t < texs + ntex && t->raster == raster && t->ok > 0 &&
        t->rgba == lt_rgba && t->pix == gw(raster + 0x04) && t->pal == gw(raster + 0x08) && t->opix == gw(raster + 0x24)) {
        n_tex_fast++;
        *handle = lt_handle;
        return t;
    }
    n_tex_slow++;
    t = tex_get(raster);
    *handle = t ? gx_texture(t) : 0;
    lt_raster = raster; lt_tex = t; lt_rgba = t ? t->rgba : NULL; lt_handle = *handle;
    return t;
}
static void gx_tex_drop(uint32_t raster)
{
    lt_tex = NULL;
    pb_flush();
    for (int i = 0; i < gt_n; i++)
        if (gt[i].raster == raster) {
            if (gt[i].handle > 0) gt_destroy(gt[i].handle, raster);
            gt[i] = gt[--gt_n];
            return;
        }
}

/* ------------------------------------------------------------------ helpers */
static uint32_t pack(float r, float g, float b, float a)
{
#define C8(x) ((uint32_t)((x) <= 0.0f ? 0 : (x) >= 255.0f ? 255 : (int)((x) + 0.5f)))
    return C8(r) | C8(g) << 8 | C8(b) << 16 | C8(a) << 24;
#undef C8
}
static uint8_t addr_map(int a) { return a == 2 ? GXV_ADDR_MIRROR : (a == 3 || a == 4) ? GXV_ADDR_CLAMP : GXV_ADDR_WRAP; }
static uint8_t filt_map(int f) { return f == 2 || f == 4 || f == 6; }
static void blend2d(GxvState *g, const RndState *st)
{
    int sb = st->src_blend ? st->src_blend : 5, db = st->dst_blend ? st->dst_blend : 6;
    g->blend = 1;
    g->src = (uint8_t)(sb >= 1 && sb <= 11 ? sb : GXV_BLEND_ONE);
    g->dst = (uint8_t)(db >= 1 && db <= 11 ? db : GXV_BLEND_ZERO);
    if (sb == 5) { g->atest = GXV_AT_GREATER; g->aref = 0; }  /* sw put(): src alpha <= 0 with SRCALPHA is dropped */
}

#define GXV_BATCH 3072                                       /* vertices per gxv_draw call (multiple of 6) */
static GxvVert gv[GXV_BATCH];


/* 3D batching: consecutive tris3d with the same GxvState go into one gxv_draw (the host GE model sends one
   triangle per call: ~10k calls per frame measured). Flushed on a state change, when full, and before any other
   operation (2D, clear, postfx, frame end, texture destroy) so the draw order stays the guest's. */
static GxvVert pb[GXV_BATCH];
static GxvState pb_st;
static int pb_n;
static void pb_flush(void)
{
    if (!pb_n) return;
    double t0 = TNOW();
    q_draw(GXV_TRIANGLES, pb, (unsigned)pb_n, &pb_st);
    t_draw += TNOW() - t0;
    n_draw_calls++;
    gx_draws3d++;
    n_tris += (uint64_t)pb_n / 3;
    pb_n = 0;
}

/* ------------------------------------------------------------------ the hle_raster_* interface */
int hle_raster_open(const char *dir, int every_n, int max_n)
{
    int r = sw_raster_open(dir, every_n, max_n);
    if (!r || !vita_screen_gxv) return r;
#ifndef VITA_GXV_DEV_GXP
    {                                                        /* compiled now (first start) or read from the cache */
        char e[200];
        unsigned ms = 0;
        int sr = gxv_shaders_get(&vita_shaders, VITA_ROOT "shaders", e, sizeof e);
        if (sr < 0) {
            LOG("vita screen: shaders failed %d: %s\n", sr, e);
            hle_plat_log_flush();
            gxv_shaders_fatal_screen(e, 0);
            sceKernelExitProcess(0);
        }
        int fc = gxv_shaders_from_cache(&ms);
        LOG("vita screen: shaders %s in %u ms\n", fc ? "read from the cache" : "compiled on this Vita", ms);
    }
#endif
    GxvConfig c = {(unsigned)scr_w, (unsigned)scr_h, GXV_GXP_V, GXV_GXP_F, (unsigned)vita_gx_arena_mb << 20, 0.0f};   /* 4 MB dropped draws (v1.2.1 ring) */
#ifdef VITA_GXV_V15
    c.fp_opaque_gxp = GXV_GXP_FO;                            /* atest ALWAYS draws -> no discard (measured 98 -> 34 ms) */
#endif
#ifdef VITA_GXV_V16
    extern int vita_msaa;
    c.msaa = (unsigned)vita_msaa;                            /* gxv v1.6 MSAA (against jaggies on the wires) */
#endif
    {
        extern int vita_gxdbg;                               /* --gxdbg N: GXV_DBG_* (2 = sceGxmFinish -> us_gpu, A/B) */
        c.debug = (unsigned)vita_gxdbg;
    }
    {   /* texture pools when memory runs short (gxv.h): HLE_VITA_TEXPOOL_MAX_MB caps all pools (test switch: a short
           run reaches the "pools full" path), HLE_VITA_TEX_FLOOR_MB keeps that much main memory free (0 / unset: off) */
        const char *e = getenv("HLE_VITA_TEXPOOL_MAX_MB");
        if (e && *e) c.tex_pool_max_bytes = (unsigned)atoi(e) << 20;
        e = getenv("HLE_VITA_TEX_FLOOR_MB");
        if (e && *e) c.tex_lpddr_floor_bytes = (unsigned)atoi(e) << 20;
        if (c.tex_pool_max_bytes || c.tex_lpddr_floor_bytes)
            LOG("vita screen: texture pools capped at %u MB, main memory floor %u MB\n", c.tex_pool_max_bytes >> 20,
                c.tex_lpddr_floor_bytes >> 20);
    }
    int rc = gxv_init(&c);
#ifdef VITA_GXV_V16
    if (rc < 0 && c.msaa) {                                  /* keep the game running: retry without MSAA */
        LOG("vita screen: gxv_init with msaa %u failed %d - retrying with msaa 0\n", c.msaa, rc);
        c.msaa = 0;
        rc = gxv_init(&c);
    }
    if (rc >= 0) {
        GxvStats ms;
        gxv_stats(&ms);
        LOG("vita screen: msaa asked %d, active %u samples, depth/stencil %u KB\n", vita_msaa, ms.msaa, ms.depth_bytes >> 10);
    }
#endif
    if (rc < 0) {
        LOG("vita screen: gxv_init %d - falling back to the software raster\n", rc);
        vita_screen_gxv = 0;
        return r;
    }
    rc = gxv_frame_begin();
    gx_on = rc >= 0;
    LOG("vita screen: gxv on (guest %dx%d), frame_begin %d\n", scr_w, scr_h, rc);
    if (gx_on && vita_gxq) LOG("vita screen: render thread %d (core 1)\n", gxq_start());
    return r;
}

void hle_raster_set_screen(int w, int h)
{
    if (gx_on && (w != scr_w || h != scr_h)) {
        static int said;
        if (!said++) LOG("vita screen: guest frame %dx%d differs from the gxv guest size %dx%d (kept)\n", w, h, scr_w, scr_h);
        return;
    }
    sw_raster_set_screen(w, h);
}

void hle_raster_clear(const uint8_t rgba[4], int mode)
{
    if (!gx_on) { sw_raster_clear(rgba, mode); return; }
    n_clears++;                                               /* 075: > 1 per frame = an off-screen camera clears the screen */
    w3d_defer_flush();
    pb_flush();
    q_clear((uint32_t)rgba[0] | (uint32_t)rgba[1] << 8 | (uint32_t)rgba[2] << 16 | (uint32_t)rgba[3] << 24,
              mode & 1, (mode & 2) != 0, 0.0f);
}

/* radar Z mask (as the PSP runtime's psp/hle_ge.c ge_zmask): the 2D path's GS depth comes through the
   side channel of the Vita copy of hle_render.c (vita/patch/hle_render.c). GE sense, as the whole depth buffer here
   (cleared to 0 = far, bigger = nearer, GEQUAL): the PSP zmap - order kept, the top 128 GS values distinct, / 65535 */
extern float hle_im2d_zv[];
extern int hle_im2d_has_z;
static float zmap2d(float z)
{
    if (!(z > 0.0f)) return 0.0f;
    if (z >= 16777215.0f) return 1.0f;
    if (z >= 16777088.0f) return (65408.0f + (z - 16777088.0f)) / 65535.0f;
    return z * (65407.0f / 16777088.0f) / 65535.0f;
}
static int vita_png_stream(const char *path, const uint8_t *rgba, int w, int h);   /* below */
/* (measured: SELECT+R froze the game for 12.4 s - camera_show 12350 ms: the PNG deflate + sceIo writes ran inside the
   frame end): the screenshot is read back on the main core as before (one 2 MB copy of the presented frame), then a
   low-priority thread on core 2 copies it, encodes and writes the PNG while the game runs. One shot at a time (a second
   SELECT+R while one is written is skipped and logged). HLE_SHOT_ASYNC=0: the old synchronous write. */
static volatile int shot_busy, shot_report, shot_res_ok;
static volatile uint64_t shot_res_us;
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/processmgr.h>
static int shot_on = -1;
static SceUID shot_th = -1, shot_sema = -1;
static uint8_t *shot_buf;
static char shot_path[1200];
static int shot_thread(SceSize argc, void *argp)
{
    (void)argc; (void)argp;
    for (;;) {
        if (sceKernelWaitSema(shot_sema, 1, NULL) < 0) return 0;
        uint64_t t0 = sceKernelGetProcessTimeWide();
        int ok = vita_png_stream(shot_path, shot_buf, 960, 544);   /* (no LOG here: the main core reports it) */
        shot_res_ok = ok;
        shot_res_us = sceKernelGetProcessTimeWide() - t0;
        __sync_synchronize();
        shot_report = 1;
        shot_busy = 0;
    }
}
static int shot_async(void)
{
    if (shot_on < 0) {
        const char *e = getenv("HLE_SHOT_ASYNC");
        shot_on = e && *e ? atoi(e) != 0 : 1;
        int st = 0;
        if (shot_on) {                                       /* no second 2 MB buffer (newlib heap full) */
            shot_sema = sceKernelCreateSema("ps2rc_shot", 0, 0, 1, NULL);
            shot_th = shot_sema >= 0 ?
                sceKernelCreateThread("ps2rc_shot", shot_thread, 0x10000100 + 20, 64 * 1024, 0, 0x40000 /* core 2 */, NULL) : -1;
            st = shot_th >= 0 ? sceKernelStartThread(shot_th, 0, NULL) : -1;
            if (shot_sema < 0 || shot_th < 0 || st < 0) shot_on = 0;
        }
        LOG("vita screen: HLE_SHOT_ASYNC=%d (072/073: screenshots written by a core-2 thread; sema %08x thread %08x start %08x)\n",
            shot_on, (unsigned)shot_sema, (unsigned)shot_th, (unsigned)st);
    }
    return shot_on;
}
static int shot_start(const char *path, const uint8_t *rgba)   /* 073: the thread reads the readback buffer itself */
{
    if (shot_busy || !rgba) return 0;
    shot_buf = (uint8_t *)rgba;
    snprintf(shot_path, sizeof shot_path, "%s", path);
    shot_busy = 1;
    __sync_synchronize();
    return sceKernelSignalSema(shot_sema, 1) >= 0 ? 1 : (shot_busy = 0);
}
static uint64_t n_zmask_draws;                               /* 2D draws with Z test or Z write (the radar mask) */
/* (pause-menu sprites as white squares): 2D draws without a raster (drawn untextured = their vertex colour) and
   draws whose raster has no PS2 texture data (skipped) - the first 48 distinct ones each (key: raster / size / colour)
   with their flip, screen box, vertex colour, blend and the game's texture raster render state. HLE_VITA_2DLOG=0 off. */
static int d2_on = -1, d2_n0, d2_n1;
static uint32_t d2_key0[48], d2_key1[48];
static uint64_t n_untex2d, n_skip2d;
/* SELECT+R also traces every 2D draw of the next 2 frames (up to 160): raster, texture size / name / decode
   state, 4 sampled texels, box, vertex colour, blend - the pause menu's white sprites */
static int tr2d_frames, tr2d_n;
static void tr2d(const RndVtx *v, int nverts, const RndState *st, const Tex *t, int th, const char *what)
{
    if (!tr2d_frames || tr2d_n >= 160 || nverts < 3) return;
    tr2d_n++;
    float x0 = v[0].x, x1 = v[0].x, y0 = v[0].y, y1 = v[0].y, u0 = v[0].u, u1 = v[0].u, v0 = v[0].v, v1 = v[0].v;
    for (int i = 1; i < nverts; i++) {
        if (v[i].x < x0) x0 = v[i].x; if (v[i].x > x1) x1 = v[i].x;
        if (v[i].y < y0) y0 = v[i].y; if (v[i].y > y1) y1 = v[i].y;
        if (v[i].u < u0) u0 = v[i].u; if (v[i].u > u1) u1 = v[i].u;
        if (v[i].v < v0) v0 = v[i].v; if (v[i].v > v1) v1 = v[i].v;
    }
    uint32_t smp[4] = {0, 0, 0, 0};
    if (t && t->rgba && t->w > 0 && t->h > 0)
        for (int i = 0; i < 4; i++) {
            int xx = t->w * (2 * i + 1) / 8, yy = t->h * (2 * i + 1) / 8;
            memcpy(&smp[i], t->rgba + 4u * ((uint32_t)yy * (uint32_t)t->w + (uint32_t)xx), 4);
        }
    uint32_t r = st->raster;
    LOG("vita 2D trace %s: flip %llu raster %08x %dx%d ok %d '%.32s' h %d texels %08x %08x %08x %08x | box %.0f,%.0f-%.0f,%.0f "
        "uv %.3f,%.3f-%.3f,%.3f colour %08x blend %d/%d%s", what, (unsigned long long)hle_render_flip_count(), r,
        t ? t->w : 0, t ? t->h : 0, t ? t->ok : 0, t ? t->name : "", th, smp[0], smp[1], smp[2], smp[3], x0, y0, x1, y1,
        u0, v0, u1, v1, pack(v[0].r, v[0].g, v[0].b, v[0].a), st->src_blend, st->dst_blend, "\n");
    if (r && r >= 0x1000u && r + 0x40u <= hle_ram_end && (!t || !t->ok))
        LOG("  raster %08x words: %08x %08x %08x %08x %08x %08x %08x %08x | %08x %08x\n", r, gw(r), gw(r + 4),
            gw(r + 8), gw(r + 0x0C), gw(r + 0x10), gw(r + 0x14), gw(r + 0x18), gw(r + 0x1C), gw(r + 0x20), gw(r + 0x24));
}
static void d2_note(int kind, const RndVtx *v, int nverts, const RndState *st)
{
    if (d2_on < 0) { const char *e = getenv("HLE_VITA_2DLOG"); d2_on = e && *e ? atoi(e) != 0 : 1; }
    if (kind) n_skip2d++; else n_untex2d++;
    if (!d2_on || nverts < 3) return;
    float x0 = v[0].x, x1 = v[0].x, y0 = v[0].y, y1 = v[0].y;
    for (int i = 1; i < nverts; i++) {
        if (v[i].x < x0) x0 = v[i].x; if (v[i].x > x1) x1 = v[i].x;
        if (v[i].y < y0) y0 = v[i].y; if (v[i].y > y1) y1 = v[i].y;
    }
    uint32_t col = pack(v[0].r, v[0].g, v[0].b, v[0].a);
    /* the key without the colour (full-screen fades took all 48 slots) */
    uint32_t key = st->raster * 2654435761u ^ (uint32_t)(x1 - x0) << 20 ^ (uint32_t)(y1 - y0) << 8;
    uint32_t *keys = kind ? d2_key1 : d2_key0;
    int *n = kind ? &d2_n1 : &d2_n0;
    for (int i = 0; i < *n; i++) if (keys[i] == key) return;
    if (*n >= 48) return;
    keys[(*n)++] = key;
    uint32_t r = st->raster;
    LOG("vita 2D %s: flip %llu raster %08x (rs %08x) %d verts box %.0f,%.0f-%.0f,%.0f colour %08x blend %d/%d "
        "filter %d%s\n", kind ? "SKIPPED (raster without PS2 texture data)" : "UNTEXTURED (no raster)",
        (unsigned long long)hle_render_flip_count(), r, hle_render_rs(RS_TEXTURERASTER), nverts, x0, y0, x1, y1, col,
        st->src_blend, st->dst_blend, st->filter, "");
    if (kind && r && r >= 0x1000u && r + 0x40u <= hle_ram_end)
        LOG("  raster %08x words: %08x %08x %08x %08x %08x %08x %08x %08x | %08x %08x\n", r, gw(r), gw(r + 4),
            gw(r + 8), gw(r + 0x0C), gw(r + 0x10), gw(r + 0x14), gw(r + 0x18), gw(r + 0x1C), gw(r + 0x20), gw(r + 0x24));
}

void hle_raster_tris(const RndVtx *v, int nverts, const RndState *st)
{
    if (!gx_on) { sw_raster_tris(v, nverts, st); return; }
    w3d_defer_flush();
    pb_flush();
    int th;
    const Tex *t = tex_fast(st->raster, &th);
    tr2d(v, nverts, st, t, th, st->raster && !t ? "SKIP" : !st->raster ? "UNTEX" : !th ? "NOHANDLE" : "TEX");
    if (st->raster && !t) { d2_note(1, v, nverts, st); n_skipped += (uint64_t)nverts / 3; gx_skip++; return; }
    if (!st->raster) d2_note(0, v, nverts, st);
    GxvState g;
    memset(&g, 0, sizeof g);
    g.tex = th;
    if (t && !g.tex) { gx_skip++; return; }
    g.linear = filt_map(st->filter);
    g.addr_u = addr_map(st->addr_u);
    g.addr_v = addr_map(st->addr_v);
    blend2d(&g, st);
    g.space = GXV_SPACE_GUEST;
    g.color_write = 1;
    int zt = hle_im2d_has_z && hle_render_rs(RS_ZTESTENABLE), zw = hle_im2d_has_z && hle_render_rs(RS_ZWRITEENABLE);
    g.zfunc = zt ? GXV_Z_GEQUAL : GXV_Z_OFF;                 /* OFF + zwrite = a Z-only draw (GXM writes with ALWAYS) */
    g.zwrite = (uint8_t)zw;
    if (zt || zw) n_zmask_draws++;
    for (int i = 0; i + 2 < nverts;) {
        int k = 0;
        for (; i + 2 < nverts && k + 3 <= GXV_BATCH; i += 3)
            for (int j = 0; j < 3; j++, k++) {
                const RndVtx *a = &v[i + j];
                float z = (zt || zw) ? zmap2d(hle_im2d_zv[i + j]) : 0.0f;   /* v == tv of hle_render.c: same index */
                gv[k] = (GxvVert){a->x, a->y, z, 1.0f, pack(a->r, a->g, a->b, a->a), a->u, a->v, 1.0f};
            }
        if (k) { double t0 = TNOW(); q_draw(GXV_TRIANGLES, gv, (unsigned)k, &g); t_draw += TNOW() - t0; n_draw_calls++;
                 gx_draws2d++; n_tris += (uint64_t)k / 3; }
    }
}

void hle_raster_lines(const RndVtx *v, int nverts, const RndState *st)
{
    if (!gx_on) { sw_raster_lines(v, nverts, st); return; }
    w3d_defer_flush();
    pb_flush();
    GxvState g;
    memset(&g, 0, sizeof g);
    blend2d(&g, st);
    g.space = GXV_SPACE_GUEST;
    g.color_write = 1;
    int n = nverts & ~1;
    for (int i = 0; i < n;) {
        int k = 0;
        for (; i < n && k < GXV_BATCH; i++, k++)
            gv[k] = (GxvVert){v[i].x + 0.5f, v[i].y + 0.5f, 0.0f, 1.0f, pack(v[i].r, v[i].g, v[i].b, v[i].a), 0, 0, 1.0f};
        if (k) { q_draw(GXV_LINES, gv, (unsigned)k, &g); gx_draws2d++; n_lines += (uint64_t)k / 2; }
    }
}

/* 075 (parity item 2, shadows of peds / cars): the 3D triangles skipped for want of PS2 texture data - the real-time
   shadows are drawn by render buffers 8/9 with the raster the game rendered the shadow into (a parallel camera whose
   VU1 packets are not drawn here). The first 24 such rasters are logged (size words +0x0C / +0x10, the words +0x14..+0x20,
   blend, z), and per window the skipped triangles and rasters ("vita prof shadow075"). */
static uint64_t n_sk3, n_sk3_r;
static uint32_t sk3_seen[24];
static void sk3_note(uint32_t r, int nverts, const Rnd3State *st)
{
    for (int i = 0; i < 24; i++) {
        if (sk3_seen[i] == r) return;
        if (!sk3_seen[i]) {
            sk3_seen[i] = r;
            n_sk3_r++;
            LOG("vita shadow075: 3D tris skipped (no PS2 data) raster %08x %ux%u words %08x %08x %08x %08x; %d verts, "
                "blend %d %d/%d, z test/write %d/%d, flip %llu\n", r, gw(r + 0x0C), gw(r + 0x10), gw(r + 0x14), gw(r + 0x18),
                gw(r + 0x1C), gw(r + 0x20), nverts, st->blend, st->s.src_blend, st->s.dst_blend, st->ztest, st->zwrite,
                (unsigned long long)gx_frames);
            return;
        }
    }
}
void hle_raster_tris3d(const Rnd3Vtx *v, int nverts, const Rnd3State *st)
{
    if (!gx_on) { sw_raster_tris3d(v, nverts, st); return; }
    w3d_defer_flush();
    int th;
    const Tex *t = tex_fast(st->s.raster, &th);
    if (st->s.raster && !t) {
        n_skipped += (uint64_t)nverts / 3; gx_skip++;
        n_sk3 += (uint64_t)nverts / 3;
        sk3_note(st->s.raster, nverts, st);                   /* 075: shadow diagnostics */
        return;
    }
    GxvState g;
    memset(&g, 0, sizeof g);
    g.tex = th;
    if (t && !g.tex) { gx_skip++; return; }
    g.linear = filt_map(st->s.filter);
    g.addr_u = addr_map(st->s.addr_u);
    g.addr_v = addr_map(st->s.addr_v);
    if (st->blend) {
        int sb = st->s.src_blend, db = st->s.dst_blend;
        g.blend = 1;
        g.src = (uint8_t)(sb >= 1 && sb <= 11 ? sb : GXV_BLEND_ONE);
        g.dst = (uint8_t)(db >= 1 && db <= 11 ? db : GXV_BLEND_ZERO);
    }
    switch (st->atest) {
    case 1: g.atest = GXV_AT_GREATER; g.aref = 0; break;
    case 2: g.atest = GXV_AT_GEQUAL; g.aref = 128; break;
    case 3: g.atest = GXV_AT_INTERVAL; g.alo = 1; g.ahi = 127; break;
    default: g.atest = GXV_AT_ALWAYS; break;
    }
    g.zfunc = st->ztest == 2 ? GXV_Z_GREATER : st->ztest ? GXV_Z_GEQUAL : GXV_Z_OFF;
    g.zwrite = (uint8_t)(st->zwrite != 0);
    g.space = GXV_SPACE_NDC;
    g.color_write = 1;
    g.fog_rgba = st->fog_color;
    g.fog = 1;                                               /* per-vertex factor; 1 = no fog: one state for both */
    if (pb_n && memcmp(&g, &pb_st, sizeof g) != 0) { pb_flush(); n_flush_state++; }
    pb_st = g;
    for (int i = 0; i + 2 < nverts; i += 3) {
        if (!(v[i].q > 0.0f) || !(v[i + 1].q > 0.0f) || !(v[i + 2].q > 0.0f)) continue;   /* sw: qs > 0 */
        if (pb_n + 3 > GXV_BATCH) { pb_flush(); n_flush_full++; }
        for (int j = 0; j < 3; j++) {
            const Rnd3Vtx *a = &v[i + j];
            pb[pb_n++] = (GxvVert){a->x, a->y, a->z / 65535.0f, 1.0f / a->q, pack(a->r, a->g, a->b, a->a), a->u, a->v,
                                   a->fog};
        }
    }
}

/* ------------------------------------------------------------------ fps counter (as the PSP build's: "xx.x FPS yy ms"
   top-left, flips per 0.5 s of real time; toggled by L+R+SELECT in hle_vita.c, --show-fps 0|1). Own 5x7 font. */
int vita_show_fps = 0;                            /* off by default, SELECT+L toggles it */
static const uint8_t font57[][7] = {              /* rows, 5 bits (bit 4 = left) */
    {14, 17, 19, 21, 25, 17, 14}, {4, 12, 4, 4, 4, 4, 14}, {14, 17, 1, 2, 4, 8, 31}, {31, 2, 4, 2, 1, 17, 14},
    {2, 6, 10, 18, 31, 2, 2}, {31, 16, 30, 1, 1, 17, 14}, {6, 8, 16, 30, 17, 17, 14}, {31, 1, 2, 4, 8, 8, 8},
    {14, 17, 17, 14, 17, 17, 14}, {14, 17, 17, 15, 1, 2, 12},          /* 0-9 */
    {0, 0, 0, 0, 0, 12, 12},                                            /* 10 '.' */
    {31, 16, 16, 30, 16, 16, 16}, {30, 17, 17, 30, 16, 16, 16},         /* 11 F, 12 P */
    {15, 16, 16, 14, 1, 1, 30}, {0, 0, 26, 21, 21, 17, 17}, {0, 0, 14, 16, 14, 1, 30},   /* 13 S, 14 m, 15 s */
};
static int glyph(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    switch (c) { case '.': return 10; case 'F': return 11; case 'P': return 12; case 'S': return 13;
                 case 'm': return 14; case 's': return 15; default: return -1; }
}
static char fps_txt[40];
static uint64_t fps_t0, fps_f0;
static void fps_overlay(uint64_t flip)
{
    if (!vita_show_fps) { fps_t0 = 0; fps_txt[0] = 0; return; }
    uint64_t now = (uint64_t)(hle_host_seconds() * 1e6);
    if (!fps_t0) { fps_t0 = now; fps_f0 = flip; }
    else if (now - fps_t0 >= 500000u) {
        uint64_t n = flip - fps_f0, dt = now - fps_t0;
        snprintf(fps_txt, sizeof fps_txt, "%4.1f FPS %3.0f ms", (double)n * 1e6 / (double)dt,
                 n ? (double)dt / 1000.0 / (double)n : 0.0);
        fps_t0 = now;
        fps_f0 = flip;
    }
    int len = (int)strlen(fps_txt);
    if (!len) return;
    static GxvVert q[6 * (1 + 40 * 35)];
    int k = 0;
    const float S = 2.0f, X0 = 4.0f, Y0 = 4.0f;              /* 2x2 guest pixels per font dot */
#define QUAD(x0, y0, x1, y1, col) do { \
        q[k++] = (GxvVert){x0, y0, 0, 1, col, 0, 0, 1}; q[k++] = (GxvVert){x1, y0, 0, 1, col, 0, 0, 1}; \
        q[k++] = (GxvVert){x0, y1, 0, 1, col, 0, 0, 1}; q[k++] = (GxvVert){x1, y0, 0, 1, col, 0, 0, 1}; \
        q[k++] = (GxvVert){x1, y1, 0, 1, col, 0, 0, 1}; q[k++] = (GxvVert){x0, y1, 0, 1, col, 0, 0, 1}; } while (0)
    QUAD(X0 - 3, Y0 - 3, X0 + len * 6 * S + 1, Y0 + 7 * S + 3, 0xA0000000u);   /* dark backdrop */
    for (int i = 0; i < len; i++) {
        int g = glyph(fps_txt[i]);
        if (g < 0) continue;
        for (int r = 0; r < 7; r++)
            for (int c = 0; c < 5; c++)
                if (font57[g][r] >> (4 - c) & 1) {
                    float x = X0 + (i * 6 + c) * S, y = Y0 + r * S;
                    QUAD(x, y, x + S, y + S, 0xFF40FF40u);              /* green */
                }
    }
#undef QUAD
    GxvState g;
    memset(&g, 0, sizeof g);
    g.blend = 1;
    g.src = GXV_BLEND_SRCALPHA;
    g.dst = GXV_BLEND_INVSRCALPHA;
    g.space = GXV_SPACE_GUEST;
    g.color_write = 1;
    q_draw(GXV_TRIANGLES, q, (unsigned)k, &g);
}

int hle_raster_frame_end(uint64_t flip, const char *tag)
{
    if (!gx_on) {
        int r = sw_raster_frame_end(flip, tag);
        if (opened && (vita_present_every <= 1 || flip % (uint64_t)vita_present_every == 0))
            hle_plat_present(fb, scr_w, scr_h);
        return r;
    }
    w3d_defer_flush();
    pb_flush();
    fps_overlay(flip);
    double te0 = TNOW();
    gxq_sync();                                              /* frame end = sync point */
    int rc = gxv_frame_end();
    t_end += TNOW() - te0;
    static unsigned pk_last, pk_max;                         /* peak vertices per frame (vertex arena sizing) */
    {
        GxvStats ps;
        gxv_stats(&ps);
        unsigned dv = ps.verts - pk_last;
        pk_last = ps.verts;
        if (dv > pk_max) pk_max = dv;
    }
    /* the slowest frame of each window, split into this file's host parts (w3d draws / w3d texture lookups =
       w3d_be_vita.c, gxv_draw, texture creation, frame_end) and the rest (= guest code + HLE) */
    static double wf_last, wf_w3d, wf_wtex, wf_draw, wf_tex, wf_end;
    static double sf_ms, sf_w3d, sf_wtex, sf_draw, sf_tex, sf_end;
    {
        double now = TNOW();
        double ms = wf_last > 0 ? (now - wf_last) * 1000.0 : 0;
        if (ms > sf_ms) {
            sf_ms = ms;
            sf_w3d = (vita_t_w3d_draw - wf_w3d) * 1000.0; sf_wtex = (vita_t_w3d_tex - wf_wtex) * 1000.0;
            sf_draw = (t_draw - wf_draw) * 1000.0; sf_tex = (t_tex - wf_tex) * 1000.0; sf_end = (t_end - wf_end) * 1000.0;
        }
        wf_last = now; wf_w3d = vita_t_w3d_draw; wf_wtex = vita_t_w3d_tex; wf_draw = t_draw; wf_tex = t_tex; wf_end = t_end;
    }
    {   /* profile line every 64 frames: per-frame averages since the last line */
        static uint64_t f0, c0, s0, u0;
        static double d0, e0, x0, m0;
        static double w0, wt0;
        if (gx_frames % 64 == 63) {
            {
                double n_ = (double)(gx_frames + 1 - f0);
                if (f0 || gx_frames > 64)
                    LOG("vita prof host: w3d draws %.2f ms, w3d texture lookups %.2f ms per frame; slowest frame %.1f ms = "
                        "w3d draws %.1f + w3d tex %.1f + gxv_draw %.1f + tex create %.1f + frame_end %.1f + rest %.1f; "
                        "2D Z-mask draws %llu\n",
                        (vita_t_w3d_draw - w0) * 1000.0 / n_, (vita_t_w3d_tex - wt0) * 1000.0 / n_, sf_ms, sf_w3d, sf_wtex,
                        sf_draw, sf_tex, sf_end, sf_ms - sf_w3d - sf_wtex - sf_draw - sf_tex - sf_end,
                        (unsigned long long)n_zmask_draws);
                w0 = vita_t_w3d_draw; wt0 = vita_t_w3d_tex; sf_ms = 0;
                if (gxq_on() && (f0 || gx_frames > 64)) LOG("vita prof gxq: %s\n", gxq_stats_line(n_));
            }
            double now = TNOW(), n = (double)(gx_frames + 1 - f0);
            if (f0 || gx_frames > 64)
                LOG("vita prof: %.0f frames, %.1f ms/frame real; gxv_draw %.2f ms (%.0f calls), frame_end %.2f ms, "
                    "tex %.2f ms; flushes state %.0f full %.0f per frame\n", n, (now - m0) * 1000.0 / n,
                    (t_draw - d0) * 1000.0 / n, (double)(n_draw_calls - c0) / n, (t_end - e0) * 1000.0 / n,
                    (t_tex - x0) * 1000.0 / n, (double)(n_flush_state - s0) / n, (double)(n_flush_full - u0) / n);
            {   /* gxv v1.2.1 internals: real sceGxmDraw calls and gxv's own microsecond counters, per frame */
                static GxvStats p;
                GxvStats s;
                gxv_stats(&s);
                if (f0 || gx_frames > 64)
                    LOG("vita prof gxv: peak %u verts/frame, dropped +%u; sceGxmDraw %.1f, in gxv_draw %.2f ms, flush %.2f ms, "
                        "GPU wait %.2f ms, tex %.2f ms per frame\n", pk_max, s.dropped_draws - p.dropped_draws,
                        (double)(s.gxm_draws - p.gxm_draws) / n, (double)(s.us_draw - p.us_draw) / n / 1000.0,
                        (double)(s.us_flush - p.us_flush) / n / 1000.0, (double)(s.us_wait - p.us_wait) / n / 1000.0,
                        (double)(s.us_tex - p.us_tex) / n / 1000.0);
#ifdef VITA_GXV_V14
                if (f0 || gx_frames > 64)   /* gxv v1.4 texture pools: CDRAM first, LPDDR when CDRAM is full */
                    LOG("vita prof tex: live %u, %u KB used, %u pools (cdram %u KB lpddr %u KB); first fail rc %d at frame %u, "
                        "fails %u, pools refused %u, updates that waited for the GPU %u; "
                        "displayqueue %.2f ms/frame, vblanks/flip %.2f\n",
                        s.tex_live, s.tex_bytes >> 10, s.tex_pools, s.tex_pool_cdram >> 10, s.tex_pool_lpddr >> 10,
                        s.first_tex_fail_rc, s.first_tex_fail_frame, s.tex_fails, s.tex_pool_refused, s.tex_update_waits, (double)(s.us_dq - p.us_dq) / n / 1000.0,
                        s.flips > p.flips ? (double)(s.vblanks - p.vblanks) / (s.flips - p.flips) : 0.0);
                if (f0 || gx_frames > 64)   /* gxv v1.3 frame timers, each on its own (on request of the device layer) */
                    LOG("vita prof gxv timers: begin %.2f end %.2f dq %.2f gpu %.2f cb %.2f ms/frame; flips +%u vblanks +%u; "
                        "last_error %d\n", (double)(s.us_begin - p.us_begin) / n / 1000.0,
                        (double)(s.us_end - p.us_end) / n / 1000.0, (double)(s.us_dq - p.us_dq) / n / 1000.0,
                        (double)(s.us_gpu - p.us_gpu) / n / 1000.0, (double)(s.us_cb - p.us_cb) / n / 1000.0,
                        s.flips - p.flips, s.vblanks - p.vblanks, s.last_error);
#ifdef VITA_GXV_V15
                if (f0 || gx_frames > 64)
                    LOG("vita prof gxv fp: discard %.1f opaque %.1f state applications/frame; parameter buffer %u KB\n",
                        (double)(s.fp_discard_draws - p.fp_discard_draws) / n,
                        (double)(s.fp_opaque_draws - p.fp_opaque_draws) / n, s.param_buffer_bytes >> 10);
#endif
#endif
                p = s;
                pk_max = 0;
                if (vita_w3d_prof) vita_w3d_prof(f0 || gx_frames > 64 ? n : 0.0);
                vita_sampler_tick();                 /* the sampler's ~10 s window */
                vita_cpuload_tick();                 /* CPU load report window */
                hle_plat_log_flush();                /* the 64 KB log buffer out every ~64 frames (HOME kills) */
                {
                    extern const char *vita_mem_line(void);
                    LOG("vita prof mem: %s; tex made %llu failed %llu (made on a retry %llu); w3d tex cache hit %llu miss %llu\n",
                        vita_mem_line(), (unsigned long long)gx_tex_made, (unsigned long long)gx_tex_fail,
                        (unsigned long long)gx_tex_retry_ok, (unsigned long long)n_vc_hit, (unsigned long long)n_vc_miss);
                    static uint64_t q0[9];
                    double nf = (double)(gx_frames + 1 - f0);
                    if (nf < 1) nf = 1;
                    LOG("vita prof tex075: per frame %.2f destroyed (%.2f queued), %.2f rasters forgotten, gt index hits %.1f, "
                        "gt scans %.1f; handle cache %.1f hits %.1f misses; in all %llu destroyed\n",
                        (double)(n_gt_destroy - q0[0]) / nf, (double)(n_gt_qdestroy - q0[1]) / nf, (double)(n_forget_r - q0[2]) / nf,
                        (double)(n_gt_idx_hit - q0[3]) / nf, (double)(n_gt_scan - q0[4]) / nf, (double)(n_vc_hit - q0[5]) / nf,
                        (double)(n_vc_miss - q0[6]) / nf, (unsigned long long)n_gt_destroy);
                    LOG("vita prof shadow075: per frame %.2f clears, %.1f 3D tris skipped (no PS2 data); %llu skipped rasters seen\n",
                        (double)(n_clears - q0[7]) / nf, (double)(n_sk3 - q0[8]) / nf, (unsigned long long)n_sk3_r);
                    q0[0] = n_gt_destroy; q0[1] = n_gt_qdestroy; q0[2] = n_forget_r; q0[3] = n_gt_idx_hit; q0[4] = n_gt_scan;
                    q0[5] = n_vc_hit; q0[6] = n_vc_miss; q0[7] = n_clears; q0[8] = n_sk3;
                    static uint64_t q1[3];
                    LOG("vita prof tex080: per frame %.2f ms alpha class misses (decode of new textures), %.2f ms texture "
                        "lookup misses (decode), %.2f ms GPU texture create + upload\n", (double)(u_acls - q1[0]) / 1e3 / nf,
                        (double)(u_tget - q1[1]) / 1e3 / nf, (double)(u_gxtex - q1[2]) / 1e3 / nf);
                    q1[0] = u_acls; q1[1] = u_tget; q1[2] = u_gxtex;
                }
            }
            hle_plat_log_flush();                            /* HOME ends the process without the final report */
            f0 = gx_frames + 1; c0 = n_draw_calls; s0 = n_flush_state; u0 = n_flush_full;
            d0 = t_draw; e0 = t_end; x0 = t_tex; m0 = now;
        }
    }
    gx_frames++;
    if (gx_frames <= 3 || (gx_frames & 255) == 0) {
        GxvStats s;
        gxv_stats(&s);
        LOG("vita screen: gxv frame %llu (flip %llu, vtime %.3f s, host %.1f s) rc %d: draws %u verts %u dropped %u "
            "tex %u err %d; 2D %llu 3D %llu batches, tex made %llu failed %llu, skipped %llu\n",
            (unsigned long long)gx_frames, (unsigned long long)flip, (double)hle_vtime / EE_HZ, hle_host_seconds(), rc,
            s.draws, s.verts, s.dropped_draws, s.tex_live, s.last_error, (unsigned long long)gx_draws2d,
            (unsigned long long)gx_draws3d, (unsigned long long)gx_tex_made, (unsigned long long)gx_tex_fail,
            (unsigned long long)gx_skip);
    }
    if (shot_report) {                                       /* 072: the shot thread finished one */
        shot_report = 0;
        LOG("vita screen: shot %s %s by the shot thread in %.1f s\n", shot_path, shot_res_ok ? "written" : "FAILED",
            (double)shot_res_us / 1e6);
    }
    /* SELECT + R (edge) = a screenshot now (up to 24, besides --shot-every / --shot-max) */
    static int combo_prev, combo_shots;
    int combo_now = 0;
    {
        SceCtrlData cd;
        memset(&cd, 0, sizeof cd);
        if (sceCtrlPeekBufferPositive(0, &cd, 1) > 0)
            combo_now = (cd.buttons & (SCE_CTRL_SELECT | SCE_CTRL_RTRIGGER)) == (SCE_CTRL_SELECT | SCE_CTRL_RTRIGGER);
    }
    int combo_shot = combo_now && !combo_prev && combo_shots < 24;
    combo_prev = combo_now;
    if (tr2d_frames > 0) tr2d_frames--;
    if (combo_shot) {
        combo_shots++;
        tr2d_frames = 2;                                     /* the next 2 frames' 2D draws (tr2d) */
        tr2d_n = 0;
        LOG("vita screen: SELECT+R screenshot %d; 2D so far: %llu untextured draws, %llu skipped (no PS2 data)\n",
            combo_shots, (unsigned long long)n_untex2d, (unsigned long long)n_skip2d);
    }
    if (combo_shot || (vita_shot_every > 0 && shots < vita_shot_max && gx_frames % (uint64_t)vita_shot_every == 0)) {
        static uint8_t *rb;                                  /* screenshot of the presented frame (960x544) */
        if (!rb) rb = malloc(960u * 544u * 4u);
        if (0) {}
        else if (shot_async() && shot_busy) {
            LOG("vita screen: shot skipped - the previous one is still being written (flip %llu)\n",
                (unsigned long long)flip);
        } else if (rb && gxv_readback(rb) >= 0) {
            char p[1200];
            snprintf(p, sizeof p, "%s/shot_%06llu.png", out_dir, (unsigned long long)gx_frames);
            if (shot_async() && shot_start(p, rb)) {        /* 072: encoded + written by the shot thread */
                shots++;
                LOG("vita screen: shot %s queued (flip %llu, vtime %.3f s)\n", p, (unsigned long long)flip,
                    (double)hle_vtime / EE_HZ);
            } else {
                int ok = vita_png_stream(p, rb, 960, 544);   /* small-heap PNG */
                shots += ok;
                LOG("vita screen: shot %s %s (flip %llu, vtime %.3f s)\n", p, ok ? "written" : "FAILED",
                    (unsigned long long)flip, (double)hle_vtime / EE_HZ);
                hle_plat_log_flush();
            }
        }
    }
    gxv_frame_begin();
    return 0;
}

/* the screenshot as a streamed PNG - deflate with a 512-byte window and 16 KB output chunks (one IDAT chunk
   each), one row at a time: a few KB of heap instead of write_png_img's ~3 MB (measured: newlib had ~1 MB left, every
   SELECT+R shot "FAILED") */
static void vpng_be32(uint8_t *o, uint32_t v) { o[0] = (uint8_t)(v >> 24); o[1] = (uint8_t)(v >> 16); o[2] = (uint8_t)(v >> 8); o[3] = (uint8_t)v; }
/* fopen kept failing (every SELECT+R shot "FAILED" with the small-heap writer too): sceIo directly, and the
   failing step + its code in the log */
static int vpng_w(SceUID f, const void *d, uint32_t n) { return n == 0 || sceIoWrite(f, d, n) == (int)n; }
static int vpng_chunk(SceUID f, const char *type, const uint8_t *d, uint32_t n)
{
    uint8_t h[8];
    vpng_be32(h, n);
    memcpy(h + 4, type, 4);
    uLong crc = crc32(0L, h + 4, 4);
    if (n) crc = crc32(crc, d, n);
    uint8_t c[4];
    vpng_be32(c, (uint32_t)crc);
    return vpng_w(f, h, 8) && vpng_w(f, d, n) && vpng_w(f, c, 4);
}
static int vita_png_stream(const char *path, const uint8_t *rgba, int w, int h)
{
    static uint8_t row[1 + 960 * 3], outb[8 + 262144 + 4];   /* 075: 256 KB IDAT chunks, one sceIoWrite each */
    uint8_t *out = outb + 8;
    enum { OUTN = 262144 };
    if (w > 960) return 0;
    SceUID f = sceIoOpen(path, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
    if (f < 0) { int hle_plat_open_count(void); LOG("vita screen: shot sceIoOpen %s failed %08x (%d disc files open)\n", path, (unsigned)f, hle_plat_open_count()); return 0; }
    static const uint8_t sig[8] = {0x89, 'P', 'N', 'G', 13, 10, 26, 10};
    uint8_t ih[13];
    vpng_be32(ih, (uint32_t)w); vpng_be32(ih + 4, (uint32_t)h);
    ih[8] = 8; ih[9] = 2; ih[10] = 0; ih[11] = 0; ih[12] = 0;
    int ok = vpng_w(f, sig, 8) && vpng_chunk(f, "IHDR", ih, 13);
    z_stream zs;
    memset(&zs, 0, sizeof zs);
    int zr = ok ? deflateInit2(&zs, 0, Z_DEFLATED, 9, 1, Z_DEFAULT_STRATEGY) : -99;   /* level 0 (stored) - level 1 took > 17 s on core 2 */
    if (zr != Z_OK) { LOG("vita screen: shot deflateInit2 %d (header ok %d)\n", zr, ok); ok = 0; }
    for (int y = 0; ok && y <= h; y++) {
        int fin = y == h;
        if (!fin) {
            row[0] = 0;
            for (int x = 0; x < w; x++) memcpy(row + 1 + 3 * x, rgba + ((size_t)y * (size_t)w + (size_t)x) * 4u, 3);
            zs.next_in = row; zs.avail_in = (uInt)(1 + 3 * w);
        }
        do {
            zs.next_out = out; zs.avail_out = OUTN;
            int r = deflate(&zs, fin ? Z_FINISH : Z_NO_FLUSH);
            if (r == Z_STREAM_ERROR) { ok = 0; break; }
            uint32_t n = (uint32_t)(OUTN - zs.avail_out);
            if (n) {                                          /* 075: length, type, data, crc in one write */
                vpng_be32(outb, n);
                memcpy(outb + 4, "IDAT", 4);
                uLong crc = crc32(crc32(0L, outb + 4, 4), out, n);
                vpng_be32(out + n, (uint32_t)crc);
                if (!vpng_w(f, outb, 8 + n + 4)) { ok = 0; break; }
            }
        } while (zs.avail_out == 0);
    }
    deflateEnd(&zs);
    ok = ok && vpng_chunk(f, "IEND", NULL, 0);
    if (!ok) LOG("vita screen: shot write failed (%s)\n", path);
    return (sceIoClose(f) >= 0) && ok;
}

void hle_raster_close(void)
{
    vita_sampler_final();
    vita_cpuload_final();
    if (gx_on) {
        pb_flush();
        GxvStats s;
        gxv_stats(&s);
        LOG("vita screen: gxv closed after %llu frames (stats frames %u, dropped %u, err %d)\n",
            (unsigned long long)gx_frames, s.frames, s.dropped_draws, s.last_error);
        gx_on = 0;
        gxq_stop();                                          /* pending draws first, then gxv3d / gxv go away */
        if (vita_w3d_shutdown) vita_w3d_shutdown();
        gxv_shutdown();
    }
    sw_raster_close();
}

void hle_raster_texture_name(uint32_t raster, const char *name) { lt_tex = NULL; sw_raster_texture_name(raster, name); }
static uint32_t n_forget;                                    /* 066: w3d_be_vita.c texture memo */
void hle_raster_forget(uint32_t raster)
{
    n_forget++; lt_tex = NULL;
    if (rg_on < 0) rg_init();
    rg[rg_ix(raster)]++; n_forget_r++;                        /* 075: only this raster's cache entries go stale */
    if (gx_on) gx_tex_drop(raster);
    sw_raster_forget(raster);
}
uint32_t vita_gx_tex_gen(void) { return gt_gen + n_forget; }   /* changes when a texture / raster goes away */
/* 075: the generation of one raster (HLE_TEX_RGEN=0: the global one, as 074) */
uint32_t vita_gx_tex_gen_r(uint32_t raster) { if (rg_on < 0) rg_init(); return rg_on ? tgen(raster) : gt_gen + n_forget; }
/* the alpha class of a raster cached per texture - the w3d texture bind asked it for EVERY mesh and
   sw_raster_alpha_class found the Tex (tex_get) and re-scanned its 256 CLUT entries, or every pixel of a true-colour
   texture, each time (measured: the hook's "texture" stage 4.6-6.1 ms/frame; vita_gx_tex itself 0.4-0.9). Direct-mapped
   cache validated like vita_gx_tex (the raster's pixel / palette / original-pixel words and gt_gen). HLE_ACLASS_CACHE=0:
   off. */
#define AC_N 2048
static struct { uint32_t raster, pix, pal, opix, gen; int cls; } ac[AC_N];
static int ac_on = -1;
static uint64_t n_ac_hit, n_ac_miss;
int hle_raster_alpha_class(uint32_t raster)
{
    if (ac_on < 0) {
        const char *e = getenv("HLE_ACLASS_CACHE");
        ac_on = e && *e ? atoi(e) != 0 : 1;
        LOG("vita screen: HLE_ACLASS_CACHE=%d\n", ac_on);
    }
    if (!ac_on || !raster) return sw_raster_alpha_class(raster);
    unsigned ix = (raster >> 4 ^ raster >> 15) & (AC_N - 1);
    uint32_t pix = gw(raster + 0x04), pal = gw(raster + 0x08), opix = gw(raster + 0x24);
    if (ac[ix].raster == raster && ac[ix].gen == tgen(raster) && ac[ix].pix == pix && ac[ix].pal == pal && ac[ix].opix == opix) {
        n_ac_hit++;
        return ac[ix].cls;
    }
    n_ac_miss++;
    uint64_t ta = sceKernelGetProcessTimeWide();
    int cls = sw_raster_alpha_class(raster);                 /* decodes the texture when it is new */
    u_acls += sceKernelGetProcessTimeWide() - ta;
    if (cls < 0) return cls;                                /* no texture data yet: not cached */
    ac[ix].raster = raster; ac[ix].pix = pix; ac[ix].pal = pal; ac[ix].opix = opix; ac[ix].gen = tgen(raster); ac[ix].cls = cls;
    return cls;
}
int hle_raster_is_open(void) { return sw_raster_is_open(); }

/* the colour filter picture x k: full-screen passes out = dst x m (m <= 1: DESTCOLOR / ZERO with colour m;
   1 < m <= 2: DESTCOLOR / ONE with colour m - 1), as many as sw_raster_postfx_mul would do */
int hle_raster_postfx_mul(const float k[3])
{
    if (!gx_on) return sw_raster_postfx_mul(k);
    w3d_defer_flush();
    pb_flush();
    float rem[3] = {k[0], k[1], k[2]};
    int np = 0;
    for (int pass = 0; pass < 4; pass++) {
        float m[3];
        int ident = 1;
        for (int i = 0; i < 3; i++) {
            float r = rem[i] >= 0.0f ? rem[i] : 0.0f;
            m[i] = r > 2.0f ? 2.0f : r;
            if (m[i] < 0.998f || m[i] > 1.002f) ident = 0;
        }
        if (ident) break;
        int hi = m[0] > 1.002f || m[1] > 1.002f || m[2] > 1.002f;
        float c[3];
        for (int i = 0; i < 3; i++) {
            if (hi) { c[i] = m[i] > 1.0f ? m[i] - 1.0f : 0.0f; if (m[i] > 1.0f) rem[i] /= m[i]; }  /* x m, others x 1 */
            else { c[i] = m[i]; rem[i] = 1.0f; }                                                   /* x m: done */
            c[i] *= 255.0f;
        }
        GxvState g;
        memset(&g, 0, sizeof g);
        g.blend = 1;
        g.src = GXV_BLEND_DESTCOLOR;
        g.dst = hi ? GXV_BLEND_ONE : GXV_BLEND_ZERO;
        g.space = GXV_SPACE_GUEST;
        g.color_write = 1;
        uint32_t col = pack(c[0], c[1], c[2], 255.0f);
        float W = (float)scr_w, H = (float)scr_h;
        GxvVert q[6] = {{0, 0, 0, 1, col, 0, 0, 1}, {W, 0, 0, 1, col, 0, 0, 1}, {0, H, 0, 1, col, 0, 0, 1},
                        {W, 0, 0, 1, col, 0, 0, 1}, {W, H, 0, 1, col, 0, 0, 1}, {0, H, 0, 1, col, 0, 0, 1}};
        q_draw(GXV_TRIANGLES, q, 6, &g);
        np++;
    }
    return np;
}

#ifdef VITA_GXV_V110
#include <psp2/kernel/processmgr.h>                        /* sceKernelGetProcessTimeWide */
/* parity: the PS2 radiosity / glow of the game's post effect (hle_postfx.c) on gxv v1.10
   (render-to-texture, grab, blend_op). The PS2 (packets decoded on the host): the frame copied, filter_passes bilinear
   2:1 downsamples (2: 640x448 -> 160x112), a bright pass clamp(2 D - limit), then render_passes times frame += the
   result upscaled x intensity / 256. Here: gxv_grab into A (320x224, or 640x448 when filter_passes = 0), A drawn into B
   (640 >> f x 448 >> f), bright pass in B as the device layer's render-to-texture test (REVSUB limit / 2, then DESTCOLOR / ONE
   = x 2), B added to the frame render_passes times with the colour intensity. The whole chain is one render-thread
   closure (every gxv call in the queue's order). HLE_RADIOSITY=0: not drawn (as 070). Cost: render-thread us per call
   in "vita prof radiosity". */
static int rad_on = -1;
static int rad_rt[3][2];                                     /* [filter passes 0..2][A, B] */
static volatile uint64_t rad_us, rad_n, rad_fail;
typedef struct { int limit, fp, rp, inten; } QRad;
static void rad_quad(int tex, uint32_t rgba, const GxvState *st)
{
    GxvVert v[6];
    static const float xy[6][2] = {{0, 0}, {640, 0}, {640, 448}, {0, 0}, {640, 448}, {0, 448}};
    for (int i = 0; i < 6; i++)
        v[i] = (GxvVert){xy[i][0], xy[i][1], 0.0f, 1.0f, rgba, xy[i][0] / 640.0f, xy[i][1] / 448.0f, 1.0f};
    GxvState s = *st;
    s.tex = tex;
    gxv_draw(GXV_TRIANGLES, v, 6, &s);
}
static void x_rad(void *p)                                    /* render thread */
{
    QRad *q = p;
    uint64_t t0 = sceKernelGetProcessTimeWide();
    int f = q->fp < 0 ? 0 : q->fp > 2 ? 2 : q->fp;
    if (!rad_rt[f][0]) {
        rad_rt[f][0] = gxv_rt_create(f ? 320u : 640u, f ? 224u : 448u, 0);
        rad_rt[f][1] = gxv_rt_create(640u >> f, 448u >> f, 0);
    }
    int a = rad_rt[f][0], b = rad_rt[f][1];
    if (a <= 0 || b <= 0 || gxv_grab(a) < 0 || gxv_rt_begin(b, 0xff000000u, 1) < 0) { rad_fail++; return; }
    GxvState s;
    memset(&s, 0, sizeof s);
    s.space = GXV_SPACE_GUEST; s.color_write = 1; s.linear = 1; s.addr_u = s.addr_v = GXV_ADDR_CLAMP;
    rad_quad(a, 0xffffffffu, &s);                              /* A -> B (2:1 when f = 2) */
    unsigned h = (unsigned)(q->limit < 0 ? 0 : q->limit > 255 ? 255 : q->limit) / 2u;
    GxvState bs;
    memset(&bs, 0, sizeof bs);
    bs.space = GXV_SPACE_GUEST; bs.color_write = 1; bs.blend = 1; bs.src = GXV_BLEND_ONE; bs.dst = GXV_BLEND_ONE;
    bs.blend_op = GXV_BLEND_OP_REVSUB;
    rad_quad(0, 0xff000000u | h | h << 8 | h << 16, &bs);      /* D - limit / 2, clamped at 0 */
    GxvState ds;
    memset(&ds, 0, sizeof ds);
    ds.space = GXV_SPACE_GUEST; ds.color_write = 1; ds.blend = 1; ds.src = GXV_BLEND_DESTCOLOR; ds.dst = GXV_BLEND_ONE;
    rad_quad(0, 0xffffffffu, &ds);                             /* x 2 = clamp(2 D - limit) */
    if (gxv_rt_end() < 0) { rad_fail++; return; }
    unsigned k = (unsigned)(q->inten < 0 ? 0 : q->inten > 255 ? 255 : q->inten);
    GxvState cs;
    memset(&cs, 0, sizeof cs);
    cs.space = GXV_SPACE_GUEST; cs.color_write = 1; cs.linear = 1; cs.addr_u = cs.addr_v = GXV_ADDR_CLAMP;
    cs.blend = 1; cs.src = GXV_BLEND_ONE; cs.dst = GXV_BLEND_ONE;
    for (int i = 0; i < q->rp && i < 4; i++) rad_quad(b, 0xff000000u | k | k << 8 | k << 16, &cs);
    rad_us += sceKernelGetProcessTimeWide() - t0;
    rad_n++;
}
#endif

int hle_raster_postfx_radiosity(int limit, int filter_passes, int render_passes, int intensity)
{
    if (!gx_on) return sw_raster_postfx_radiosity(limit, filter_passes, render_passes, intensity);
#ifdef VITA_GXV_V110
    if (rad_on < 0) {
        const char *e = getenv("HLE_RADIOSITY");
        rad_on = e && *e ? atoi(e) != 0 : 1;
        LOG("vita screen: HLE_RADIOSITY=%d (parity: the PS2 glow drawn with gxv v1.10 render-to-texture)\n", rad_on);
    }
    if (!rad_on || render_passes <= 0) return 0;
    w3d_defer_flush();
    pb_flush();
    if (gxq_on()) {
        QRad *q = gxq_alloc(x_rad, sizeof *q);
        q->limit = limit; q->fp = filter_passes; q->rp = render_passes; q->inten = intensity;
        gxq_commit();
    } else {
        QRad q = {limit, filter_passes, render_passes, intensity};
        x_rad(&q);
    }
    static uint64_t lg_n;
    if ((++lg_n & 1023u) == 0)
        LOG("vita prof radiosity: %llu calls, render thread %.3f ms per call, %llu failed\n", (unsigned long long)rad_n,
            rad_n ? (double)rad_us / (double)rad_n / 1000.0 : 0.0, (unsigned long long)rad_fail);
    return 2 + render_passes;
#else
    return 0;                                                 /* not drawn on gxv yet (needs gxv v1.10: VITA_GXV_V110) */
#endif
}

/* ------------------------------------------------------------------ for w3d_be_vita.c (GPU 3D world) */
int vita_gx_on(void) { return gx_on; }
void vita_gx_flush(void) { pb_flush(); }                     /* my 3D batch first: draw order stays the guest's */
/* gxv texture of a driver raster: > 0 handle, 0 untextured, -1 not drawable (no PS2 texture data: skip) */
/* measured: the w3d texture lookups (2-4 ms/frame) walked tex_find (texs[], ~500) and gx_texture (gt[], ~500) linearly
   for every atomic. A direct-mapped cache raster -> (Tex, handle), validated like tex_fast (the raster's pixel /
   palette words and the decoded buffer) and by gt_gen, bumped whenever a gxv texture is destroyed. */
#define VC_N 2048
static struct { uint32_t raster, pix, pal, opix, gen; const Tex *t; const uint8_t *rgba; int handle; } vc[VC_N];

int vita_gx_tex(uint32_t raster)
{
    if (!raster) return 0;
    unsigned ix = (raster >> 4 ^ raster >> 15) & (VC_N - 1);
    const Tex *c = vc[ix].t;
    if (vc[ix].raster == raster && vc[ix].gen == tgen(raster) && c && c >= texs && c < texs + ntex && c->raster == raster &&
        c->ok > 0 && c->rgba == vc[ix].rgba && vc[ix].pix == gw(raster + 0x04) && vc[ix].pal == gw(raster + 0x08) &&
        vc[ix].opix == gw(raster + 0x24)) {
        n_vc_hit++;
        return vc[ix].handle;
    }
    n_vc_miss++;
    uint64_t ta = sceKernelGetProcessTimeWide();
    const Tex *t = tex_get(raster);                          /* decode on a miss of the decoded copy */
    uint64_t tb = sceKernelGetProcessTimeWide();
    u_tget += tb - ta;
    if (!t) return -1;
    int h = gx_texture(t);                                   /* GPU texture create + upload on a miss */
    u_gxtex += sceKernelGetProcessTimeWide() - tb;
    if (h <= 0) return -1;
    vc[ix].raster = raster; vc[ix].t = t; vc[ix].rgba = t->rgba; vc[ix].pix = t->pix; vc[ix].pal = t->pal;
    vc[ix].opix = t->opix; vc[ix].handle = h; vc[ix].gen = tgen(raster);
    return h;
}
