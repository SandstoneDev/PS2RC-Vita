/* hle_vita.c - PS Vita platform layer of the PS2RC HLE runtime (hle/core/hle_plat.h) + the SELF entry point.
 *
 * Derived from PS2RC hle/host/hle_host.c (same authors, copied with provenance:
 * PROVENANCE.json). Changes against the host layer:
 *   - arguments: no command line on the Vita; read from <root>args.txt (one option per line, '#' comments), else
 *     built-in defaults (VITA_ROOT below: boot ELF, disc/, discmap.txt, session.log, --mainloop-limit 500)
 *   - contexts: <ucontext.h> is the PS2RC-Vita shim (inc/ucontext.h + vita_ucontext.S); host stacks are malloc'ed and
 *     clamped (the core asks for 256 MB / 64 MB NORESERVE host stacks; here VITA_STACK_MAIN / VITA_STACK_THREAD)
 *   - files: sceIoOpen / sceIoPread, opened on first read, at most VITA_MAX_OPEN open at once (LRU close)
 *   - time: sceKernelGetProcessTimeWide; pacing with sceKernelDelayThread
 *   - FPU: FPSCR round-toward-zero + flush-to-zero (the host sets FE_TOWARDZERO + MXCSR FTZ/DAZ)
 *   - no signals / dladdr / backtrace / setitimer: a watchdog thread writes <root>heartbeat.txt every 5 s and ends
 *     the process (exit 7) when no safe point was reached for --stuck-seconds; a crash is the system's crash report
 *   - no --psp-layout, no --frames / profiling files (they need the host raster PNG writer: left for later)
 */
#include <errno.h>
#include <fenv.h>
#include <malloc.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <ucontext.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/power.h>
static int vita_clock = 1;                   /* --clock 0|1: set the user-mode maximum clocks */
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/sysmodule.h>
#include <psp2/display.h>
#include "hle.h"
#include "hle_prof.h"
#include "hle_memcard.h"
#include "svc_pad.h"                                       /* the pad service (unmodified) */
#include "svc_life.h"
#include "vita_sampler.h"
#include "vita_cpuload.h"                            /* per-core / per-thread load */                             /* g_cur_fn sampler */

#ifndef VITA_ROOT                                    /* the data root (a development build may set its own) */
#define VITA_ROOT "ux0:data/PS2RCC001/"
#endif
#define VITA_STACK_MAIN   (4u << 20)          /* guest thread 1 (crt0 / main): host stack */

/* measured: the pack's settings file was never read on the Vita ("cfg keys 1 (no file)"): off the PSP hle_cfg.c finds
   ps2rc.cfg / ps2rc_dev.cfg through HLE_CFG_DIR in a constructor (host_load_early), before main. This constructor runs
   first (priority 101 < the default) and points it at <root> - the PSP port's tested settings (draw distance, far AI,
   camera reuse, x_pace ...) then apply as on the PSP; its x_ keys are exported to HLE_X_* by hle_cfg.c itself. */
__attribute__((constructor(101))) static void vita_cfg_dir(void)
{
    setenv("HLE_CFG_DIR", VITA_ROOT, 0);
    /* (PSP <-> Vita comparison): off the PSP hle_w3d.c defaults to mesh_guest=1 - the translated
       mesh node runs again after every atomic the back-end already drew, building a VU1 packet the HLE drops
       (mesh_node / the DMA flush / texcache on the Vita profile). The PSP port runs mesh_guest=0. Same here;
       --env HLE_MESH_GUEST=1 restores the host behaviour. */
    setenv("HLE_MESH_GUEST", "0", 0);
}
#define VITA_STACK_THREAD (512u << 10)        /* every other guest thread */
/* measured: every SELECT+R shot and the heartbeat failed with sceIoOpen 80010018 (EMFILE) from ~1 min of play: the disc
   layer kept up to 48 files open. 064: at most vita_max_open (HLE_VITA_MAX_OPEN, default 24; 48 = the old value). */
#define VITA_MAX_OPEN     vita_max_open
static int vita_max_open = 24;
int hle_plat_open_count(void);

/* the newlib heap (malloc): the 32 MiB guest window + IOP image + HLE buffers + host stacks; the main thread runs the
   scheduler and the boot */
#ifndef VITA_HEAP_MB
#define VITA_HEAP_MB 192                     /* proven on hardware; GPU memory is freed by smaller rings instead */
#endif
int _newlib_heap_size_user = VITA_HEAP_MB * 1024 * 1024;

/* free memory as the kernel reports it (user RW / CDRAM / phycont), for the log */
const char *vita_mem_line(void)
{
    static char b[160];
    SceKernelFreeMemorySizeInfo fi;
    fi.size = sizeof fi;
    if (sceKernelGetFreeMemorySize(&fi) < 0) return "free memory ?";
    struct mallinfo mi = mallinfo();              /* newlib heap: sbrk arena and bytes in use */
    snprintf(b, sizeof b, "free user %d KB cdram %d KB phycont %d KB; newlib arena %d KB used %d KB",
             fi.size_user >> 10, fi.size_cdram >> 10, fi.size_phycont >> 10, (int)(mi.arena >> 10),
             (int)(mi.uordblks >> 10));
    return b;
}
/* the main thread's stack; --stack carve takes the guest threads' host stacks from it, so a build that uses carve
   sets VITA_MAIN_STACK_MB (hle_defines) to the guest stacks it needs + its own frames */
#ifndef VITA_MAIN_STACK_MB
#define VITA_MAIN_STACK_MB 1
#endif
unsigned int sceUserMainThreadStackSize = VITA_MAIN_STACK_MB * 1024 * 1024;

_Static_assert(offsetof(ucontext_t, vfp) == 40 && offsetof(ucontext_t, fpscr) == 104 &&
               offsetof(ucontext_t, uc_stack) == 112, "vita_ucontext.S layout");

static FILE *logf_;
static uint64_t t0_us;
static int paced;
static const char *disc_usage_path;
static int stuck_seconds = 60;
static void early_note(const char *s);

/* ------------------------------------------------------------------ time */
double hle_host_seconds(void) { return (double)(sceKernelGetProcessTimeWide() - t0_us) / 1e6; }

static double pace_shift;
static int pace_aligned;
uint64_t hle_plat_pace_now_us(void)
{
    double n = hle_host_seconds() - pace_shift;
    return n > 0 ? (uint64_t)(n * 1e6) : 0u;
}
void hle_plat_pace_adjust(int64_t us) { pace_shift += (double)us / 1e6; }

