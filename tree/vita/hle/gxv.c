/* gxv - PS Vita GXM device layer (see gxv.h): guest-frame 2D draws and CPU-transformed 3D, RGBA8 / P8 / P4 textures
 * (GPU palette lookup) sub-allocated from pools (CDRAM first), render-state cache, triple display buffer, MSAA,
 * fragment program without discard for draws whose alpha test always passes (keeps hidden-surface removal),
 * render-to-texture with frame splits, view rectangle, blend ops. GPU fence = fragment notification per frame. */
#include "gxv.h"
#include "gxv_int.h"
#include <psp2/gxm.h>
#include <psp2/display.h>
#include <psp2/kernel/sysmem.h>
#include <stdlib.h>
#include <string.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>

#define W 960
#define H 544
#define STRIDE 960
#define NBUF 3   /* v1.3: triple buffering (GXV_DBG_DOUBLE_BUFFER -> 2) */
#define MAXTEX 4096
#define MAXFP 128
#define MAXDEFER 1024
#define MAXPOOL 32
#define MAXFREE 8192
#define MAXRT 16
#define TEXALIGN 256u
#define ALIGN(x, a) (((x) + ((a) - 1)) & ~((a) - 1))

typedef struct Block { SceUID uid; void *base; unsigned size; int kind; unsigned usse_off; } Block;
enum { K_GPU = 1, K_VUSSE = 2, K_FUSSE = 3 };
typedef struct TexMem { int pool; unsigned off, size; void *base; } TexMem;   /* v1.4: range of a texture pool */
typedef struct Tex { int live; TexMem mem; unsigned w, h, stride; SceGxmTexture t; unsigned last_frame;
	int fmt; TexMem pal;          /* v1.9: GXV_TEX_*, palette range (P8 / P4) */
	int rt, alias; } Tex;          /* v1.10: render texture (index + 1 into G.rts) / alias of the back buffer (no memory) */
typedef struct RttSlot { int live, tex; unsigned w, h; SceGxmRenderTarget *grt; SceGxmColorSurface cs; Block dmem;
	SceGxmDepthStencilSurface ds; int depth; } RttSlot;   /* v1.10 */
typedef struct FpEnt { uint32_t key; SceGxmFragmentProgram *fp; } FpEnt;
typedef struct DisplayData { void *addr; } DisplayData;

static struct {
	int init, in_frame;
	int in_rt, keep_depth, frame_tex;   /* v1.10: active render texture handle, depth kept across splits, alias handle */
	int vx, vy, vw, vh, nvx, nvy, nvw, nvh;   /* v1.10: view rectangle in use / requested for the next frame (vw 0 = full) */
	SceGxmMultisampleMode cur_msaa;    /* v1.10: multisample mode of the scene being recorded */
	RttSlot rts[MAXRT];
	SceGxmDepthStencilSurface ds_resume;   /* v1.10: frame depth with force-load (resumed scene) */
	unsigned frame;
	GxvConfig cfg;
	Block vdm, vring, fring, fusse, disp[NBUF], depth, pbuf, pv, pf, arena, idx, white;
	void *ctx_host;
	SceGxmContext *ctx;
	SceGxmRenderTarget *rt;
	SceGxmSyncObject *sync[NBUF];
	SceGxmColorSurface surf[NBUF];
	SceGxmDepthStencilSurface ds;
	SceGxmShaderPatcher *patcher;
	SceGxmMultisampleMode msaa;              /* v1.6 */
	SceGxmShaderPatcherId vid, fid, fido;   /* fido: v1.5 opaque fp (0 = none) */
	SceGxmVertexProgram *vp, *cur_vp;
	const SceGxmProgramParameter *u_wvp, *u_at, *u_fog, *s_tex, *u_fog_o, *s_tex_o;
	FpEnt fps[MAXFP];
	unsigned nfp;
	SceGxmTexture white_tex;
	Tex tex[MAXTEX];
	TexMem deferred[MAXDEFER];
	Block pool[MAXPOOL];
	int pool_cdram[MAXPOOL];
	unsigned npool;
	struct { int pool; unsigned off, size; } fr[MAXFREE];   /* free ranges sorted by (pool, off), coalesced */
	unsigned nfr;
	unsigned defer_frame[MAXDEFER];
	unsigned ndefer;
	unsigned pool_fail_frame;   /* frame + 1 of the last failed pool_add: no new attempt until the next frame */
	volatile unsigned int *notif;   /* GPU writes frame+1 after the frame's fragment work is done */
	unsigned arena_slice, arena_end;
	struct { int active, prim; GxvState s; void *texbase, *palbase; SceGxmTexture tex; GxvVert *start; unsigned n; } B;
	unsigned back, front, arena_off;
	int presented;   /* index of last presented buffer or -1 */
	unsigned nbuf;
	struct { int valid; SceGxmFragmentProgram *fp; SceGxmTexture tex; int zf, cull, zw, lines; float at[4], fog[4]; } C;
	float wvp[16], wvp_ndc[16];
	GxvStats st;
} G;

static int block_alloc(Block *b, SceKernelMemBlockType type, unsigned size, int kind)
{
	memset(b, 0, sizeof *b);
	b->uid = -1;
	size = (type == SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW) ? ALIGN(size, 256 * 1024) : ALIGN(size, 4 * 1024);
	SceUID uid = sceKernelAllocMemBlock("gxv", type, size, NULL);
	if (uid < 0) return uid;
	void *base = NULL;
	int r = sceKernelGetMemBlockBase(uid, &base);
	if (r < 0) { sceKernelFreeMemBlock(uid); return r; }
	if (kind == K_GPU) r = sceGxmMapMemory(base, size, SCE_GXM_MEMORY_ATTRIB_RW);
	else if (kind == K_VUSSE) r = sceGxmMapVertexUsseMemory(base, size, &b->usse_off);
	else r = sceGxmMapFragmentUsseMemory(base, size, &b->usse_off);
	if (r < 0) { sceKernelFreeMemBlock(uid); return r; }
	b->uid = uid; b->base = base; b->size = size; b->kind = kind;
	return 0;
}

static void block_free(Block *b)
{
	if (b->uid < 0 || !b->base) return;
	if (b->kind == K_GPU) sceGxmUnmapMemory(b->base);
	else if (b->kind == K_VUSSE) sceGxmUnmapVertexUsseMemory(b->base);
	else sceGxmUnmapFragmentUsseMemory(b->base);
	sceKernelFreeMemBlock(b->uid);
	b->uid = -1; b->base = NULL;
}

static volatile unsigned cb_us, cb_flips, cb_vc0, cb_vc1, cb_novsync, cb_interval;
static void display_cb(const void *data)
{
	SceUInt64 t0 = sceKernelGetProcessTimeWide();
	const DisplayData *d = data;
	SceDisplayFrameBuf fb;
	memset(&fb, 0, sizeof fb);
	fb.size = sizeof fb;
	fb.base = d->addr;
	fb.pitch = STRIDE;
	fb.pixelformat = SCE_DISPLAY_PIXELFORMAT_A8B8G8R8;
	fb.width = W;
	fb.height = H;
	sceDisplaySetFrameBuf(&fb, SCE_DISPLAY_SETBUF_NEXTFRAME);
	if (!cb_novsync) { if (cb_interval > 1) sceDisplayWaitVblankStartMulti(cb_interval); else sceDisplayWaitVblankStart(); }
	unsigned vc = (unsigned)sceDisplayGetVcount();
	if (!cb_flips) cb_vc0 = vc;
	cb_vc1 = vc;
	cb_flips++;
	cb_us += (unsigned)(sceKernelGetProcessTimeWide() - t0);
}

static void *host_alloc(void *u, SceSize s) { (void)u; return malloc(s); }
static void host_free(void *u, void *m) { (void)u; free(m); }

#define TRY(e) do { int _r = (int)(e); if (_r < 0) { G.st.last_error = _r; gxv_shutdown(); return _r; } } while (0)

