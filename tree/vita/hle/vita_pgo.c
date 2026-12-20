/* vita_pgo.c - GCC profile-guided compilation (PGO) of the Vita build: see vita_pgo.h.
 *
 * VitaSDK's libgcov has no file I/O (no constructor, no dump at exit; the value and time profilers are empty stubs),
 * but it has the embedded-system path: with -fprofile-info-section=gcov_info GCC puts a pointer to each unit's
 * gcov_info into the section "gcov_info", the linker gives its bounds as __start_gcov_info / __stop_gcov_info, and
 * __gcov_info_to_gcda turns one unit into .gcda bytes through callbacks. The bounds and the libgcov function are weak
 * here: a build without -fprofile-generate has neither, links without -lgcov and dumps nothing. (A weak reference
 * does not pull a member out of a static library: the training link names it with -Wl,-u,__gcov_info_to_gcda.)
 *
 * Training flags (both the generated units and the HLE units): -fprofile-generate -fprofile-update=single
 * -fprofile-info-section=gcov_info -fno-profile-values -fno-profile-reorder-functions. The counters are plain
 * increments: exact for code that one thread runs, approximate where threads share code (the use build reads them
 * with -fprofile-correction).
 * New file, written for PS2RC-Vita.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "vita_pgo.h"

struct gcov_info;
extern const struct gcov_info *const __start_gcov_info[] __attribute__((weak));
extern const struct gcov_info *const __stop_gcov_info[] __attribute__((weak));
extern void __gcov_info_to_gcda(const struct gcov_info *info, void (*filename_fn)(const char *, void *),
                                void (*dump_fn)(const void *, unsigned, void *),
                                void *(*allocate_fn)(unsigned, void *), void *arg) __attribute__((weak));

typedef struct PgoOut { FILE *f; long len_at; uint32_t len; int err; } PgoOut;

static void put32(PgoOut *o, uint32_t v)
{
    uint8_t b[4] = {(uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24)};
    if (fwrite(b, 1, 4, o->f) != 4) o->err = 1;
}

static void pgo_name(const char *name, void *arg)          /* start of a unit: its name, then a length to patch */
{
    PgoOut *o = (PgoOut *)arg;
    uint32_t n = (uint32_t)strlen(name);
    put32(o, n);
    if (fwrite(name, 1, n, o->f) != n) o->err = 1;
    o->len_at = ftell(o->f);
    o->len = 0;
    put32(o, 0);
}

static void pgo_data(const void *d, unsigned n, void *arg)
{
    PgoOut *o = (PgoOut *)arg;
    if (n && fwrite(d, 1, n, o->f) != n) o->err = 1;
    o->len += n;
}

static void *pgo_alloc(unsigned n, void *arg)              /* top-N value counters only (off: -fno-profile-values) */
{
    static uint8_t pool[16384] __attribute__((aligned(8)));
    static unsigned used;
    (void)arg;
    n = (n + 7u) & ~7u;
    if (used + n > sizeof pool) return NULL;
    used += n;
    return pool + used - n;
}

int vita_pgo_dump(const char *path, unsigned long *bytes)
{
    if (bytes) *bytes = 0;
    if (!__gcov_info_to_gcda || !__start_gcov_info || !__stop_gcov_info || &__stop_gcov_info[0] <= &__start_gcov_info[0])
        return 0;                                           /* not a training build */
    PgoOut o = {fopen(path, "wb"), -1, 0, 0};
    if (!o.f) return -1;
    if (fwrite("PGO1", 1, 4, o.f) != 4) o.err = 1;
    int units = 0;
    unsigned long total = 0;
    for (const struct gcov_info *const *p = __start_gcov_info; p < __stop_gcov_info; p++) {
        if (!*p) continue;
        o.len_at = -1;
        __gcov_info_to_gcda(*p, pgo_name, pgo_data, pgo_alloc, &o);
        if (o.len_at < 0) continue;
        long end = ftell(o.f);                              /* patch the unit's data length */
        fseek(o.f, o.len_at, SEEK_SET);
        put32(&o, o.len);
        fseek(o.f, end, SEEK_SET);
        units++;
        total += o.len;
    }
    if (fclose(o.f) != 0) o.err = 1;
    if (bytes) *bytes = total;
    return o.err ? -1 : units;
}