/* 064: the host time the main loop slept in pacing (patch/hle_bl.c x_autocap: work = wall - sleep) */
volatile uint64_t vita_pace_slept_us;
void hle_plat_pace(uint64_t vtime)
{
    if (!paced) return;
    if (paced == 2) {
        if (!hle_mainloop_iters) return;
        if (!pace_aligned) {
            pace_aligned = 1;
            pace_shift = hle_host_seconds() - (double)vtime / EE_HZ;
            LOG("vita --paced-main: pacing from the main loop on (virtual %.3f s)\n", (double)vtime / EE_HZ);
        }
    }
    double due = (double)vtime / EE_HZ, now = hle_host_seconds() - pace_shift;
    if (due > now) {
        double t0 = hle_host_seconds();
        VITA_CURFN_PUSH(0xF0000001u); sceKernelDelayThread((SceUInt)((due - now) * 1e6)); VITA_CURFN_POP();
        vita_pace_slept_us += (uint64_t)((hle_host_seconds() - t0) * 1e6);
    }
}

/* ------------------------------------------------------------------ logging */
static int log_sync;                         /* --log-sync: flush after every write (crash diagnosis) */
void hle_plat_log_write(const char *s, size_t n) { if (logf_) { fwrite(s, 1, n, logf_); if (log_sync) fflush(logf_); } }
void hle_plat_log_flush(void) { if (logf_) fflush(logf_); }
void hle_plat_milestone(const char *line) { (void)line; hle_plat_log_flush(); }
void hle_plat_result_line(const char *line) { (void)line; hle_plat_log_flush(); }
int hle_plat_shot(const char *tag, char *why, unsigned why_n)
{
    (void)tag;
    if (why && why_n) snprintf(why, why_n, "vita: no screen yet (P2: render none)");
    return -1;
}

/* ------------------------------------------------------------------ screen (P3 step A: the host raster's frame) */
/* two 960x544 A8B8G8R8 frame buffers in CDRAM; the guest frame (RGBA8, e.g. 640x448) is scaled with nearest
   sampling to the screen height and centred (777x544 for 640x448); the flip is queued for the next VBlank */
int vita_present_every = 1;
extern int vita_screen_gxv, vita_shot_every, vita_shot_max, vita_show_fps, vita_gx_arena_mb;
int vita_g3d_ring_mb = 1;                      /* --g3d-ring-mb: gxv3d per-frame ring (x3); 4 was used earlier */   /* hle_raster_vita.c */
extern const char *svc_mcfs_root;              /* svc_mcfs.c: memory card folder (NULL = no card) */
static int pad_live;                           /* --pad-live: the Vita controls (svc_pad) instead of the script */
static uint32_t *disp_buf[2];
static int disp_cur, disp_failed;
static uint64_t disp_frames;
#define DISP_W 960
#define DISP_H 544
static uint32_t *disp_alloc(void)
{
    SceUID uid = sceKernelAllocMemBlock("ps2rc_fb", SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, 2u << 20, NULL);
    void *b = NULL;
    if (uid < 0 || sceKernelGetMemBlockBase(uid, &b) < 0) return NULL;
    memset(b, 0, 2u << 20);
    return (uint32_t *)b;
}
void hle_plat_present(const uint8_t *rgba, int w, int h)
{
    if (disp_failed || w <= 0 || h <= 0) return;
    if (!disp_buf[0]) {
        disp_buf[0] = disp_alloc();
        disp_buf[1] = disp_alloc();
        if (!disp_buf[0] || !disp_buf[1]) { disp_failed = 1; LOG("vita screen: frame buffer alloc FAILED\n"); return; }
        LOG("vita screen: frame buffers %p %p (CDRAM), guest frame %dx%d\n", (void *)disp_buf[0], (void *)disp_buf[1], w, h);
    }
    uint32_t *d = disp_buf[disp_cur];
    int dw = DISP_H * w / h;
    if (dw > DISP_W) dw = DISP_W;
    int x0 = (DISP_W - dw) / 2;
    const uint32_t *s = (const uint32_t *)rgba;
    for (int y = 0; y < DISP_H; y++) {
        const uint32_t *srow = s + (size_t)(y * h / DISP_H) * w;
        uint32_t *drow = d + (size_t)y * DISP_W + x0;
        for (int x = 0; x < dw; x++) drow[x] = srow[x * w / dw] | 0xFF000000u;
    }
    SceDisplayFrameBuf fbp;
    memset(&fbp, 0, sizeof fbp);
    fbp.size = sizeof fbp;
    fbp.base = d;
    fbp.pitch = DISP_W;
    fbp.pixelformat = SCE_DISPLAY_PIXELFORMAT_A8B8G8R8;
    fbp.width = DISP_W;
    fbp.height = DISP_H;
    int rc = sceDisplaySetFrameBuf(&fbp, SCE_DISPLAY_SETBUF_NEXTFRAME);
    if (rc < 0 && !disp_failed) { disp_failed = 1; LOG("vita screen: sceDisplaySetFrameBuf %08x\n", (unsigned)rc); return; }
    disp_cur ^= 1;
    if (++disp_frames <= 3 || (disp_frames & 255) == 0)
        LOG("vita screen: frame %llu shown (vtime %.3f s, host %.1f s)\n", (unsigned long long)disp_frames,
            (double)hle_vtime / EE_HZ, hle_host_seconds());
}

/* ------------------------------------------------------------------ profiler / input */
int hle_plat_hw_totals(uint64_t tot[20], uint64_t *us) { (void)tot; (void)us; return 0; }
int hle_plat_hw_door(uint32_t raw[20]) { (void)raw; return 0; }
void *hle_plat_prof_alloc(size_t n) { return malloc(n); }
int hle_plat_write_file(const char *name, const void *data, size_t n)
{
    char p[256];
    snprintf(p, sizeof p, VITA_ROOT "%s", name);
    FILE *f = fopen(p, "wb");
    if (!f) return -1;
    size_t w = fwrite(data, 1, n, f);
    return fclose(f) == 0 && w == n ? 0 : -1;
}

/* input: as the host - nothing pressed unless --pad "T0-T1:MASK[@XX,YY],..." (virtual seconds, PS2 bits active high).
   The physical pad (sceCtrl) comes with the interactive build, not with the P2 boot check (deterministic runs). */
#define MAX_PAD_EV 32
static struct { double t0, t1; uint16_t m; int lx, ly; } pad_ev[MAX_PAD_EV];
static int n_pad_ev;
static void pad_script(const char *s)
{
    while (*s && n_pad_ev < MAX_PAD_EV) {
        double a, b;
        unsigned m, x, y;
        int n = 0;
        if (sscanf(s, "%lf-%lf:%x%n", &a, &b, &m, &n) != 3) break;
        pad_ev[n_pad_ev].t0 = a;
        pad_ev[n_pad_ev].t1 = b;
        pad_ev[n_pad_ev].m = (uint16_t)m;
        pad_ev[n_pad_ev].lx = pad_ev[n_pad_ev].ly = -1;
        s += n;
        if (*s == '@' && sscanf(s, "@%x,%x%n", &x, &y, &n) == 2) {
            pad_ev[n_pad_ev].lx = (int)(x & 0xFF);
            pad_ev[n_pad_ev].ly = (int)(y & 0xFF);
            s += n;
        }
        n_pad_ev++;
        if (*s == ',') s++;
    }
}