int gxv_init(const GxvConfig *cfg)
{
	if (G.init || !cfg || !cfg->vp_gxp || !cfg->fp_gxp || !cfg->guest_w || !cfg->guest_h) return -1;
	memset(&G, 0, sizeof G);
	G.cfg = *cfg;
	if (!G.cfg.vertex_arena_bytes) G.cfg.vertex_arena_bytes = 4u << 20;
	Block *blocks[] = {&G.vdm, &G.vring, &G.fring, &G.fusse, &G.disp[0], &G.disp[1], &G.disp[2], &G.depth, &G.pbuf, &G.pv, &G.pf,
		&G.arena, &G.idx, &G.white};
	for (unsigned i = 0; i < sizeof blocks / sizeof blocks[0]; i++) blocks[i]->uid = -1;
	G.presented = -1;
	G.init = 1;
	cb_us = cb_flips = cb_vc0 = cb_vc1 = 0;
	cb_novsync = (G.cfg.debug & GXV_DBG_NO_VSYNC) ? 1u : 0u;
	cb_interval = G.cfg.vsync_interval;
	G.nbuf = (G.cfg.debug & GXV_DBG_DOUBLE_BUFFER) ? 2u : NBUF;
	unsigned rv = G.cfg.vdm_ring ? ALIGN(G.cfg.vdm_ring, 4096) : SCE_GXM_DEFAULT_VDM_RING_BUFFER_SIZE;
	unsigned rx = G.cfg.vertex_ring ? ALIGN(G.cfg.vertex_ring, 4096) : SCE_GXM_DEFAULT_VERTEX_RING_BUFFER_SIZE;
	unsigned rf = G.cfg.fragment_ring ? ALIGN(G.cfg.fragment_ring, 4096) : SCE_GXM_DEFAULT_FRAGMENT_RING_BUFFER_SIZE;
	unsigned ru = G.cfg.fusse_ring ? ALIGN(G.cfg.fusse_ring, 4096) : SCE_GXM_DEFAULT_FRAGMENT_USSE_RING_BUFFER_SIZE;
	SceGxmInitializeParams ip;
	memset(&ip, 0, sizeof ip);
	ip.displayQueueMaxPendingCount = G.nbuf - 1;
	ip.displayQueueCallback = display_cb;
	ip.displayQueueCallbackDataSize = sizeof(DisplayData);
	ip.parameterBufferSize = G.cfg.param_buffer_bytes ? ALIGN(G.cfg.param_buffer_bytes, 1u << 20) : SCE_GXM_DEFAULT_PARAMETER_BUFFER_SIZE;
	G.st.param_buffer_bytes = ip.parameterBufferSize;
	int r = sceGxmInitialize(&ip);
	if (r < 0) { G.init = 0; G.st.last_error = r; return r; }
	/* v1.2.1: the notification region exists only after sceGxmInitialize (reading it before crashes) */
	G.notif = sceGxmGetNotificationRegion();
	if (!G.notif) { gxv_shutdown(); return -5; }
	G.notif[0] = 0;
	TRY(block_alloc(&G.vdm, SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, rv, K_GPU));
	TRY(block_alloc(&G.vring, SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, rx, K_GPU));
	TRY(block_alloc(&G.fring, SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, rf, K_GPU));
	TRY(block_alloc(&G.fusse, SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, ru, K_FUSSE));
	G.ctx_host = malloc(SCE_GXM_MINIMUM_CONTEXT_HOST_MEM_SIZE);
	if (!G.ctx_host) { gxv_shutdown(); return -2; }
	SceGxmContextParams cp;
	memset(&cp, 0, sizeof cp);
	cp.hostMem = G.ctx_host;
	cp.hostMemSize = SCE_GXM_MINIMUM_CONTEXT_HOST_MEM_SIZE;
	cp.vdmRingBufferMem = G.vdm.base;
	cp.vdmRingBufferMemSize = rv;
	cp.vertexRingBufferMem = G.vring.base;
	cp.vertexRingBufferMemSize = rx;
	cp.fragmentRingBufferMem = G.fring.base;
	cp.fragmentRingBufferMemSize = rf;
	cp.fragmentUsseRingBufferMem = G.fusse.base;
	cp.fragmentUsseRingBufferMemSize = ru;
	cp.fragmentUsseRingBufferOffset = G.fusse.usse_off;
	TRY(sceGxmCreateContext(&cp, &G.ctx));
	SceGxmRenderTargetParams rp;
	memset(&rp, 0, sizeof rp);
	rp.width = W;
	rp.height = H;
	rp.scenesPerFrame = 8;   /* v1.10: the frame may be split by render-to-texture scenes */
	G.msaa = G.cfg.msaa == 4 ? SCE_GXM_MULTISAMPLE_4X : G.cfg.msaa == 2 ? SCE_GXM_MULTISAMPLE_2X : SCE_GXM_MULTISAMPLE_NONE;
	G.st.msaa = G.msaa == SCE_GXM_MULTISAMPLE_4X ? 4u : G.msaa == SCE_GXM_MULTISAMPLE_2X ? 2u : 1u;
	rp.multisampleMode = G.msaa;
	rp.driverMemBlock = -1;
	TRY(sceGxmCreateRenderTarget(&rp, &G.rt));
	for (unsigned i = 0; i < G.nbuf; i++) {
		TRY(block_alloc(&G.disp[i], SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, 4 * STRIDE * H, K_GPU));
		memset(G.disp[i].base, 0, G.disp[i].size);
		TRY(sceGxmColorSurfaceInit(&G.surf[i], SCE_GXM_COLOR_FORMAT_A8B8G8R8, SCE_GXM_COLOR_SURFACE_LINEAR,
			G.msaa != SCE_GXM_MULTISAMPLE_NONE ? SCE_GXM_COLOR_SURFACE_SCALE_MSAA_DOWNSCALE : SCE_GXM_COLOR_SURFACE_SCALE_NONE,
			SCE_GXM_OUTPUT_REGISTER_SIZE_32BIT, W, H, STRIDE, G.disp[i].base));
		TRY(sceGxmSyncObjectCreate(&G.sync[i]));
	}
	/* v1.6: depth/stencil holds one value per sample: 4x = 2x2 samples (stride doubled), 2x = 2 samples per pixel
	 * (stride as 1x, twice the rows) - the layout used by public GXM code (vitaGL) */
	unsigned dw = ALIGN(W, SCE_GXM_TILE_SIZEX), dh = ALIGN(H, SCE_GXM_TILE_SIZEY);
	unsigned dsamples = dw * dh * G.st.msaa, dstride = G.msaa == SCE_GXM_MULTISAMPLE_4X ? 2 * dw : dw;
	TRY(block_alloc(&G.depth, SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, 4 * dsamples, K_GPU));
	G.st.depth_bytes = G.depth.size;
	TRY(sceGxmDepthStencilSurfaceInit(&G.ds, SCE_GXM_DEPTH_STENCIL_FORMAT_S8D24, SCE_GXM_DEPTH_STENCIL_SURFACE_TILED, dstride,
		G.depth.base, NULL));
	sceGxmDepthStencilSurfaceSetBackgroundDepth(&G.ds, cfg->clear_depth);   /* depth at scene start */
	TRY(block_alloc(&G.pbuf, SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, 64 * 1024, K_GPU));
	TRY(block_alloc(&G.pv, SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, 64 * 1024, K_VUSSE));
	TRY(block_alloc(&G.pf, SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, 256 * 1024, K_FUSSE));
	SceGxmShaderPatcherParams pp;
	memset(&pp, 0, sizeof pp);
	pp.hostAllocCallback = host_alloc;
	pp.hostFreeCallback = host_free;
	pp.bufferMem = G.pbuf.base;
	pp.bufferMemSize = G.pbuf.size;
	pp.vertexUsseMem = G.pv.base;
	pp.vertexUsseMemSize = G.pv.size;
	pp.vertexUsseOffset = G.pv.usse_off;
	pp.fragmentUsseMem = G.pf.base;
	pp.fragmentUsseMemSize = G.pf.size;
	pp.fragmentUsseOffset = G.pf.usse_off;
	TRY(sceGxmShaderPatcherCreate(&pp, &G.patcher));
	const SceGxmProgram *pv = cfg->vp_gxp, *pfp = cfg->fp_gxp;
	TRY(sceGxmProgramCheck(pv));
	TRY(sceGxmProgramCheck(pfp));
	TRY(sceGxmShaderPatcherRegisterProgram(G.patcher, pv, &G.vid));
	TRY(sceGxmShaderPatcherRegisterProgram(G.patcher, pfp, &G.fid));
	const SceGxmProgramParameter *a_pos = sceGxmProgramFindParameterByName(pv, "aPosition");
	const SceGxmProgramParameter *a_col = sceGxmProgramFindParameterByName(pv, "aColor");
	const SceGxmProgramParameter *a_tc = sceGxmProgramFindParameterByName(pv, "aTexcoord");
	const SceGxmProgramParameter *a_fog = sceGxmProgramFindParameterByName(pv, "aFog");
	G.u_wvp = sceGxmProgramFindParameterByName(pv, "wvp");
	G.u_at = sceGxmProgramFindParameterByName(pfp, "uAT");
	G.u_fog = sceGxmProgramFindParameterByName(pfp, "uFog");
	G.s_tex = sceGxmProgramFindParameterByName(pfp, "tex");
	if (!a_pos || !a_col || !a_tc || !a_fog || !G.u_wvp || !G.u_at || !G.u_fog || !G.s_tex) { gxv_shutdown(); return -3; }
	if (cfg->fp_opaque_gxp) {   /* v1.5 */
		const SceGxmProgram *pfo = cfg->fp_opaque_gxp;
		TRY(sceGxmProgramCheck(pfo));
		TRY(sceGxmShaderPatcherRegisterProgram(G.patcher, pfo, &G.fido));
		G.u_fog_o = sceGxmProgramFindParameterByName(pfo, "uFog");
		G.s_tex_o = sceGxmProgramFindParameterByName(pfo, "tex");
		if (!G.u_fog_o || !G.s_tex_o) { gxv_shutdown(); return -4; }
	}
	SceGxmVertexAttribute va[4];
	memset(va, 0, sizeof va);
	va[0].offset = 0; va[0].format = SCE_GXM_ATTRIBUTE_FORMAT_F32; va[0].componentCount = 4; va[0].regIndex = sceGxmProgramParameterGetResourceIndex(a_pos);
	va[1].offset = 16; va[1].format = SCE_GXM_ATTRIBUTE_FORMAT_U8N; va[1].componentCount = 4; va[1].regIndex = sceGxmProgramParameterGetResourceIndex(a_col);
	va[2].offset = 20; va[2].format = SCE_GXM_ATTRIBUTE_FORMAT_F32; va[2].componentCount = 2; va[2].regIndex = sceGxmProgramParameterGetResourceIndex(a_tc);
	va[3].offset = 28; va[3].format = SCE_GXM_ATTRIBUTE_FORMAT_F32; va[3].componentCount = 1; va[3].regIndex = sceGxmProgramParameterGetResourceIndex(a_fog);
	SceGxmVertexStream vs = {sizeof(GxvVert), SCE_GXM_INDEX_SOURCE_INDEX_16BIT};
	TRY(sceGxmShaderPatcherCreateVertexProgram(G.patcher, G.vid, va, 4, &vs, 1, &G.vp));
	/* v1.2.2: 3 slices of the FULL configured size (a third of it overflowed on heavy frames) */
	TRY(block_alloc(&G.arena, SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, 3 * ALIGN(G.cfg.vertex_arena_bytes, 4096), K_GPU));
	TRY(block_alloc(&G.idx, SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, 65536 * 2, K_GPU));
	for (unsigned i = 0; i < 65536; i++) ((uint16_t *)G.idx.base)[i] = (uint16_t)i;
	TRY(block_alloc(&G.white, SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, 4096, K_GPU));
	for (unsigned i = 0; i < 64; i++) ((uint32_t *)G.white.base)[i] = 0xffffffffu;
	TRY(sceGxmTextureInitLinear(&G.white_tex, G.white.base, SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR, 8, 8, 0));
	/* guest pixels -> clip (row-vector mul, translation in [12],[13],[14]); z 0..1 -> -1..1 */
	float m[16] = {2.f / (float)cfg->guest_w, 0, 0, 0, 0, -2.f / (float)cfg->guest_h, 0, 0, 0, 0, 2, 0, -1, 1, -1, 1};
	memcpy(G.wvp, m, sizeof m);
	float n[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 2, 0, 0, 0, -1, 1};   /* NDC xy as is, z 0..1 -> -1..1 */
	memcpy(G.wvp_ndc, n, sizeof n);
	return 0;
}

static SceUInt64 now_us(void) { return sceKernelGetProcessTimeWide(); }
static unsigned completed(void) { return G.notif ? G.notif[0] : 0; }   /* number of frames fully done on the GPU */
static void wait_completed(unsigned n)
{
	SceUInt64 t0 = now_us();
	while (completed() < n) {
		if (now_us() - t0 > 500000) {   /* fence never arrived: fall back to a full GPU wait, mark it (last_error -6) */
			sceGxmFinish(G.ctx);
			if (G.notif && G.notif[0] < n) G.notif[0] = n;
			G.st.last_error = -6;
			break;
		}
		sceKernelDelayThread(50);
	}
	G.st.us_wait += (unsigned)(now_us() - t0);
}
static void note_tex_fail(int rc)
{
	if (!G.st.first_tex_fail_rc) { G.st.first_tex_fail_rc = rc; G.st.first_tex_fail_frame = G.frame; }
	G.st.tex_fails++;
}

/* v1.4 texture pools: a free list of (pool, off, size) ranges, first fit, coalescing frees */
static int fr_insert(int pool, unsigned off, unsigned size)
{
	unsigned i = 0;
	while (i < G.nfr && (G.fr[i].pool < pool || (G.fr[i].pool == pool && G.fr[i].off < off))) i++;
	int merge_prev = i > 0 && G.fr[i - 1].pool == pool && G.fr[i - 1].off + G.fr[i - 1].size == off;
	int merge_next = i < G.nfr && G.fr[i].pool == pool && off + size == G.fr[i].off;
	if (merge_prev && merge_next) {
		G.fr[i - 1].size += size + G.fr[i].size;
		memmove(&G.fr[i], &G.fr[i + 1], (G.nfr - i - 1) * sizeof G.fr[0]);
		G.nfr--;
	} else if (merge_prev) G.fr[i - 1].size += size;
	else if (merge_next) { G.fr[i].off = off; G.fr[i].size += size; }
	else {
		if (G.nfr >= MAXFREE) return -1;   /* range leaks until shutdown */
		memmove(&G.fr[i + 1], &G.fr[i], (G.nfr - i) * sizeof G.fr[0]);
		G.fr[i].pool = pool; G.fr[i].off = off; G.fr[i].size = size;
		G.nfr++;
	}
	return 0;
}
/* main memory left for everything else if size more is taken (sceKernelGetFreeMemorySize: the user main budget) */
static int main_free_after(unsigned size, unsigned floor)
{
	SceKernelFreeMemorySizeInfo fi;
	fi.size = sizeof fi;
	if (sceKernelGetFreeMemorySize(&fi) < 0) return 1;   /* unknown: do not refuse */
	return (long long)fi.size_user - (long long)ALIGN(size, 4 * 1024) >= (long long)floor;
}
static int pool_add(unsigned need)
{
	if (G.npool >= MAXPOOL) return -8;
	if (G.pool_fail_frame == G.frame + 1) return -11;   /* failed this frame already: no system call per texture */
	unsigned chunk = G.cfg.tex_pool_bytes ? G.cfg.tex_pool_bytes : (16u << 20);
	unsigned size = need > chunk ? need : chunk;
	if (G.cfg.tex_pool_max_bytes) {                       /* test cap: the pools together stay under it */
		unsigned have = G.st.tex_pool_cdram + G.st.tex_pool_lpddr, cap = G.cfg.tex_pool_max_bytes;
		if (have >= cap || cap - have < ALIGN(need, 256 * 1024)) {
			G.st.tex_pool_refused++; G.pool_fail_frame = G.frame + 1; return -10;
		}
		if (size > cap - have) size = cap - have;
	}
	Block *b = &G.pool[G.npool];
	int cd = 1, r = block_alloc(b, SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, size, K_GPU);
	if (r < 0) {
		cd = 0;
		if (G.cfg.tex_lpddr_floor_bytes && !main_free_after(size, G.cfg.tex_lpddr_floor_bytes)) {
			G.st.tex_pool_refused++; G.pool_fail_frame = G.frame + 1; b->uid = -1; return -12;
		}
		r = block_alloc(b, SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, size, K_GPU);
	}
	if (r < 0) { b->uid = -1; G.pool_fail_frame = G.frame + 1; return r; }
	G.pool_cdram[G.npool] = cd;
	if (cd) G.st.tex_pool_cdram += b->size; else G.st.tex_pool_lpddr += b->size;
	G.st.tex_pools = ++G.npool;
	fr_insert((int)G.npool - 1, 0, b->size);
	return 0;
}
static int tm_alloc(unsigned bytes, TexMem *m)
{
	bytes = ALIGN(bytes, TEXALIGN);
	for (int pass = 0; pass < 2; pass++) {
		for (unsigned i = 0; i < G.nfr; i++)
			if (G.fr[i].size >= bytes) {
				m->pool = G.fr[i].pool; m->off = G.fr[i].off; m->size = bytes;
				m->base = (uint8_t *)G.pool[m->pool].base + m->off;
				G.fr[i].off += bytes; G.fr[i].size -= bytes;
				if (!G.fr[i].size) { memmove(&G.fr[i], &G.fr[i + 1], (G.nfr - i - 1) * sizeof G.fr[0]); G.nfr--; }
				G.st.tex_bytes += bytes;
				return 0;
			}
		if (pass == 0) { int r = pool_add(bytes); if (r < 0) { note_tex_fail(r); return r; } }
	}
	note_tex_fail(-9);
	return -9;
}
static void tm_free(TexMem *m)
{
	if (!m->base) return;
	G.st.tex_bytes -= m->size;
	fr_insert(m->pool, m->off, m->size);
	m->base = NULL;
}