/* the clocks again after a resume from sleep (the system restores its defaults; ports re-set them):
   every ~5 s compare the ARM clock with 444 MHz and re-set the four clocks if --clock 1 and it dropped */
static void vita_clock_keep(void)
{
    static double next;
    double now = hle_host_seconds();
    if (!vita_clock || now < next) return;
    next = now + 5.0;
    int a = scePowerGetArmClockFrequency();
    if (a >= 444) return;
    int ra = scePowerSetArmClockFrequency(444), rb = scePowerSetBusClockFrequency(222),
        rg = scePowerSetGpuClockFrequency(222), rx = scePowerSetGpuXbarClockFrequency(166);
    LOG("vita: clocks dropped to cpu %d MHz (resume?) - set 444/222/222/166 again, rc %d %d %d %d\n", a, ra, rb, rg, rx);
}
uint16_t hle_plat_pad_read(uint8_t sticks[4])
{
    if (pad_live) {                               /* once per guest frame: lifecycle, controls, fps toggle */
        svc_life_poll();
        vita_clock_keep();
        uint16_t m = svc_pad_vita_read(sticks);
        static uint16_t prev;
        const uint16_t lrsel = 0x0001u | 0x0400u | 0x0800u;    /* SELECT + L1 + R1 (PS2 bits, active high) */
        /* SELECT + L alone (no R: SELECT + R is the screenshot) toggles the counter too */
        const uint16_t lsel = 0x0001u | 0x0400u, lsel_mask = 0x0001u | 0x0400u | 0x0800u;
        if ((m & lsel_mask) == lsel && (prev & lsel_mask) != lsel) {
            vita_show_fps = !vita_show_fps;
            LOG("fps counter %s (SELECT+L, frame %llu)\n", vita_show_fps ? "on" : "off", (unsigned long long)hle_frame);
        }
        (void)lrsel;                              /* L+R+SELECT dropped (it fired after SELECT+L and SELECT+R) */
        prev = m;
        /* our combos SELECT+L (fps counter) / SELECT+R (screenshot) do not
           reach the game (SELECT = camera, L1 = action, R1 = aim): from the frame both are held until SELECT, L1 and R1
           are all released, those three bits are cleared. ps2rc.cfg pad_combo_block=0: passed through (the old way). */
        static int cb_on = -1, cb_latch;
        if (cb_on < 0) {
            const char *hle_cfg_get(const char *key);
            const char *v = hle_cfg_get("pad_combo_block");
            cb_on = v && *v ? atoi(v) != 0 : 1;
            LOG("vita pad: pad_combo_block=%d (SELECT+L / SELECT+R %s the game)\n", cb_on, cb_on ? "kept from" : "passed to");
        }
        if (cb_on) {
            if ((m & 0x0001u) && (m & 0x0C00u)) cb_latch = 1;
            if (cb_latch) {
                if (!(m & 0x0C01u)) cb_latch = 0;
                else m &= (uint16_t)~0x0C01u;
            }
        }
        return m;
    }
    double t = (double)hle_vtime / EE_HZ;
    uint16_t m = 0;
    for (int i = 0; i < n_pad_ev; i++)
        if (t >= pad_ev[i].t0 && t < pad_ev[i].t1) {
            m |= pad_ev[i].m;
            if (pad_ev[i].lx >= 0) { sticks[2] = (uint8_t)pad_ev[i].lx; sticks[3] = (uint8_t)pad_ev[i].ly; }
        }
    static uint16_t last;
    static uint8_t last_lx = 0x80, last_ly = 0x80;
    if (m != last || sticks[2] != last_lx || sticks[3] != last_ly)
        LOG("pad (script): buttons %04x left stick %02x,%02x at vtime %.3f s, frame %llu\n", m, sticks[2], sticks[3],
            t, (unsigned long long)hle_frame);
    last = m;
    last_lx = sticks[2];
    last_ly = sticks[3];
    return m;
}

/* ------------------------------------------------------------------ stacks / coroutines */
static size_t stack_clamp(size_t size)
{
    if (size >= HLE_STACK_MAIN) return VITA_STACK_MAIN;
    if (size > VITA_STACK_THREAD) return VITA_STACK_THREAD;
    return size;
}

#define STACK_PAINT 0xA5u
/* --stack memblock: host stacks are sceKernelAllocMemBlock blocks; --stack carve: they are carved from the stack of
   the thread that asks for them. Why carve: the kernel checks sp against the calling thread's own stack on a system
   call, so a coroutine running on the asm backend (vita_ucontext.S, no SceFiber) crashes at its first system call
   when its stack came from memalign or a memory block; a stack inside the thread's own stack passes. (SceFiber
   registers its stack with the kernel, so the fiber backend works with any of the three.) */
enum { STACK_MEMALIGN, STACK_MEMBLOCK, STACK_CARVE };
static int stack_memblock;
#define CARVE_THREADS 4
#define CARVE_RESERVE (256u << 10)          /* the thread's own frames, above the carved stacks */
static struct { SceUID th; uint8_t *cur, *end; } carve_tab[CARVE_THREADS];
static void *stack_carve(size_t size)
{
    SceUID me = sceKernelGetThreadId();
    int i;
    for (i = 0; i < CARVE_THREADS && carve_tab[i].th && carve_tab[i].th != me; i++) ;
    if (i == CARVE_THREADS) return NULL;
    if (!carve_tab[i].th) {                 /* first request of this thread: its stack from the bottom up */
        SceKernelThreadInfo ti;
        memset(&ti, 0, sizeof ti);
        ti.size = sizeof ti;
        if (sceKernelGetThreadInfo(me, &ti) < 0 || ti.stackSize <= (int)CARVE_RESERVE) return NULL;
        uint8_t *lo = (uint8_t *)ti.stack, *sp = (uint8_t *)__builtin_frame_address(0);
        uint8_t *end = lo + ti.stackSize - CARVE_RESERVE;
        if (sp - (64u << 10) < end) end = sp - (64u << 10);   /* never into frames already in use */
        if (end <= lo) return NULL;
        carve_tab[i].th = me;
        carve_tab[i].cur = (uint8_t *)(((uintptr_t)lo + 15u) & ~(uintptr_t)15u);
        carve_tab[i].end = end;
        LOG("vita stacks: thread %08x carves guest stacks from %u KB of its stack\n", (unsigned)me,
            (unsigned)((end - lo) >> 10));
    }
    size = (size + 15u) & ~(size_t)15u;
    if ((size_t)(carve_tab[i].end - carve_tab[i].cur) < size) return NULL;
    void *p = carve_tab[i].cur;
    carve_tab[i].cur += size;
    return p;
}
static void *stack_raw(size_t size, int memblock)
{
    if (memblock == STACK_CARVE) {
        void *p = stack_carve(size);
        if (p) return p;
        LOG("vita stacks: no room to carve %u KB from this thread's stack: memalign instead%s\n", (unsigned)(size >> 10),
            vita_uc_backend ? "" : " (asm backend: a system call from this stack will crash)");
        return memalign(16, size);
    }
    if (!memblock) return memalign(16, size);
    SceUID uid = sceKernelAllocMemBlock("ps2rc_stack", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW, (size + 4095u) & ~4095u, NULL);
    void *b = NULL;
    if (uid < 0 || sceKernelGetMemBlockBase(uid, &b) < 0) return NULL;
    return b;
}
void *hle_plat_stack_alloc(size_t size)
{
    size = stack_clamp(size);
    void *p = stack_raw(size, stack_memblock);
    if (!p) { LOG("FATAL: no memory for a %zu-byte host stack\n", size); hle_exit(4); }
    memset(p, STACK_PAINT, size);                           /* painted: hle_plat_stack_used */
    return p;
}