static void free_deferred(int all)
{
	unsigned done = completed(), k = 0;
	for (unsigned i = 0; i < G.ndefer; i++) {
		if (all || G.defer_frame[i] < done) { tm_free(&G.deferred[i]); G.st.tex_deferred_free++; }
		else { G.deferred[k] = G.deferred[i]; G.defer_frame[k++] = G.defer_frame[i]; }
	}
	G.ndefer = k;
}

void gxv_shutdown(void)
{
	if (!G.init) return;
	if (G.ctx) { sceGxmDisplayQueueFinish(); sceGxmFinish(G.ctx); }
	free_deferred(1);
	for (int i = 0; i < MAXRT; i++) if (G.rts[i].live) { sceGxmDestroyRenderTarget(G.rts[i].grt); if (G.rts[i].depth) block_free(&G.rts[i].dmem); }
	for (int i = 1; i < MAXTEX; i++) if (G.tex[i].live && !G.tex[i].alias) { tm_free(&G.tex[i].mem); tm_free(&G.tex[i].pal); }
	for (unsigned i = 0; i < G.npool; i++) block_free(&G.pool[i]);
	for (unsigned i = 0; i < G.nfp; i++) sceGxmShaderPatcherReleaseFragmentProgram(G.patcher, G.fps[i].fp);
	if (G.vp) sceGxmShaderPatcherReleaseVertexProgram(G.patcher, G.vp);
	if (G.fid) sceGxmShaderPatcherUnregisterProgram(G.patcher, G.fid);
	if (G.fido) sceGxmShaderPatcherUnregisterProgram(G.patcher, G.fido);
	if (G.vid) sceGxmShaderPatcherUnregisterProgram(G.patcher, G.vid);
	if (G.patcher) sceGxmShaderPatcherDestroy(G.patcher);
	for (int i = 0; i < NBUF; i++) if (G.sync[i]) sceGxmSyncObjectDestroy(G.sync[i]);
	if (G.rt) sceGxmDestroyRenderTarget(G.rt);
	if (G.ctx) sceGxmDestroyContext(G.ctx);
	Block *blocks[] = {&G.vdm, &G.vring, &G.fring, &G.fusse, &G.disp[0], &G.disp[1], &G.disp[2], &G.depth, &G.pbuf, &G.pv, &G.pf,
		&G.arena, &G.idx, &G.white};
	for (unsigned i = 0; i < sizeof blocks / sizeof blocks[0]; i++) block_free(blocks[i]);
	free(G.ctx_host);
	sceGxmTerminate();
	memset(&G, 0, sizeof G);
}

static int flush_batch(void);   /* v1.10: used by the view-rectangle clear */
int gxv_frame_begin(void)
{
	if (!G.init || G.in_frame) return -1;
	/* 3 arena slices: slice of frame f is reused at f+3 -> frame f must be complete (notification >= f+1) */
	unsigned slice = ALIGN(G.cfg.vertex_arena_bytes, 4096);
	G.arena_slice = G.frame % 3;
	if (G.frame >= 3) wait_completed(G.frame - 2);
	G.arena_off = G.arena_slice * slice;
	G.arena_end = G.arena_off + slice;
	G.B.active = 0;
	free_deferred(0);
	SceUInt64 tb = now_us();
	sceGxmDepthStencilSurfaceSetForceStoreMode(&G.ds, G.keep_depth ? SCE_GXM_DEPTH_STENCIL_FORCE_STORE_ENABLED : SCE_GXM_DEPTH_STENCIL_FORCE_STORE_DISABLED);
	sceGxmDepthStencilSurfaceSetForceLoadMode(&G.ds, SCE_GXM_DEPTH_STENCIL_FORCE_LOAD_DISABLED);
	G.ds_resume = G.ds;
	sceGxmDepthStencilSurfaceSetForceLoadMode(&G.ds_resume, G.keep_depth ? SCE_GXM_DEPTH_STENCIL_FORCE_LOAD_ENABLED : SCE_GXM_DEPTH_STENCIL_FORCE_LOAD_DISABLED);
	G.cur_msaa = G.msaa;
	G.in_rt = 0;
	G.vx = G.nvx; G.vy = G.nvy; G.vw = G.nvw; G.vh = G.nvh;   /* v1.10 view rectangle of this frame */
	int r = sceGxmBeginScene(G.ctx, 0, G.rt, NULL, NULL, G.sync[G.back], &G.surf[G.back], &G.ds);
	G.st.us_begin += (unsigned)(now_us() - tb);
	if (r < 0) { G.st.last_error = r; return r; }
	sceGxmSetViewport(G.ctx, W / 2.f, W / 2.f, H / 2.f, -(H / 2.f), 0.5f, 0.5f);
	if (G.vw > 0) {   /* v1.10: black outside the view rectangle (whole screen once), then the rectangle */
		G.in_frame = 1;
		G.C.valid = 0;
		sceGxmSetVertexProgram(G.ctx, G.vp);
		G.cur_vp = G.vp;
		GxvVert q[6] = {{-1, -1, 1, 1, 0xff000000u, 0, 0, 1}, {1, -1, 1, 1, 0xff000000u, 0, 0, 1}, {1, 1, 1, 1, 0xff000000u, 0, 0, 1},
			{-1, -1, 1, 1, 0xff000000u, 0, 0, 1}, {1, 1, 1, 1, 0xff000000u, 0, 0, 1}, {-1, 1, 1, 1, 0xff000000u, 0, 0, 1}};
		GxvState bs;
		memset(&bs, 0, sizeof bs);
		bs.atest = GXV_AT_ALWAYS; bs.color_write = 1; bs.space = GXV_SPACE_NDC;
		gxv_draw(GXV_TRIANGLES, q, 6, &bs);
		flush_batch();
		sceGxmSetViewport(G.ctx, G.vx + G.vw / 2.f, G.vw / 2.f, G.vy + G.vh / 2.f, -(G.vh / 2.f), 0.5f, 0.5f);
	}
	sceGxmSetCullMode(G.ctx, SCE_GXM_CULL_NONE);
	sceGxmSetVertexProgram(G.ctx, G.vp);
	G.cur_vp = G.vp;
	G.C.valid = 0;   /* render-state cache starts empty in every scene */
	G.in_frame = 1;
	return 0;
}

static const uint8_t BF[12] = {SCE_GXM_BLEND_FACTOR_ONE, SCE_GXM_BLEND_FACTOR_ZERO, SCE_GXM_BLEND_FACTOR_ONE,
	SCE_GXM_BLEND_FACTOR_SRC_COLOR, SCE_GXM_BLEND_FACTOR_ONE_MINUS_SRC_COLOR, SCE_GXM_BLEND_FACTOR_SRC_ALPHA,
	SCE_GXM_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, SCE_GXM_BLEND_FACTOR_DST_ALPHA, SCE_GXM_BLEND_FACTOR_ONE_MINUS_DST_ALPHA,
	SCE_GXM_BLEND_FACTOR_DST_COLOR, SCE_GXM_BLEND_FACTOR_ONE_MINUS_DST_COLOR, SCE_GXM_BLEND_FACTOR_SRC_ALPHA_SATURATE};

/* v1.5: the opaque program (no discard) serves every draw whose alpha test always passes */
static int use_opaque(const GxvState *s)
{
	return G.fido && !(G.cfg.debug & GXV_DBG_NO_OPAQUE_FP) && (s->atest == 0 || s->atest == GXV_AT_ALWAYS);
}

static SceGxmFragmentProgram *get_fp(const GxvState *s, unsigned vpi, const void *vgxp)
{
	const int opq = use_opaque(s);
	unsigned src = s->blend ? (s->src <= 11 ? s->src : 2) : 0, dst = s->blend ? (s->dst <= 11 ? s->dst : 1) : 0;
	uint32_t key = (uint32_t)(s->blend ? 1 : 0) | src << 1 | dst << 5 | (uint32_t)(s->color_write ? 0 : 1) << 9 | (uint32_t)(vpi & 7u) << 10 | (uint32_t)opq << 13 |
		(uint32_t)G.cur_msaa << 14 |   /* v1.10: render textures are single-sample */
		(uint32_t)(s->blend && s->blend_op <= 4 ? s->blend_op : 0) << 16;   /* v1.10 blend op */
	for (unsigned i = 0; i < G.nfp; i++) if (G.fps[i].key == key) return G.fps[i].fp;
	if (G.nfp >= MAXFP) return NULL;
	SceGxmBlendInfo bi;
	memset(&bi, 0, sizeof bi);
	bi.colorMask = s->color_write ? SCE_GXM_COLOR_MASK_ALL : SCE_GXM_COLOR_MASK_NONE;
	static const SceGxmBlendFunc BOP[5] = {SCE_GXM_BLEND_FUNC_ADD, SCE_GXM_BLEND_FUNC_SUBTRACT, SCE_GXM_BLEND_FUNC_REVERSE_SUBTRACT,
		SCE_GXM_BLEND_FUNC_MIN, SCE_GXM_BLEND_FUNC_MAX};
	bi.colorFunc = bi.alphaFunc = BOP[s->blend && s->blend_op <= 4 ? s->blend_op : 0];   /* v1.10 */
	if (s->blend) { bi.colorSrc = bi.alphaSrc = BF[src]; bi.colorDst = bi.alphaDst = BF[dst]; }
	else { bi.colorSrc = bi.alphaSrc = SCE_GXM_BLEND_FACTOR_ONE; bi.colorDst = bi.alphaDst = SCE_GXM_BLEND_FACTOR_ZERO; }
	const int need_info = s->blend || !s->color_write;
	SceGxmFragmentProgram *fp = NULL;
	if (sceGxmShaderPatcherCreateFragmentProgram(G.patcher, opq ? G.fido : G.fid, SCE_GXM_OUTPUT_REGISTER_FORMAT_UCHAR4,
		G.cur_msaa, need_info ? &bi : NULL, (const SceGxmProgram *)vgxp, &fp) < 0) return NULL;   /* v1.6/v1.10: mode of the target */
	G.fps[G.nfp].key = key;
	G.fps[G.nfp++].fp = fp;
	G.st.fp_variants = G.nfp;
	return fp;
}

static void at_interval(const GxvState *s, float at[4])
{
	float ref = (float)s->aref;
	at[0] = -1.f; at[1] = 1e9f; at[2] = 0.f; at[3] = 0.f;
	switch (s->atest) {
	case GXV_AT_NEVER: at[0] = 1.f; at[1] = 0.f; break;
	case GXV_AT_LESS: at[1] = ref - .5f; break;
	case GXV_AT_EQUAL: at[0] = ref - .5f; at[1] = ref + .5f; break;
	case GXV_AT_LEQUAL: at[1] = ref + .5f; break;
	case GXV_AT_GREATER: at[0] = ref + .5f; break;
	case GXV_AT_NOTEQUAL: at[0] = ref - .5f; at[1] = ref + .5f; at[2] = 1.f; break;
	case GXV_AT_GEQUAL: at[0] = ref - .5f; break;
	case GXV_AT_INTERVAL: at[0] = (float)s->alo - .5f; at[1] = (float)s->ahi + .5f; break;
	default: break;
	}
}

static void note_drop(int rc)
{
	if (!G.st.dropped_draws) { G.st.first_drop_rc = rc; G.st.first_drop_frame = G.frame; }
	G.st.dropped_draws++;
}

static int same_state(const GxvState *a, const GxvState *b)
{
	return a->tex == b->tex && a->linear == b->linear && a->addr_u == b->addr_u && a->addr_v == b->addr_v &&
		a->blend == b->blend && a->src == b->src && a->dst == b->dst && a->atest == b->atest && a->aref == b->aref &&
		a->alo == b->alo && a->ahi == b->ahi && a->zfunc == b->zfunc && a->zwrite == b->zwrite && a->space == b->space &&
		a->cull == b->cull && a->fog == b->fog && a->color_write == b->color_write && a->fog_rgba == b->fog_rgba &&
		a->blend_op == b->blend_op;
}

/* render state shared by gxv and gxv3d draws: fragment program (per vertex program vpi / vgxp), depth, cull, z write,
 * polygon mode, fragment uniforms (alpha test interval, fog colour), texture with filter/address modes */
static int apply_state(const GxvState *s, SceGxmTexture tex, int lines, unsigned vpi, const void *vgxp)
{
	SceGxmFragmentProgram *fp = get_fp(s, vpi, vgxp);
	if (!fp) { note_drop(-3); return -3; }
	const int opq = use_opaque(s);
	static const SceGxmTextureAddrMode AM[3] = {SCE_GXM_TEXTURE_ADDR_REPEAT, SCE_GXM_TEXTURE_ADDR_MIRROR, SCE_GXM_TEXTURE_ADDR_CLAMP};
	SceGxmTextureFilter f = s->linear ? SCE_GXM_TEXTURE_FILTER_LINEAR : SCE_GXM_TEXTURE_FILTER_POINT;
	sceGxmTextureSetMinFilter(&tex, f);
	sceGxmTextureSetMagFilter(&tex, f);
	sceGxmTextureSetUAddrMode(&tex, AM[s->addr_u < 3 ? s->addr_u : 0]);
	sceGxmTextureSetVAddrMode(&tex, AM[s->addr_v < 3 ? s->addr_v : 0]);
	static const SceGxmDepthFunc ZF[5] = {SCE_GXM_DEPTH_FUNC_ALWAYS, SCE_GXM_DEPTH_FUNC_LESS_EQUAL,
		SCE_GXM_DEPTH_FUNC_GREATER_EQUAL, SCE_GXM_DEPTH_FUNC_GREATER, SCE_GXM_DEPTH_FUNC_LESS};
	static const SceGxmCullMode CM[3] = {SCE_GXM_CULL_NONE, SCE_GXM_CULL_CW, SCE_GXM_CULL_CCW};
	int zf = s->zfunc < 5 ? s->zfunc : 0, cull = s->cull < 3 ? s->cull : 0, zw = s->zwrite ? 1 : 0;
	float at[4], fog[4] = {(s->fog_rgba & 255) / 255.f, ((s->fog_rgba >> 8) & 255) / 255.f, ((s->fog_rgba >> 16) & 255) / 255.f, 0.f};
	at_interval(s, at);
	/* v1.3: send only what changed since the previous draw of this scene (GXM keeps state, the bound texture and the
	 * last reserved fragment default uniform buffer for later draws) */
	int all = !G.C.valid || (G.cfg.debug & GXV_DBG_NO_STATE_CACHE);
	if (all || G.C.zf != zf) sceGxmSetFrontDepthFunc(G.ctx, ZF[zf]);
	if (all || G.C.cull != cull) sceGxmSetCullMode(G.ctx, CM[cull]);
	if (all || G.C.zw != zw) sceGxmSetFrontDepthWriteEnable(G.ctx, zw ? SCE_GXM_DEPTH_WRITE_ENABLED : SCE_GXM_DEPTH_WRITE_DISABLED);
	if (all || G.C.lines != lines) sceGxmSetFrontPolygonMode(G.ctx, lines ? SCE_GXM_POLYGON_MODE_LINE : SCE_GXM_POLYGON_MODE_TRIANGLE_FILL);
	int fp_changed = all || G.C.fp != fp;
	if (fp_changed) sceGxmSetFragmentProgram(G.ctx, fp);
	int r = 0;
	if (fp_changed || (G.cfg.debug & GXV_DBG_FUB_EVERY_DRAW) || memcmp(G.C.at, at, sizeof at) || memcmp(G.C.fog, fog, sizeof fog)) {
		void *ub;
		r = sceGxmReserveFragmentDefaultUniformBuffer(G.ctx, &ub);
		if (opq) { if (r >= 0) r = sceGxmSetUniformDataF(ub, G.u_fog_o, 0, 4, fog); }   /* v1.5: no uAT */
		else {
			if (r >= 0) r = sceGxmSetUniformDataF(ub, G.u_at, 0, 4, at);
			if (r >= 0) r = sceGxmSetUniformDataF(ub, G.u_fog, 0, 4, fog);
		}
	}
	if (r >= 0 && (all || fp_changed || memcmp(&G.C.tex, &tex, sizeof tex)))
		r = sceGxmSetFragmentTexture(G.ctx, sceGxmProgramParameterGetResourceIndex(opq ? G.s_tex_o : G.s_tex), &tex);
	if (r < 0) { G.C.valid = 0; G.st.last_error = r; note_drop(r); return r; }
	if (opq) G.st.fp_opaque_draws++; else G.st.fp_discard_draws++;
	G.C.valid = 1; G.C.fp = fp; G.C.tex = tex; G.C.zf = zf; G.C.cull = cull; G.C.zw = zw; G.C.lines = lines;
	memcpy(G.C.at, at, sizeof at); memcpy(G.C.fog, fog, sizeof fog);
	return r;
}