size_t hle_plat_stack_used(void *stack, size_t size)
{
    size = stack_clamp(size);
    const uint8_t *b = (const uint8_t *)stack;
    size_t i = 0;
    while (i < size && b[i] == STACK_PAINT) i++;
    return size - i;
}

void hle_plat_ctx_make(hle_hostctx *ctx, void *stack, size_t size, void (*fn)(void))
{
    getcontext(ctx);
    ctx->uc_stack.ss_sp = stack;
    ctx->uc_stack.ss_size = stack_clamp(size);
    ctx->uc_link = NULL;
    makecontext(ctx, fn, 0);
}

/* g_cur_fn (fidst) belongs to the guest thread: kept across the switch (resumed here = this context again) */
void hle_plat_ctx_swap(hle_hostctx *save, hle_hostctx *load)
{
    uint32_t f = &g_cur_fn ? g_cur_fn : 0u;
    swapcontext(save, load);
    if (&g_cur_fn) g_cur_fn = f;
}

void vita_ucontext_fail(const char *what, int rc)
{
    char b[128];
    snprintf(b, sizeof b, "FATAL: %s failed %08x\n", what, (unsigned)rc);
    early_note(b);
    LOG("%s", b);
    hle_plat_log_flush();
    for (;;) sceKernelExitProcess(6);
}

void vita_ucontext_returned(void)
{
    LOG("FATAL: a host context function returned\n");
    hle_set_exit_reason("host context returned");
    hle_exit(6);
    for (;;) sceKernelExitProcess(6);
}

void *hle_plat_big_alloc(size_t size)
{
    void *p = calloc(1, size);
    if (!p) { LOG("FATAL: out of memory (%zu bytes)\n", size); hle_exit(4); }
    return p;
}

/* ------------------------------------------------------------------ files (read-only; opened on first use) */
#define MAX_FILES 1024
static struct { char *path; SceUID fd; uint64_t last; } files[MAX_FILES];
static int nfiles, nopen;
static uint64_t use_clock;

static SceUID file_fd(int h)
{
    if (files[h].fd >= 0) { files[h].last = ++use_clock; return files[h].fd; }
    if (nopen >= VITA_MAX_OPEN) {                            /* close the least recently used */
        int lru = -1;
        for (int i = 0; i < nfiles; i++)
            if (files[i].fd >= 0 && (lru < 0 || files[i].last < files[lru].last)) lru = i;
        if (lru >= 0) { sceIoClose(files[lru].fd); files[lru].fd = -1; nopen--; }
    }
    SceUID fd = sceIoOpen(files[h].path, SCE_O_RDONLY, 0);
    if (fd < 0) {
        static int warned;
        if (!warned++) LOG("vita io: disc sceIoOpen %s failed %08x (%d of ours open)\n", files[h].path, (unsigned)fd, nopen);
        return fd;
    }
    files[h].fd = fd;
    files[h].last = ++use_clock;
    nopen++;
    return fd;
}

int hle_plat_open_count(void) { return nopen; }

int hle_plat_open(const char *path)
{
    static int env_done;
    if (!env_done) {
        env_done = 1;
        const char *e = getenv("HLE_VITA_MAX_OPEN");
        if (e && *e && atoi(e) >= 4) vita_max_open = atoi(e);
        LOG("vita io: at most %d disc files open at once (HLE_VITA_MAX_OPEN)\n", vita_max_open);
    }
    if (nfiles >= MAX_FILES) return -1;
    SceIoStat st;
    if (sceIoGetstat(path, &st) < 0) return -1;              /* the host open() fails for a missing file too */
    files[nfiles].path = strdup(path);
    files[nfiles].fd = -1;
    return nfiles++;
}

int64_t hle_plat_pread(int h, uint64_t off, void *dst, uint32_t n)
{
    if (h < 0 || h >= nfiles) return -1;
    SceUID fd = file_fd(h);
    if (fd < 0) return -1;
    return sceIoPread(fd, dst, n, (SceOff)off);
}

int64_t hle_plat_size(int h)
{
    if (h < 0 || h >= nfiles) return -1;
    SceIoStat st;
    if (sceIoGetstat(files[h].path, &st) < 0) return -1;
    return st.st_size;
}

const char *hle_plat_disc_root(void) { return ""; }

/* posix_memalign: declared by newlib-vita's <stdlib.h>, not in its library (hle_w3d_me.c and others use it) */
int posix_memalign(void **out, size_t align, size_t n)
{
    void *p = memalign(align < sizeof(void *) ? sizeof(void *) : align, n);
    if (!p) return ENOMEM;
    *out = p;
    return 0;
}

/* timegm (newlib-vita has none; inc/vita_compat.h declares it): UTC broken-down time -> seconds since 1970 */
time_t timegm(struct tm *tm)
{
    static const int cum[12] = {0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334};
    long y = tm->tm_year + 1900L, m = tm->tm_mon;
    y += m / 12; m %= 12; if (m < 0) { m += 12; y--; }
    long leaps = (y - 1) / 4 - (y - 1) / 100 + (y - 1) / 400 - (1969 / 4 - 1969 / 100 + 1969 / 400);
    long days = (y - 1970) * 365 + leaps + cum[m] + (m > 1 && ((y % 4 == 0 && y % 100 != 0) || y % 400 == 0)) +
                tm->tm_mday - 1;
    return (time_t)(((days * 24 + tm->tm_hour) * 60 + tm->tm_min) * 60 + tm->tm_sec);
}