static int flush_batch(void)
{
	if (!G.B.active) return 0;
	SceUInt64 t0 = now_us();
	const GxvState *s = &G.B.s;
	G.B.active = 0;
	if (G.cur_vp != G.vp) { sceGxmSetVertexProgram(G.ctx, G.vp); G.cur_vp = G.vp; }
	int r = apply_state(s, G.B.tex, G.B.prim == GXV_LINES, 0, G.cfg.vp_gxp);
	if (r < 0) { G.st.us_flush += (unsigned)(now_us() - t0); return r; }
	void *ub;
	r = sceGxmReserveVertexDefaultUniformBuffer(G.ctx, &ub);
	if (r >= 0) r = sceGxmSetUniformDataF(ub, G.u_wvp, 0, 16, s->space == GXV_SPACE_NDC ? G.wvp_ndc : G.wvp);
	if (r >= 0) r = sceGxmSetVertexStream(G.ctx, 0, G.B.start);
	if (r >= 0) r = sceGxmDraw(G.ctx, G.B.prim == GXV_LINES ? SCE_GXM_PRIMITIVE_LINES : SCE_GXM_PRIMITIVE_TRIANGLES,
		SCE_GXM_INDEX_FORMAT_U16, G.idx.base, G.B.n);
	G.st.us_flush += (unsigned)(now_us() - t0);
	if (r < 0) { G.st.last_error = r; note_drop(r); return r; }
	G.st.gxm_draws++;
	return 0;
}

int gxv_draw(int prim, const GxvVert *v, unsigned n, const GxvState *s)
{
	if (!G.in_frame || !v || !s || n == 0 || n > 65535 || (prim != GXV_TRIANGLES && prim != GXV_LINES)) { note_drop(-1); return -1; }
	SceUInt64 t0 = now_us();
	unsigned bytes = n * (unsigned)sizeof(GxvVert);
	int textured = s->tex > 0 && s->tex < MAXTEX && G.tex[s->tex].live;
	void *texbase = textured ? G.tex[s->tex].mem.base : NULL;
	void *palbase = textured ? G.tex[s->tex].pal.base : NULL;   /* v1.9: a new palette generation = a new batch */
	GxvVert *cur = (GxvVert *)((uint8_t *)G.arena.base + G.arena_off);
	int append = G.B.active && G.B.prim == prim && G.B.texbase == texbase && G.B.palbase == palbase && same_state(&G.B.s, s) &&
		G.B.n + n <= 65535 && G.B.start + G.B.n == cur && G.arena_off + bytes <= G.arena_end;
	if (!append) {
		int fr = flush_batch();
		if (fr < 0) { G.st.us_draw += (unsigned)(now_us() - t0); return fr; }
		G.arena_off = ALIGN(G.arena_off, 16);
		cur = (GxvVert *)((uint8_t *)G.arena.base + G.arena_off);
		if (G.arena_off + bytes > G.arena_end) { note_drop(-2); G.st.us_draw += (unsigned)(now_us() - t0); return -2; }
		G.B.active = 1; G.B.prim = prim; G.B.s = *s; G.B.texbase = texbase; G.B.palbase = palbase; G.B.start = cur; G.B.n = 0;
		G.B.tex = textured ? G.tex[s->tex].t : G.white_tex;
		if (textured) G.tex[s->tex].last_frame = G.frame;
	}
	memcpy(cur, v, bytes);
	G.arena_off += bytes;
	G.B.n += n;
	G.st.draws++;
	G.st.verts += n;
	G.st.us_draw += (unsigned)(now_us() - t0);
	return 0;
}

int gxv_clear(uint32_t rgba, int color, int depth, float zv)
{
	if (!color && !depth) return 0;
	float gw = (float)G.cfg.guest_w, gh = (float)G.cfg.guest_h;
	GxvVert q[6] = {{0, 0, zv, 1, rgba, 0, 0, 1}, {gw, 0, zv, 1, rgba, 0, 0, 1}, {gw, gh, zv, 1, rgba, 0, 0, 1},
		{0, 0, zv, 1, rgba, 0, 0, 1}, {gw, gh, zv, 1, rgba, 0, 0, 1}, {0, gh, zv, 1, rgba, 0, 0, 1}};
	GxvState s;
	memset(&s, 0, sizeof s);
	s.atest = GXV_AT_ALWAYS;
	s.zwrite = (uint8_t)(depth != 0);
	s.color_write = (uint8_t)(color != 0);
	return gxv_draw(GXV_TRIANGLES, q, 6, &s);
}

int gxv_frame_end(void)
{
	if (!G.in_frame) return -1;
	if (G.in_rt) gxv_rt_end();   /* v1.10: a render texture left open -> close it, the frame scene ends normally */
	int fr = flush_batch();
	if (fr < 0) G.st.last_error = fr;
	SceGxmNotification done = {G.notif, G.frame + 1};
	SceUInt64 te = now_us();
	int r = sceGxmEndScene(G.ctx, NULL, &done);
	G.st.us_end += (unsigned)(now_us() - te);
	G.in_frame = 0;
	if (r < 0) { G.st.last_error = r; return r; }
	if (G.cfg.debug & GXV_DBG_FINISH) { te = now_us(); sceGxmFinish(G.ctx); G.st.us_gpu += (unsigned)(now_us() - te); }
	sceGxmPadHeartbeat(&G.surf[G.back], G.sync[G.back]);
	DisplayData dd = {G.disp[G.back].base};
	te = now_us();
	r = sceGxmDisplayQueueAddEntry(G.sync[G.front], G.sync[G.back], &dd);
	G.st.us_dq += (unsigned)(now_us() - te);
	if (r < 0) { G.st.last_error = r; return r; }
	/* v1.2: no per-frame sceGxmFinish; arena slices and deferred frees are fenced by the notification */
	G.presented = (int)G.back;
	G.front = G.back;
	G.back = (G.back + 1) % G.nbuf;
	G.frame++;
	G.st.frames++;
	return 0;
}

/* v1.9: GXM format, row stride (linear textures: width aligned to 8 texels) and palette size per GXV_TEX_* */
static SceGxmTextureFormat tex_gxm_fmt(int fmt)
{
	return fmt == GXV_TEX_P8 ? SCE_GXM_TEXTURE_FORMAT_P8_ABGR : fmt == GXV_TEX_P4 ? SCE_GXM_TEXTURE_FORMAT_P4_ABGR
		: SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR;
}
static unsigned tex_stride(int fmt, unsigned w)
{
	unsigned aw = ALIGN(w, 8);
	return fmt == GXV_TEX_P8 ? aw : fmt == GXV_TEX_P4 ? aw / 2 : aw * 4;
}
static unsigned tex_row_bytes(int fmt, unsigned w) { return fmt == GXV_TEX_P8 ? w : fmt == GXV_TEX_P4 ? (w + 1) / 2 : w * 4; }
static unsigned pal_entries(int fmt) { return fmt == GXV_TEX_P8 ? 256u : fmt == GXV_TEX_P4 ? 16u : 0u; }