/* ------------------------------------------------------------------ diagnostics */
const char *hle_plat_fn_name(void *pc) { (void)pc; return NULL; }
void hle_plat_backtrace(void) { LOG("host backtrace: not available on the Vita build\n"); }
/* who traps (hle.memtrap ~6 ms/frame, ~2000 traps/frame): a small histogram of (host return address, MMIO
   address); every 30 s the top entries go to the log with this function's own runtime address, so the offline map
   (nm ps2rc_vita.elf: this function's link address) turns each ra into the translated function that polls */
#define NM_N 256
static struct { uintptr_t ra; uint32_t a; uint32_t n; } nm_tab[NM_N];
static uint64_t nm_total, nm_lost;
static double nm_last;
static void note_mmio_dump(void)
{
    LOG("vita mmio traps: %llu total (%llu not in the table); note_mmio at %p; top:", (unsigned long long)nm_total,
        (unsigned long long)nm_lost, (void *)hle_plat_note_mmio);
    for (int k = 0; k < 12; k++) {
        int best = -1;
        for (int i = 0; i < NM_N; i++)
            if (nm_tab[i].n && !(nm_tab[i].n & 0x80000000u) && (best < 0 || nm_tab[i].n > nm_tab[best].n)) best = i;
        if (best < 0) break;
        LOG(" %p/%08x x%u", (void *)nm_tab[best].ra, nm_tab[best].a, nm_tab[best].n);
        nm_tab[best].n |= 0x80000000u;                       /* mark as printed */
    }
    LOG("\n");
    for (int i = 0; i < NM_N; i++) nm_tab[i].n &= 0x7FFFFFFFu;
}
void hle_plat_note_mmio(void *ra, uint32_t a)
{
    nm_total++;
    unsigned h = (unsigned)(((uintptr_t)ra >> 1) ^ a * 2654435761u) & (NM_N - 1);
    for (int p = 0; p < 8; p++) {
        unsigned i = (h + (unsigned)p) & (NM_N - 1);
        if (nm_tab[i].n && nm_tab[i].ra == (uintptr_t)ra && nm_tab[i].a == a) { nm_tab[i].n++; goto done; }
        if (!nm_tab[i].n) { nm_tab[i].ra = (uintptr_t)ra; nm_tab[i].a = a; nm_tab[i].n = 1; goto done; }
    }
    nm_lost++;
done:
    if ((nm_total & 1023u) == 0) {
        double t = hle_host_seconds();
        if (t - nm_last >= 30.0) { nm_last = t; note_mmio_dump(); }
    }
}
__attribute__((noinline)) void hle_alias_check(uint32_t a) { (void)a; }

void hle_plat_exit(int code)
{
    hle_disc_usage_dump(disc_usage_path);
    if (logf_) { fflush(logf_); fclose(logf_); logf_ = NULL; }
    sceKernelExitProcess(code);
    for (;;) sceKernelDelayThread(1000000);
}

/* ------------------------------------------------------------------ watchdog thread: heartbeat + stuck guard */
static void heartbeat(const char *state)
{
#ifdef VITA_RELEASE
    (void)state;                                             /* release: no heartbeat file (the stuck guard stays) */
    return;
#endif
    char b[320];                                             /* integers only: no float printf on this thread */
    int n = snprintf(b, sizeof b, "%s host_ms %llu vtime_ms %llu frame %llu mainloop %llu syscalls %llu progress %llu "
                     "where %08x thread %d\n", state,
                     (unsigned long long)((sceKernelGetProcessTimeWide() - t0_us) / 1000u),
                     (unsigned long long)(hle_vtime / (EE_HZ / 1000)),
                     (unsigned long long)hle_frame, (unsigned long long)hle_mainloop_iters,
                     (unsigned long long)hle_stat_syscalls, (unsigned long long)hle_progress, (unsigned)hle_where,
                     hle_cur ? hle_cur->id : -1);
    SceUID fd = sceIoOpen(VITA_ROOT "heartbeat.txt", SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
    if (fd >= 0) { sceIoWrite(fd, b, n > 0 && n < (int)sizeof b ? n : (int)strlen(b)); sceIoClose(fd); }
    else { static int warned; if (!warned++) LOG("vita io: heartbeat sceIoOpen failed %08x (%d disc files of ours open)\n", (unsigned)fd, nopen); }
}

static int heartbeat_ms = 5000;              /* --heartbeat-ms N */
static int watchdog_thread(SceSize args, void *argp)
{
    (void)args; (void)argp;
    early_note("watchdog thread up\n");
    heartbeat("start");
    early_note("watchdog first heartbeat written\n");
    uint64_t last = 0;
    double last_change = 0;
    for (int tick = 0;; tick++) {
        sceKernelDelayThread(heartbeat_ms < 1000 ? (SceUInt)heartbeat_ms * 1000u : 1000000u);
        double now = hle_host_seconds();
        if (hle_progress != last) { last = hle_progress; last_change = now; }
        int stuck = now - last_change >= stuck_seconds;
        int every = heartbeat_ms < 1000 ? 1 : heartbeat_ms / 1000;
        if (tick % every == 0 || stuck) heartbeat(stuck ? "STUCK" : "alive");
        if (stuck || now >= hle_max_seconds + 30) {
            heartbeat(stuck ? "WATCHDOG guest code stuck, exit 7" : "WATCHDOG past the time limit, exit 7");
            sceKernelExitProcess(7);                         /* the log keeps what was flushed */
        }
    }
    return 0;
}

static void start_watchdog(void)
{
    SceUID t = sceKernelCreateThread("ps2rc_watchdog", watchdog_thread, 0x10000100, 0x40000, 0, 0, NULL);
    if (t >= 0) sceKernelStartThread(t, 0, NULL);
    else LOG("watchdog thread not created (%08x)\n", (unsigned)t);
}

/* ------------------------------------------------------------------ ELF loading (as the host) */
static int load_elf(const char *path, uint32_t *entry)
{
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    uint8_t eh[52];
    if (fread(eh, 1, 52, f) != 52 || memcmp(eh, "\x7f" "ELF", 4) != 0) { fclose(f); return 0; }
    uint32_t phoff, e;
    uint16_t phentsize, phnum;
    memcpy(&e, eh + 24, 4);
    memcpy(&phoff, eh + 28, 4);
    memcpy(&phentsize, eh + 42, 2);
    memcpy(&phnum, eh + 44, 2);
    for (int i = 0; i < phnum; i++) {
        uint32_t ph[8];
        fseek(f, phoff + i * phentsize, SEEK_SET);
        if (fread(ph, 4, 8, f) != 8) { fclose(f); return 0; }
        if (ph[0] != 1 || ph[4] == 0) continue;
        if (ph[2] + ph[5] > hle_ram_end) { fclose(f); return 0; }
        fseek(f, ph[1], SEEK_SET);
        if (fread(hle_ram + ph[2], 1, ph[4], f) != ph[4]) { fclose(f); return 0; }
        LOG("loaded segment %08x filesz %x memsz %x\n", ph[2], ph[4], ph[5]);
    }
    fclose(f);
    *entry = e;
    return 1;
}

/* ------------------------------------------------------------------ arguments: <root>args.txt or defaults */
#define MAX_ARGS 128                             /* 64 was nearly full (59 used) */
static char *argv_buf[MAX_ARGS];
static int load_args(void)
{
    int n = 0;
    argv_buf[n++] = "ps2rc_vita";
    FILE *f = fopen(VITA_ROOT "args.txt", "r");
    if (f) {
        char line[1024];
        while (n < MAX_ARGS - 1 && fgets(line, sizeof line, f)) {
            size_t l = strcspn(line, "\r\n");
            line[l] = 0;
            char *s = line;
            while (*s == ' ' || *s == '\t') s++;
            if (!*s || *s == '#') continue;
            char *sp = strchr(s, ' ');                       /* "--opt value" on one line: two arguments */
            if (sp && s[0] == '-') { *sp = 0; argv_buf[n++] = strdup(s); s = sp + 1; while (*s == ' ') s++; }
            if (*s && n < MAX_ARGS - 1) argv_buf[n++] = strdup(s);
        }
        fclose(f);
        return n;
    }
    static const char *def[] = {
        "--elf", VITA_ROOT HLE_PACK_BOOT_ELF, "--disc", VITA_ROOT "disc", "--discmap", VITA_ROOT "discmap.txt",
        "--log", VITA_ROOT "session.log", "--vcallms", "hle", "--max-seconds", "3600", "--verbose", "0",
        "--mainloop-limit", "500", "--disc-usage", VITA_ROOT "disc_usage.txt",
    };
    for (unsigned i = 0; i < sizeof def / sizeof def[0]; i++) argv_buf[n++] = (char *)def[i];
    return n;
}

static void early_note(const char *s)                       /* before the log is open */
{
    SceUID fd = sceIoOpen(VITA_ROOT "early.txt", SCE_O_WRONLY | SCE_O_CREAT | SCE_O_APPEND, 0666);
    if (fd >= 0) { sceIoWrite(fd, s, strlen(s)); sceIoClose(fd); }
}

/* context self-tests (P2 diagnosis, attempt 3): from the thread, one step at a time with a note in early.txt before
   and after each (sceIo from the thread only): T1 fiber nop, T2 fiber + sceIo (memalign stack), T3 fiber + sceIo
   (memblock stack), T4 asm nop, T5 asm + float/snprintf, T6 asm + sceIo, T7 asm + sceIo on a stack carved from the
   thread's own stack (--stack carve), T8 fiber + sceIo on a carved stack. A crash leaves "Tn begin" as the last
   line. --selftest-ctx N runs the first N (default 6; 0 = none). Each: two resumes; d8 / FPSCR of the caller must
   survive. */
static ucontext_t st_main, st_co;
static volatile int st_step, st_mode;
static volatile double st_val = 0.5;
static void st_fn(void)
{
    for (;;) {
        if (st_mode >= 1) {
            double a = 1.0;
            for (int i = 0; i < 100; i++) a = a * 1.0001 + st_val;
            char b[96];
            snprintf(b, sizeof b, "  coroutine step %d, a %.6f\n", st_step, a);
            if (st_mode >= 2) early_note(b);
        }
        st_step++;
        swapcontext(&st_co, &st_main);
    }
}
static int selftest_ctx_n = 6;
static void ctx_test(int n, int backend, int memblock, int mode)
{
    char b[160];
    snprintf(b, sizeof b, "T%d begin: %s, %s stack, %s\n", n, backend ? "fiber" : "asm",
             memblock == STACK_CARVE ? "carved" : memblock ? "memblock" : "memalign",
             mode == 0 ? "nop" : mode == 1 ? "float+snprintf" : "float+snprintf+sceIo");
    early_note(b);
    int keep_backend = vita_uc_backend;
    vita_uc_backend = backend;
    memset(&st_main, 0, sizeof st_main);
    memset(&st_co, 0, sizeof st_co);
    st_step = 0;
    st_mode = mode;
    register double keep = 3.25;
    uint32_t f0, f1;
    __asm__ volatile("vmrs %0, fpscr" : "=r"(f0));
    void *stk = stack_raw(64u << 10, memblock);
    if (!stk) { early_note("  stack alloc failed\n"); vita_uc_backend = keep_backend; return; }
    memset(stk, STACK_PAINT, 64u << 10);
    getcontext(&st_co);
    st_co.uc_stack.ss_sp = stk;
    st_co.uc_stack.ss_size = 64u << 10;
    st_co.uc_link = NULL;
    makecontext(&st_co, st_fn, 0);
    swapcontext(&st_main, &st_co);
    keep *= 2.0;
    swapcontext(&st_main, &st_co);
    __asm__ volatile("vmrs %0, fpscr" : "=r"(f1));
    vita_uc_backend = keep_backend;
    snprintf(b, sizeof b, "T%d end: steps %d keep*100 %d (650) FPSCR %08x -> %08x stack %u B: %s\n", n, st_step,
             (int)(keep * 100), (unsigned)f0, (unsigned)f1, (unsigned)hle_plat_stack_used(stk, 64u << 10),
             st_step == 2 && keep == 6.5 && f0 == f1 ? "ok" : "FAIL");
    early_note(b);
    LOG("ctx selftest %s", b);
}
static void ctx_selftest(void)
{
    static const int t[8][3] = {{1, 0, 0}, {1, 0, 2}, {1, 1, 2}, {0, 0, 0}, {0, 0, 1}, {0, 0, 2},
                                {0, STACK_CARVE, 2}, {1, STACK_CARVE, 2}};
    for (int i = 0; i < selftest_ctx_n && i < 8; i++) ctx_test(i + 1, t[i][0], t[i][1], t[i][2]);
    hle_plat_log_flush();
}

int main(void)
{
    t0_us = sceKernelGetProcessTimeWide();
    sceIoMkdir("ux0:data/PS2RCC001", 0777);
    sceIoMkdir(VITA_ROOT, 0777);
    early_note("ps2rc_vita start\n");
    int argc = load_args();
    char **argv = argv_buf;
    const char *disc = NULL, *discmap = NULL, *logpath = NULL, *meta = NULL;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--elf") && i + 1 < argc) hle_elf_path = argv[++i];
        else if (!strcmp(argv[i], "--disc") && i + 1 < argc) disc = argv[++i];
        else if (!strcmp(argv[i], "--discmap") && i + 1 < argc) discmap = argv[++i];
        else if (!strcmp(argv[i], "--meta") && i + 1 < argc) meta = argv[++i];
        else if (!strcmp(argv[i], "--log") && i + 1 < argc) logpath = argv[++i];
        else if (!strcmp(argv[i], "--max-seconds") && i + 1 < argc) hle_max_seconds = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--max-frames") && i + 1 < argc) hle_max_frames = strtoull(argv[++i], 0, 10);
        else if (!strcmp(argv[i], "--mainloop-limit") && i + 1 < argc) hle_opt_mainloop_limit = strtoull(argv[++i], 0, 10);
        else if (!strcmp(argv[i], "--verbose") && i + 1 < argc) hle_verbose = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--stuck-seconds") && i + 1 < argc) stuck_seconds = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--selftest")) hle_selftest_pending = 1;
        else if (!strcmp(argv[i], "--vcallms") && i + 1 < argc) {
            const char *m = argv[++i];
            hle_opt_vcallms = !strcmp(m, "nohit") ? VCALLMS_NOHIT : !strcmp(m, "hle") ? VCALLMS_HLE : VCALLMS_STRICT;
        }
        else if (!strcmp(argv[i], "--audio") && i + 1 < argc) hle_opt_audio_model = !strcmp(argv[++i], "model");
        else if (!strcmp(argv[i], "--paced")) paced = 1;
        else if (!strcmp(argv[i], "--paced-main")) paced = 2;
        else if (!strcmp(argv[i], "--no-idle-skip")) hle_opt_idle_skip = 0;
        else if (!strcmp(argv[i], "--pad") && i + 1 < argc) pad_script(argv[++i]);
        else if (!strcmp(argv[i], "--memcard") && i + 1 < argc) svc_mcfs_root = argv[++i];
        else if (!strcmp(argv[i], "--pad-live")) pad_live = 1;
        else if (!strcmp(argv[i], "--gx-arena-mb") && i + 1 < argc) vita_gx_arena_mb = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--g3d-ring-mb") && i + 1 < argc) vita_g3d_ring_mb = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--env") && i + 1 < argc) {   /* --env NAME=VALUE: any HLE_* switch read by getenv */
            const char *kv = argv[++i], *eq = strchr(kv, '=');
            if (eq && eq > kv && eq - kv < 48) {
                char name[48];
                memcpy(name, kv, (size_t)(eq - kv));
                name[eq - kv] = 0;
                setenv(name, eq + 1, 1);
            }
        }
        else if (!strcmp(argv[i], "--clock") && i + 1 < argc) vita_clock = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--gxdbg") && i + 1 < argc) { extern int vita_gxdbg; vita_gxdbg = atoi(argv[++i]); }
        else if (!strcmp(argv[i], "--msaa") && i + 1 < argc) { extern int vita_msaa; vita_msaa = atoi(argv[++i]); }
        else if (!strcmp(argv[i], "--gxq") && i + 1 < argc) { extern int vita_gxq; vita_gxq = atoi(argv[++i]); }
        else if (!strcmp(argv[i], "--w3d-mirror") && i + 1 < argc) { extern int vita_w3d_mirror; vita_w3d_mirror = atoi(argv[++i]); }
        else if (!strcmp(argv[i], "--arena-audit") && i + 1 < argc) { extern int vita_w3d_audit; vita_w3d_audit = atoi(argv[++i]); }
        else if (!strcmp(argv[i], "--x") && i + 1 < argc) {
            /* --x name=value: a pack x_ key (hle_x_opt). Off the PSP the core reads them from HLE_X_<NAME> (environment),
               which nothing sets on the Vita - e.g. --x pace=2 --x fpscap=30 = the PSP port's game speed = real time
               (hle_bl.c; PSP ps2rc_dev.cfg x_pace=2, fps_cap=30) */
            const char *kv = argv[++i], *eq = strchr(kv, '=');
            if (eq && eq > kv && eq - kv < 30) {
                char env[40] = "HLE_X_";
                size_t k = 6;
                for (const char *p = kv; p < eq; p++) env[k++] = (char)(*p >= 'a' && *p <= 'z' ? *p - 32 : *p);
                env[k] = 0;
                setenv(env, eq + 1, 1);              /* (the log is not open yet; hle_bl.c logs "config: x_pace=...") */
            }
        }