int gxv_tex_create_fmt(unsigned w, unsigned h, int fmt)
{
	if (!G.init || !w || !h || w > 4096 || h > 4096 || fmt < GXV_TEX_RGBA8 || fmt > GXV_TEX_P4) return -1;
	for (int i = 1; i < MAXTEX; i++)
		if (!G.tex[i].live) {
			Tex *t = &G.tex[i];
			memset(t, 0, sizeof *t);
			t->w = w; t->h = h; t->fmt = fmt; t->stride = tex_stride(fmt, w);
			if (tm_alloc(t->stride * h, &t->mem) < 0) return -2;
			memset(t->mem.base, 0, t->mem.size);
			if (fmt != GXV_TEX_RGBA8) {                  /* v1.9: black palette until gxv_tex_palette */
				if (tm_alloc(pal_entries(fmt) * 4u, &t->pal) < 0) { tm_free(&t->mem); return -2; }
				memset(t->pal.base, 0, t->pal.size);
			}
			int r = sceGxmTextureInitLinear(&t->t, t->mem.base, tex_gxm_fmt(fmt), w, h, 0);
			if (r >= 0 && fmt != GXV_TEX_RGBA8) r = sceGxmTextureSetPalette(&t->t, t->pal.base);
			if (r < 0) { note_tex_fail(r); tm_free(&t->mem); tm_free(&t->pal); return -3; }
			t->live = 1;
			t->last_frame = ~0u;
			G.st.tex_live++;
			if (fmt == GXV_TEX_P8) G.st.tex_live_p8++;
			if (fmt == GXV_TEX_P4) G.st.tex_live_p4++;
			return i;
		}
	return -4;
}

int gxv_tex_create(unsigned w, unsigned h) { return gxv_tex_create_fmt(w, h, GXV_TEX_RGBA8); }

static void defer_block(TexMem *b)
{
	if (G.ndefer < MAXDEFER) { G.defer_frame[G.ndefer] = G.frame; G.deferred[G.ndefer++] = *b; b->base = NULL; }
	else { sceGxmFinish(G.ctx); tm_free(b); }
}

/* an update of a texture the GPU may still read takes a new generation; when the pools have no room for one, wait
   for the frames that read it and write in place, instead of dropping the update (a texture that stays stale until
   its next change is the same silent failure as a missing one). Not for a texture of the frame being recorded: its
   draws are not submitted yet. Returns 1 when the GPU is done with it. */
static int wait_gpu_done(Tex *t)
{
	if (G.in_frame && t->last_frame >= G.frame) return 0;
	wait_completed(t->last_frame + 1);
	G.st.tex_update_waits++;
	t->last_frame = ~0u;
	return 1;
}

int gxv_tex_update(int h, const void *rgba8, unsigned pitch)
{
	if (h <= 0 || h >= MAXTEX || !G.tex[h].live || !rgba8 || G.tex[h].rt || G.tex[h].alias) return -1;   /* v1.10 */
	SceUInt64 t0 = now_us();
	Tex *t = &G.tex[h];
	if (t->last_frame != ~0u && t->last_frame >= completed()) {   /* GPU may still read it (this or an in-flight frame) */
		TexMem nb;
		if (tm_alloc(t->stride * t->h, &nb) < 0) {
			if (!wait_gpu_done(t)) return -2;   /* no memory for a new generation: in place once the GPU is done */
		} else {
			defer_block(&t->mem);
			t->mem = nb;
			if (sceGxmTextureInitLinear(&t->t, t->mem.base, tex_gxm_fmt(t->fmt), t->w, t->h, 0) < 0) return -3;
			if (t->fmt != GXV_TEX_RGBA8 && sceGxmTextureSetPalette(&t->t, t->pal.base) < 0) return -3;   /* v1.9: keep palette */
			t->last_frame = ~0u;
		}
	}
	unsigned rb = tex_row_bytes(t->fmt, t->w);
	for (unsigned y = 0; y < t->h; y++)
		memcpy((uint8_t *)t->mem.base + y * t->stride, (const uint8_t *)rgba8 + y * pitch, rb);
	G.st.us_tex += (unsigned)(now_us() - t0);
	return 0;
}

int gxv_tex_palette(int h, const uint32_t *rgba8, unsigned n)
{
	if (h <= 0 || h >= MAXTEX || !G.tex[h].live || !rgba8 || G.tex[h].fmt == GXV_TEX_RGBA8) return -1;
	SceUInt64 t0 = now_us();
	Tex *t = &G.tex[h];
	unsigned ne = pal_entries(t->fmt);
	if (n > ne) n = ne;
	if (t->last_frame != ~0u && t->last_frame >= completed()) {   /* GPU may still read the old palette: new generation */
		TexMem np;
		if (tm_alloc(ne * 4u, &np) < 0) {
			if (!wait_gpu_done(t)) return -2;   /* no memory for a new generation: in place once the GPU is done */
		} else {
			defer_block(&t->pal);
			t->pal = np;
			t->last_frame = ~0u;
		}
	}
	memcpy(t->pal.base, rgba8, n * 4u);
	if (n < ne) memset((uint32_t *)t->pal.base + n, 0, (ne - n) * 4u);
	int r = sceGxmTextureSetPalette(&t->t, t->pal.base);
	G.st.us_tex += (unsigned)(now_us() - t0);
	return r < 0 ? -3 : 0;
}

void gxv_tex_destroy(int h)
{
	if (h <= 0 || h >= MAXTEX || !G.tex[h].live || G.tex[h].alias) return;
	Tex *t = &G.tex[h];
	if (t->rt) {   /* v1.10: render texture - render target and depth go now (the GPU may still read the colour: deferred) */
		RttSlot *e = &G.rts[t->rt - 1];
		if (G.in_rt == h) return;   /* never while it is being rendered */
		if (t->last_frame != ~0u && t->last_frame >= completed()) sceGxmFinish(G.ctx);
		sceGxmDestroyRenderTarget(e->grt);
		if (e->depth) block_free(&e->dmem);
		memset(e, 0, sizeof *e);
		G.st.rt_live--;
	}
	int busy = t->last_frame != ~0u && t->last_frame >= completed();
	if (busy) defer_block(&t->mem); else tm_free(&t->mem);
	if (t->pal.base) { if (busy) defer_block(&t->pal); else tm_free(&t->pal); }   /* v1.9 */
	if (t->fmt == GXV_TEX_P8) G.st.tex_live_p8--;
	if (t->fmt == GXV_TEX_P4) G.st.tex_live_p4--;
	t->live = 0;
	G.st.tex_live--;
}

/* ---- v1.10 render-to-texture */
static void scene_state(unsigned w, unsigned h)
{
	if (w == W && h == H && G.vw > 0)   /* the frame with a view rectangle */
		sceGxmSetViewport(G.ctx, G.vx + G.vw / 2.f, G.vw / 2.f, G.vy + G.vh / 2.f, -(G.vh / 2.f), 0.5f, 0.5f);
	else sceGxmSetViewport(G.ctx, w / 2.f, w / 2.f, h / 2.f, -(h / 2.f), 0.5f, 0.5f);
	sceGxmSetCullMode(G.ctx, SCE_GXM_CULL_NONE);
	sceGxmSetVertexProgram(G.ctx, G.vp);
	G.cur_vp = G.vp;
	G.C.valid = 0;
}

void gxv_rt_keep_depth(int on) { G.keep_depth = on ? 1 : 0; }

void gxv_set_view(int x, int y, int w, int h)
{
	if (w <= 0 || h <= 0 || x < 0 || y < 0 || x + w > W || y + h > H) { G.nvx = G.nvy = G.nvw = G.nvh = 0; return; }
	G.nvx = x; G.nvy = y; G.nvw = w; G.nvh = h;
}

int gxv_grab(int rt)
{
	if (!G.in_frame || G.in_rt || rt <= 0 || rt >= MAXTEX || !G.tex[rt].live || !G.tex[rt].rt) return -1;
	int r = gxv_rt_begin(rt, 0, 0);
	if (r < 0) return r;
	int ft = gxv_frame_tex();
	float u0 = 0, v0 = 0, u1 = 1, v1 = 1;
	if (G.vw > 0) { u0 = (float)G.vx / W; v0 = (float)G.vy / H; u1 = (float)(G.vx + G.vw) / W; v1 = (float)(G.vy + G.vh) / H; }
	float gw = (float)G.cfg.guest_w, gh = (float)G.cfg.guest_h;
	GxvVert q[6] = {{0, 0, .5f, 1, 0xffffffffu, u0, v0, 1}, {gw, 0, .5f, 1, 0xffffffffu, u1, v0, 1}, {gw, gh, .5f, 1, 0xffffffffu, u1, v1, 1},
		{0, 0, .5f, 1, 0xffffffffu, u0, v0, 1}, {gw, gh, .5f, 1, 0xffffffffu, u1, v1, 1}, {0, gh, .5f, 1, 0xffffffffu, u0, v1, 1}};
	GxvState st;
	memset(&st, 0, sizeof st);
	st.tex = ft; st.linear = 1; st.addr_u = st.addr_v = GXV_ADDR_CLAMP; st.atest = GXV_AT_ALWAYS; st.color_write = 1;
	r = ft > 0 ? gxv_draw(GXV_TRIANGLES, q, 6, &st) : ft;
	int e = gxv_rt_end();
	return r < 0 ? r : e;
}

int gxv_rt_create(unsigned w, unsigned h, unsigned flags)
{
	if (!G.init || !w || !h || w > 2048 || h > 2048) return -1;
	int ri = -1;
	for (int i = 0; i < MAXRT; i++) if (!G.rts[i].live) { ri = i; break; }
	if (ri < 0) return -4;
	int th = gxv_tex_create_fmt(w, h, GXV_TEX_RGBA8);
	if (th <= 0) return th;
	Tex *t = &G.tex[th];
	RttSlot *e = &G.rts[ri];
	memset(e, 0, sizeof *e);
	e->dmem.uid = -1;
	e->w = w; e->h = h; e->tex = th;
	SceGxmRenderTargetParams rp;
	memset(&rp, 0, sizeof rp);
	rp.width = w; rp.height = h; rp.scenesPerFrame = 4; rp.multisampleMode = SCE_GXM_MULTISAMPLE_NONE; rp.driverMemBlock = -1;
	int r = sceGxmCreateRenderTarget(&rp, &e->grt);
	if (r >= 0) r = sceGxmColorSurfaceInit(&e->cs, SCE_GXM_COLOR_FORMAT_A8B8G8R8, SCE_GXM_COLOR_SURFACE_LINEAR,
		SCE_GXM_COLOR_SURFACE_SCALE_NONE, SCE_GXM_OUTPUT_REGISTER_SIZE_32BIT, w, h, t->stride / 4u, t->mem.base);
	if (r >= 0 && (flags & GXV_RT_DEPTH)) {
		unsigned dw = ALIGN(w, SCE_GXM_TILE_SIZEX), dh = ALIGN(h, SCE_GXM_TILE_SIZEY);
		r = block_alloc(&e->dmem, SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, 4 * dw * dh, K_GPU);
		if (r >= 0) r = sceGxmDepthStencilSurfaceInit(&e->ds, SCE_GXM_DEPTH_STENCIL_FORMAT_S8D24, SCE_GXM_DEPTH_STENCIL_SURFACE_TILED, dw,
			e->dmem.base, NULL);
		if (r >= 0) { sceGxmDepthStencilSurfaceSetBackgroundDepth(&e->ds, G.cfg.clear_depth); e->depth = 1; }
	}
	if (r < 0) {
		if (e->grt) sceGxmDestroyRenderTarget(e->grt);
		if (e->dmem.uid >= 0) block_free(&e->dmem);
		memset(e, 0, sizeof *e);
		gxv_tex_destroy(th);
		G.st.last_error = r;
		return -3;
	}
	e->live = 1;
	t->rt = ri + 1;
	G.st.rt_live++;
	return th;
}

int gxv_rt_begin(int th, uint32_t clear_rgba, int clear)
{
	if (!G.in_frame || G.in_rt || th <= 0 || th >= MAXTEX || !G.tex[th].live || !G.tex[th].rt) return -1;
	RttSlot *e = &G.rts[G.tex[th].rt - 1];
	int r = flush_batch();
	if (r < 0) return r;
	r = sceGxmEndScene(G.ctx, NULL, NULL);   /* the frame scene so far (no notification: the frame is not done) */
	if (r < 0) { G.st.last_error = r; return r; }
	r = sceGxmBeginScene(G.ctx, 0, e->grt, NULL, NULL, NULL, &e->cs, e->depth ? &e->ds : NULL);
	if (r < 0) {   /* resume the frame so the caller can go on */
		G.st.last_error = r;
		sceGxmBeginScene(G.ctx, 0, G.rt, NULL, NULL, G.sync[G.back], &G.surf[G.back], &G.ds_resume);
		scene_state(W, H);
		return r;
	}
	G.in_rt = th;
	G.cur_msaa = SCE_GXM_MULTISAMPLE_NONE;
	G.tex[th].last_frame = G.frame;   /* written by the GPU in this frame: deferred frees */
	G.st.rt_scenes++;
	scene_state(e->w, e->h);
	if (clear) gxv_clear(clear_rgba, 1, e->depth, G.cfg.clear_depth);
	return 0;
}

int gxv_rt_end(void)
{
	if (!G.in_frame || !G.in_rt) return -1;
	int r = flush_batch();
	if (r < 0) G.st.last_error = r;
	r = sceGxmEndScene(G.ctx, NULL, NULL);
	if (r < 0) G.st.last_error = r;
	G.in_rt = 0;
	G.cur_msaa = G.msaa;
	r = sceGxmBeginScene(G.ctx, 0, G.rt, NULL, NULL, G.sync[G.back], &G.surf[G.back], &G.ds_resume);
	if (r < 0) { G.st.last_error = r; G.in_frame = 0; return r; }
	scene_state(W, H);
	return 0;
}

int gxv_frame_tex(void)
{
	if (!G.in_frame) return -1;
	Tex *t;
	if (G.frame_tex <= 0) {
		int h = -1;
		for (int i = 1; i < MAXTEX; i++) if (!G.tex[i].live) { h = i; break; }
		if (h < 0) return -4;
		t = &G.tex[h];
		memset(t, 0, sizeof *t);
		t->live = 1; t->alias = 1; t->w = W; t->h = H; t->stride = STRIDE * 4; t->fmt = GXV_TEX_RGBA8;
		G.frame_tex = h;
	}
	t = &G.tex[G.frame_tex];
	t->mem.base = G.disp[G.back].base;
	t->last_frame = G.frame;
	if (sceGxmTextureInitLinearStrided(&t->t, t->mem.base, SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR, W, H, STRIDE * 4) < 0) return -3;
	return G.frame_tex;
}

int gxv_readback(void *dst)
{
	if (G.presented < 0 || !dst) return -1;
	wait_completed(G.frame);   /* the presented frame (G.frame - 1) is done when notification >= G.frame */
	memcpy(dst, G.disp[G.presented].base, 4 * W * H);
	return 4 * W * H;
}

void gxv_stats(GxvStats *out)
{
	if (!out) return;
	*out = G.st;
	out->us_cb = cb_us;
	out->flips = cb_flips;
	out->vblanks = cb_vc1 - cb_vc0;
}

unsigned gxv_epoch(void) { return G.frame; }
unsigned gxv_gpu_done_epoch(void) { return completed(); }

/* ---- internal API for gxv3d (gxv_int.h) ---- */
SceGxmContext *gxvi_ctx(void) { return G.ctx; }
SceGxmShaderPatcher *gxvi_patcher(void) { return G.patcher; }
int gxvi_in_frame(void) { return G.in_frame; }
int gxvi_flush(void) { return flush_batch(); }
void gxvi_set_vp(SceGxmVertexProgram *vp) { if (G.cur_vp != vp) { sceGxmSetVertexProgram(G.ctx, vp); G.cur_vp = vp; } }
int gxvi_apply(const GxvState *s, unsigned vpi, const void *vgxp)
{
	int textured = s->tex > 0 && s->tex < MAXTEX && G.tex[s->tex].live;
	if (textured) G.tex[s->tex].last_frame = G.frame;
	return apply_state(s, textured ? G.tex[s->tex].t : G.white_tex, 0, vpi, vgxp);
}
const uint16_t *gxvi_seq_idx(void) { return (const uint16_t *)G.idx.base; }
void *gxvi_arena_base(void) { return G.arena.base; }
void *gxvi_frame_alloc(unsigned bytes, unsigned *off)
{
	if (!G.in_frame) return NULL;
	unsigned o = ALIGN(G.arena_off, 16);
	if (o + bytes > G.arena_end || o + bytes < o) return NULL;
	G.arena_off = o + bytes;          /* a gxv batch in progress cannot append past this (start + n != cur) */
	*off = o;
	return (uint8_t *)G.arena.base + o;
}
void gxvi_drop(int rc) { note_drop(rc); }
void gxvi_count(unsigned draws, unsigned verts, unsigned gxm_draws, unsigned us)
{
	G.st.draws += draws; G.st.verts += verts; G.st.gxm_draws += gxm_draws; G.st.us_draw += us;
}
void gxvi_error(int rc) { G.st.last_error = rc; }