#ifdef VITA_AUDIO
        else if (!strcmp(argv[i], "--audio-opt") && i + 1 < argc) {   /* audio options */
            extern int hle_audio_vita_opt(const char *);
            hle_audio_vita_opt(argv[++i]);
        }
#endif
        else if (!strcmp(argv[i], "--show-fps") && i + 1 < argc) vita_show_fps = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--disc-usage") && i + 1 < argc) disc_usage_path = argv[++i];
        else if (!strcmp(argv[i], "--log-sync")) log_sync = 1;
        else if (!strcmp(argv[i], "--prof")) hle_pz_opt_on = 1;                 /* hle_prof.c zone tables */
        else if (!strcmp(argv[i], "--prof-summary") && i + 1 < argc) hle_pz_opt_summary_s = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--prof-summary-ms") && i + 1 < argc) hle_pz_opt_summary_ms = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--ctx") && i + 1 < argc) vita_uc_backend = strcmp(argv[++i], "asm") != 0;
        else if (!strcmp(argv[i], "--stack") && i + 1 < argc) {
            const char *m = argv[++i];
            stack_memblock = !strcmp(m, "memblock") ? STACK_MEMBLOCK : !strcmp(m, "carve") ? STACK_CARVE : STACK_MEMALIGN;
        }
        else if (!strcmp(argv[i], "--selftest-ctx") && i + 1 < argc) selftest_ctx_n = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--heartbeat-ms") && i + 1 < argc) heartbeat_ms = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--present-every") && i + 1 < argc) vita_present_every = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--screen") && i + 1 < argc) vita_screen_gxv = strcmp(argv[++i], "sw") != 0;
        else if (!strcmp(argv[i], "--shot-every") && i + 1 < argc) vita_shot_every = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--shot-max") && i + 1 < argc) vita_shot_max = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--disc-override") && i + 1 < argc) {
            char *spec = argv[++i], *eq = strchr(spec, '=');
            if (eq) { *eq = 0; hle_disc_add_override(spec, eq + 1); }
        }
        else if (hle_pack_host_arg && hle_pack_host_arg(argc, argv, &i)) ;
        else { early_note("unknown argument: "); early_note(argv[i]); early_note("\n"); }
    }
    if (!hle_elf_path || !disc || !discmap) { early_note("missing --elf/--disc/--discmap\n"); sceKernelExitProcess(2); }
    logf_ = fopen(logpath ? logpath : VITA_ROOT "session.log", "w");
    if (!logf_) { early_note("cannot open the log\n"); sceKernelExitProcess(4); }
    setvbuf(logf_, NULL, _IOFBF, 64 << 10);
    {   /* 064: cpuload-002 found the main thread (the guest) unpinned, migrating between cores 0 and 1 and sharing core 1
           with the render thread (gxq): pin it to one core (HLE_MAIN_CORE, default 0 = USER_0 mask 0x10000; -1 = leave
           the affinity as it is). Logged with the mask read back (VD-619: a running thread's change may not take). */
        const char *e = getenv("HLE_MAIN_CORE");
        int core = e && *e ? atoi(e) : 0;
        if (core >= 0 && core <= 2) {
            int rc = sceKernelChangeThreadCpuAffinityMask(sceKernelGetThreadId(), 0x10000 << core);
            int back = sceKernelGetThreadCpuAffinityMask(sceKernelGetThreadId());
            LOG("vita: main thread pinned to core %d (HLE_MAIN_CORE): rc %08x, affinity now %08x\n", core, (unsigned)rc,
                (unsigned)back);
        } else LOG("vita: main thread affinity left as it is (HLE_MAIN_CORE=%d)\n", core);
    }
    vita_cpuload_start();                                    /* CPU load report (HLE_CPULOAD=0 off) */
    if (svc_mcfs_root) sceIoMkdir(svc_mcfs_root, 0777);
    if (pad_live) { svc_pad_vita_init(); svc_life_init(); }
    LOG("vita: newlib heap %d MB; %s\n", VITA_HEAP_MB, vita_mem_line());
    {   /* use the hardware to the max: the clocks an app gets by default, then the user-mode maxima
           (CPU 444, bus 222, GPU 222, GPU crossbar 166 MHz) unless --clock 0. Logged before / after with each rc. */
        int a0 = scePowerGetArmClockFrequency(), b0 = scePowerGetBusClockFrequency(),
            g0 = scePowerGetGpuClockFrequency(), x0 = scePowerGetGpuXbarClockFrequency();
        if (vita_clock) {
            int ra = scePowerSetArmClockFrequency(444), rb = scePowerSetBusClockFrequency(222),
                rg = scePowerSetGpuClockFrequency(222), rx = scePowerSetGpuXbarClockFrequency(166);
            LOG("vita: clocks before cpu %d bus %d gpu %d xbar %d MHz; set 444/222/222/166 rc %d %d %d %d; now cpu %d bus %d "
                "gpu %d xbar %d MHz\n", a0, b0, g0, x0, ra, rb, rg, rx, scePowerGetArmClockFrequency(),
                scePowerGetBusClockFrequency(), scePowerGetGpuClockFrequency(), scePowerGetGpuXbarClockFrequency());
        } else
            LOG("vita: clocks cpu %d bus %d gpu %d xbar %d MHz (--clock 0: left as the system set them)\n", a0, b0, g0, x0);
    }
    vita_sampler_start();                                    /* HLE_SAMPLER (off without fidst objects) */
    LOG("vita: controls %s, memory card %s\n", pad_live ? "live (svc_pad)" : "script / none", svc_mcfs_root ? svc_mcfs_root : "none");
    /* R5900 FPU model on VFP: round toward zero (RMode 11, bits 23:22) + flush-to-zero (bit 24) */
    {
        uint32_t s;
        __asm__ volatile("vmrs %0, fpscr" : "=r"(s));
        s = (s & ~(3u << 22)) | (3u << 22) | (1u << 24);
        __asm__ volatile("vmsr fpscr, %0" : : "r"(s));
        __asm__ volatile("vmrs %0, fpscr" : "=r"(s));
        LOG("vita: FPSCR %08x (RZ + FZ)\n", s);
    }
    {
        int rc = sceSysmoduleLoadModule(SCE_SYSMODULE_FIBER);
        char b[96];
        snprintf(b, sizeof b, "SceFiber module load %08x; backend %s, stacks %s\n", (unsigned)rc,
                 vita_uc_backend ? "fiber" : "asm",
                 stack_memblock == STACK_CARVE ? "carve" : stack_memblock ? "memblock" : "memalign");
        early_note(b);
        LOG("%s", b);
    }
    ctx_selftest();
    /* the maskbase runtime header (rt/r5900_rt.h, RMB_GUARD) lets an access
       through ram + (base & mask) + offset land up to 32 KB + 16 outside the 32 MB window; the harness must keep
       RMB_GUARD (64 KB) of host memory before and after it. Until now the Vita allocated the window alone, so such an
       access hit the neighbouring heap blocks. The host build is compiled with RMB_CHECK and never needed it. */
    uint8_t *ram_blk = memalign(4096, HLE_RAM_SIZE + 2u * RMB_GUARD);
    if (!ram_blk) { LOG("cannot allocate guest RAM\n"); hle_plat_exit(4); }
    memset(ram_blk, 0, HLE_RAM_SIZE + 2u * RMB_GUARD);
    void *ram = ram_blk + RMB_GUARD;
    hle_ram = ram;
    memset(hle_ram, 0, HLE_RAM_SIZE);
    uint32_t entry = 0;
    if (!load_elf(hle_elf_path, &entry)) { LOG("cannot load ELF %s\n", hle_elf_path); hle_plat_exit(4); }
    LOG("PS2RC Vita: ELF %s entry %08x, disc %s, guest RAM end %08x, RAM %p (host %.1f s)\n", hle_elf_path,
        entry, disc, hle_ram_end, ram, hle_host_seconds());
    char mpath[512];
    if (!meta) {
        snprintf(mpath, sizeof mpath, "%s", discmap);
        char *slash = strrchr(mpath, '/');
        snprintf(slash ? slash + 1 : mpath, sizeof mpath - (slash ? (size_t)(slash + 1 - mpath) : 0), "iso_meta.bin");
        meta = mpath;
    }
    if (!hle_disc_init(disc, discmap, meta)) { LOG("cannot initialise the disc map\n"); hle_plat_exit(4); }
    LOG("disc map ready (host %.1f s)\n", hle_host_seconds());
    hle_plat_log_flush();
    hle_set_vcallms_mode(hle_opt_vcallms);
    hle_pz_init();
    hle_boot_init(entry);
    hle_plat_log_flush();
    start_watchdog();
    hle_sched_run();
    LOG("scheduler returned\n");
    hle_exit(0);
    return 0;
}
