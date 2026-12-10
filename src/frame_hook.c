/* WEBSHRUB (from FM1EXXL 0.1.13): the page painted into MPC's own picture (see frame_hook.h) */
#define _GNU_SOURCE
#include "frame_hook.h"
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <link.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <drm/drm.h>
#include <drm/drm_mode.h>
#include <drm/drm_fourcc.h>

#ifndef ELFW
#define ELFW(x) ELFW_(x, __ELF_NATIVE_CLASS)
#define ELFW_(x, c) ELFW__(x, c)
#define ELFW__(x, c) ELF##c##_##x
#endif

typedef int (*ioctl_fn)(int, unsigned long, ...);
static ioctl_fn g_real;
static void (*g_log)(const char *);
static volatile int g_on;
static int g_fd = -1;
static uint32_t g_crtc, g_plane, g_fbprop;
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;

/* the picture to paint */
static uint32_t *g_px;
static size_t g_cap;
static int g_x, g_y, g_w, g_h, g_blend, g_have;
static fh_check_fn g_check;
static void *g_ctx;
static long g_commits, g_painted;

/* MPC's pictures, mapped for writing (MPC cycles through 2 or 3) */
typedef struct {
    uint32_t fb_id, pitch, w, h, fmt; uint8_t *base, *map; size_t len; int dmafd; unsigned used;
    uint32_t *mine; int mx, my, mw, mh;   /* what we last wrote into this picture, per pixel of our box (0: not ours) */
} fbw_t;
static fbw_t g_fb[4];
static unsigned g_tick;

static void logm(const char *fmt, ...) {
    if (!g_log) return;
    char b[300];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    g_log(b);
}

static int rio(int fd, unsigned long req, void *arg) {
    int r;
    do r = g_real(fd, req, arg); while (r == -1 && (errno == EINTR || errno == EAGAIN));
    return r;
}

static void fb_drop(fbw_t *f) {
    if (f->base) {   /* an unused entry has nothing open (its fd field is 0, not a file of ours) */
        munmap(f->base, f->len);
        if (f->dmafd > 0) close(f->dmafd);
    }
    free(f->mine);
    memset(f, 0, sizeof *f);
    f->dmafd = -1;
}

static fbw_t *fb_get(uint32_t fb_id) {
    fbw_t *lru = &g_fb[0];
    for (int i = 0; i < 4; i++) {
        if (g_fb[i].fb_id == fb_id && g_fb[i].map) { g_fb[i].used = ++g_tick; return &g_fb[i]; }
        if (g_fb[i].used < lru->used) lru = &g_fb[i];
    }
    struct drm_mode_fb_cmd2 f;
    memset(&f, 0, sizeof f);
    f.fb_id = fb_id;
    if (rio(g_fd, DRM_IOCTL_MODE_GETFB2, &f) || !f.handles[0]) return NULL;
    size_t len = (size_t)f.pitches[0] * f.height + f.offsets[0];
    uint8_t *mm = MAP_FAILED;
    int dmafd = -1;
    const char *how = "MPC's display connection";
    /* 1: through MPC's own DRM connection (opened read-write): the handle's mmap offset. A shared-buffer (PRIME) export of
     * MPC's pictures can be read-only (MPC 3, MPC OS 3.11 beta: "Permission denied") */
    struct drm_mode_map_dumb md = {.handle = f.handles[0]};
    if (!rio(g_fd, DRM_IOCTL_MODE_MAP_DUMB, &md)) mm = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, g_fd, (off_t)md.offset);
    int err1 = mm == MAP_FAILED ? errno : 0;
    if (mm == MAP_FAILED) {   /* 2: a shared-buffer export for writing */
        how = "a shared-buffer export";
        struct drm_prime_handle p = {.handle = f.handles[0], .flags = DRM_CLOEXEC | DRM_RDWR};
        if (!rio(g_fd, DRM_IOCTL_PRIME_HANDLE_TO_FD, &p)) {
            mm = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, p.fd, 0);
            if (mm == MAP_FAILED) close(p.fd); else dmafd = p.fd;
        }
    }
    int err2 = mm == MAP_FAILED ? errno : 0;
    struct drm_gem_close gc = {.handle = f.handles[0]};
    rio(g_fd, DRM_IOCTL_GEM_CLOSE, &gc);   /* GETFB2 gave a handle of its own; the mapping keeps the picture */
    if (mm == MAP_FAILED) {
        static int once;
        if (!once++) logm("frame: fb %u can't be opened for writing: display connection: %s, shared buffer: %s", fb_id, strerror(err1), strerror(err2));
        return NULL;
    }
    struct { int fd; } pfd = {dmafd};
    fb_drop(lru);
    lru->fb_id = fb_id; lru->base = mm; lru->map = mm + f.offsets[0]; lru->len = len; lru->dmafd = pfd.fd;
    lru->pitch = f.pitches[0]; lru->w = f.width; lru->h = f.height; lru->fmt = f.pixel_format; lru->used = ++g_tick;
    static int logged;
    if (logged++ < 4) logm("frame: MPC picture fb %u opened for writing through %s, %ux%u %.4s", fb_id, how, f.width, f.height, (char *)&f.pixel_format);
    return lru;
}

struct fh_dma_buf_sync { uint64_t flags; };
#define FH_DMA_BUF_IOCTL_SYNC _IOW('b', 0, struct fh_dma_buf_sync)

/* paint the published picture into MPC's picture fb_id (g_mu held) */
static void paint_locked(uint32_t fb_id, int rx, int ry, int rw, int rh) {
    if (!g_have || !fb_id) return;
    fbw_t *f = fb_get(fb_id);
    if (!f) return;
    int sw = f->fmt == DRM_FORMAT_XBGR8888 || f->fmt == DRM_FORMAT_ABGR8888;
    if (!sw && f->fmt != DRM_FORMAT_XRGB8888 && f->fmt != DRM_FORMAT_ARGB8888) return;
    if (g_x < 0 || g_y < 0 || g_x + g_w > (int)f->w || g_y + g_h > (int)f->h) return;
    if (g_check && !g_check(g_ctx, f->map, f->pitch, f->w, f->h, f->fmt)) return;   /* our page is not in this picture */
    if (!f->mine || f->mx != g_x || f->my != g_y || f->mw != g_w || f->mh != g_h) {   /* a new box: nothing of ours in it yet */
        uint32_t *nm = calloc((size_t)g_w * g_h, 4);
        if (!nm) return;
        free(f->mine);
        f->mine = nm; f->mx = g_x; f->my = g_y; f->mw = g_w; f->mh = g_h;
    }
    /* only the screens' holes: a pixel is painted where MPC's picture shows the hole colour (FH_KEY) or what we wrote there
     * last time; anything MPC draws over the page (MPC 3's Q-Link panel sliding in, popups) is left as MPC drew it */
    const uint32_t key = sw ? 0xff000000u | FH_KEY_B << 16 | FH_KEY_G << 8 | FH_KEY_R
                            : 0xff000000u | FH_KEY_R << 16 | FH_KEY_G << 8 | FH_KEY_B;
    struct fh_dma_buf_sync s = {.flags = 0 | 1 | 2};   /* START | READ | WRITE */
    if (f->dmafd >= 0) rio(f->dmafd, FH_DMA_BUF_IOCTL_SYNC, &s);
    /* the part to paint, in our box's coordinates (all of it unless a smaller part changed) */
    int y0 = 0, y1 = g_h, x0 = 0, x1 = g_w;
    if (rw > 0 && rh > 0) {
        x0 = rx - g_x; y0 = ry - g_y; x1 = x0 + rw; y1 = y0 + rh;
        if (x0 < 0) x0 = 0;
        if (y0 < 0) y0 = 0;
        if (x1 > g_w) x1 = g_w;
        if (y1 > g_h) y1 = g_h;
    }
    for (int y = y0; y < y1; y++) {
        uint32_t *d = (uint32_t *)(f->map + (size_t)(g_y + y) * f->pitch) + g_x;
        const uint32_t *p = g_px + (size_t)y * g_w;
        uint32_t *mn = f->mine + (size_t)y * g_w;
        for (int x = x0; x < x1; x++) {
            const uint32_t cur = d[x] | 0xff000000u;
            if (!(mn[x] && cur == mn[x]) && !fh_is_key(cur)) { mn[x] = 0; continue; }   /* MPC's, not a hole: leave it */
            uint32_t c = p[x];
            const uint32_t a = c >> 24;
            if (a == 0) { if (mn[x]) { d[x] = key; mn[x] = 0; } continue; }   /* nothing of ours here now: the hole again */
            if (sw) c = (c & 0xff00ff00u) | (c >> 16 & 0xff) | (c & 0xff) << 16;
            if (g_blend && a < 255) {   /* over the hole colour, never over our own last picture (no build-up) */
                const uint32_t ia = 255 - a;
                const uint32_t rb = (((c & 0xff00ff) * a + (key & 0xff00ff) * ia) >> 8) & 0xff00ff;
                const uint32_t g = (((c & 0xff00) * a + (key & 0xff00) * ia) >> 8) & 0xff00;
                c = rb | g;
            }
            c |= 0xff000000u;
            d[x] = c; mn[x] = c;
        }
    }
    s.flags = 4 | 1 | 2;   /* END | READ | WRITE */
    if (f->dmafd >= 0) rio(f->dmafd, FH_DMA_BUF_IOCTL_SYNC, &s);
    g_painted++;
}

/* MPC's display calls: find the picture about to be shown on our CRTC and paint into it first */
static uint32_t shown_fb(unsigned long req, void *arg) {
    if (req == DRM_IOCTL_MODE_ATOMIC) {
        const struct drm_mode_atomic *a = arg;
        if (a->flags & DRM_MODE_ATOMIC_TEST_ONLY) return 0;
        const uint32_t *objs = (const uint32_t *)(uintptr_t)a->objs_ptr, *cnt = (const uint32_t *)(uintptr_t)a->count_props_ptr;
        const uint32_t *props = (const uint32_t *)(uintptr_t)a->props_ptr;
        const uint64_t *vals = (const uint64_t *)(uintptr_t)a->prop_values_ptr;
        if (!objs || !cnt || !props || !vals) return 0;
        size_t k = 0;
        for (uint32_t i = 0; i < a->count_objs; i++)
            for (uint32_t j = 0; j < cnt[i]; j++, k++)
                if (objs[i] == g_plane && props[k] == g_fbprop) return (uint32_t)vals[k];
        return 0;
    }
    if (req == DRM_IOCTL_MODE_PAGE_FLIP) { const struct drm_mode_crtc_page_flip *p = arg; return p->crtc_id == g_crtc ? p->fb_id : 0; }
    if (req == DRM_IOCTL_MODE_SETPLANE) { const struct drm_mode_set_plane *p = arg; return p->plane_id == g_plane ? p->fb_id : 0; }
    if (req == DRM_IOCTL_MODE_SETCRTC) { const struct drm_mode_crtc *c = arg; return c->crtc_id == g_crtc ? c->fb_id : 0; }
    return 0;
}

static int fh_ioctl(int fd, unsigned long req, void *arg) {
    if (g_on && fd == g_fd && arg &&
        (req == DRM_IOCTL_MODE_ATOMIC || req == DRM_IOCTL_MODE_PAGE_FLIP || req == DRM_IOCTL_MODE_SETPLANE || req == DRM_IOCTL_MODE_SETCRTC)) {
        uint32_t fb = shown_fb(req, arg);
        if (fb) {
            pthread_mutex_lock(&g_mu);
            g_commits++;
            paint_locked(fb, 0, 0, 0, 0);
            pthread_mutex_unlock(&g_mu);
        }
    }
    return g_real(fd, req, arg);
}

/* ---- the hook: every loaded library's "ioctl" slot (PLT and GOT) points at fh_ioctl */
static uintptr_t g_self_base;
static int g_slots;

static int patch_object(struct dl_phdr_info *info, size_t sz, void *data) {
    (void)sz; (void)data;
    const char *name = info->dlpi_name ? info->dlpi_name : "";
    if ((uintptr_t)info->dlpi_addr == g_self_base) return 0;
    if (strstr(name, "/libc.so") || strstr(name, "/libc-") || strstr(name, "ld-linux") || strstr(name, "linux-vdso")) return 0;
    const ElfW(Dyn) *dyn = NULL;
    for (int i = 0; i < info->dlpi_phnum; i++)
        if (info->dlpi_phdr[i].p_type == PT_DYNAMIC) dyn = (const ElfW(Dyn) *)(info->dlpi_addr + info->dlpi_phdr[i].p_vaddr);
    if (!dyn) return 0;
    uintptr_t base = info->dlpi_addr, symtab = 0, strtab = 0, jmprel = 0, rel = 0;
    size_t pltsz = 0, relsz = 0, relent = 0;
    long pltrel = 0;
    int rela = 0;
    for (const ElfW(Dyn) *d = dyn; d->d_tag != DT_NULL; d++) {
        switch (d->d_tag) {
        case DT_SYMTAB: symtab = d->d_un.d_ptr; break;
        case DT_STRTAB: strtab = d->d_un.d_ptr; break;
        case DT_JMPREL: jmprel = d->d_un.d_ptr; break;
        case DT_PLTRELSZ: pltsz = d->d_un.d_val; break;
        case DT_PLTREL: pltrel = (long)d->d_un.d_val; break;
        case DT_RELA: rel = d->d_un.d_ptr; rela = 1; break;
        case DT_RELASZ: relsz = d->d_un.d_val; break;
        case DT_REL: rel = d->d_un.d_ptr; break;
        case DT_RELSZ: relsz = d->d_un.d_val; break;
        case DT_RELAENT: case DT_RELENT: relent = d->d_un.d_val; break;
        }
    }
    if (!symtab || !strtab) return 0;
    /* glibc relocates these in place on ARM; a raw (unrelocated) one is below the load address */
    if (symtab < base) symtab += base;
    if (strtab < base) strtab += base;
    if (jmprel && jmprel < base) jmprel += base;
    if (rel && rel < base) rel += base;
    const ElfW(Sym) *syms = (const ElfW(Sym) *)symtab;
    const char *strs = (const char *)strtab;
    struct { uintptr_t at; size_t sz; int a; } tabs[2] = {{jmprel, pltsz, pltrel == DT_RELA}, {rel, relsz, rela}};
    for (int t = 0; t < 2; t++) {
        if (!tabs[t].at || !tabs[t].sz) continue;
        const size_t ent = tabs[t].a ? sizeof(ElfW(Rela)) : sizeof(ElfW(Rel));
        (void)relent;
        for (size_t off = 0; off + ent <= tabs[t].sz; off += ent) {
            ElfW(Addr) r_offset;
            size_t symi;
            if (tabs[t].a) { const ElfW(Rela) *r = (const ElfW(Rela) *)(tabs[t].at + off); r_offset = r->r_offset; symi = ELFW(R_SYM)(r->r_info); }
            else { const ElfW(Rel) *r = (const ElfW(Rel) *)(tabs[t].at + off); r_offset = r->r_offset; symi = ELFW(R_SYM)(r->r_info); }
            if (!symi || strcmp(strs + syms[symi].st_name, "ioctl")) continue;
            void **slot = (void **)(base + r_offset);
            if (*slot != (void *)g_real) continue;   /* only slots that point at libc's ioctl */
            const long pg = sysconf(_SC_PAGESIZE);
            void *page = (void *)((uintptr_t)slot & ~(uintptr_t)(pg - 1));
            if (mprotect(page, (size_t)pg * 2, PROT_READ | PROT_WRITE)) { logm("frame: mprotect in %s: %s", name, strerror(errno)); continue; }
            __atomic_store_n(slot, (void *)fh_ioctl, __ATOMIC_SEQ_CST);
            g_slots++;
            logm("frame: ioctl in %s now passes through WEBSHRUB", name[0] ? name : "(MPC)");
        }
    }
    return 0;
}

int fh_install(void (*log)(const char *msg)) {
    static int done = -1;
    if (done >= 0) return done;
    g_log = log;
    g_real = (ioctl_fn)dlsym(RTLD_DEFAULT, "ioctl");
    if (!g_real) { logm("frame: no ioctl"); return done = -1; }
    Dl_info di;
    if (!dladdr((void *)fh_install, &di)) { logm("frame: dladdr failed"); return done = -1; }
    g_self_base = (uintptr_t)di.dli_fbase;
    /* stay loaded for good: the hook must never point at unloaded code */
    if (!dlopen(di.dli_fname, RTLD_NOW | RTLD_NOLOAD | RTLD_NODELETE)) logm("frame: could not pin %s", di.dli_fname);
    dl_iterate_phdr(patch_object, NULL);
    logm("frame: %d ioctl slots hooked", g_slots);
    return done = g_slots > 0 ? 0 : -1;
}

void fh_target(int fd, uint32_t crtc_id, uint32_t primary_plane) {
    pthread_mutex_lock(&g_mu);
    g_fd = fd; g_crtc = crtc_id; g_plane = primary_plane; g_fbprop = 0;
    /* the FB_ID property of the primary plane (atomic commits name it) */
    struct drm_mode_obj_get_properties gp = {.obj_id = primary_plane, .obj_type = DRM_MODE_OBJECT_PLANE};
    if (!rio(fd, DRM_IOCTL_MODE_OBJ_GETPROPERTIES, &gp) && gp.count_props && gp.count_props < 64) {
        uint32_t ids[64];
        uint64_t vals[64];
        gp.props_ptr = (uintptr_t)ids;
        gp.prop_values_ptr = (uintptr_t)vals;
        if (!rio(fd, DRM_IOCTL_MODE_OBJ_GETPROPERTIES, &gp))
            for (uint32_t i = 0; i < gp.count_props; i++) {
                struct drm_mode_get_property pr;
                memset(&pr, 0, sizeof pr);
                pr.prop_id = ids[i];
                if (!rio(fd, DRM_IOCTL_MODE_GETPROPERTY, &pr) && !strcmp(pr.name, "FB_ID")) g_fbprop = ids[i];
            }
    }
    for (int i = 0; i < 4; i++) fb_drop(&g_fb[i]);
    g_on = fd >= 0 && primary_plane;
    pthread_mutex_unlock(&g_mu);
    logm("frame: painting into MPC's picture: crtc %u, plane %u, FB_ID prop %u", crtc_id, primary_plane, g_fbprop);
}

static int g_borrowed;   /* g_px is the caller's buffer (fh_publish_shared), not ours to free */
void fh_publish_shared(uint32_t *px, int x, int y, int w, int h, fh_check_fn check, void *ctx) {
    pthread_mutex_lock(&g_mu);
    if (!g_borrowed) free(g_px);
    g_px = px; g_cap = 0; g_borrowed = 1;
    g_x = x; g_y = y; g_w = w; g_h = h; g_blend = 0; g_check = check; g_ctx = ctx; g_have = px && w > 0 && h > 0;
    pthread_mutex_unlock(&g_mu);
}

void fh_publish(const uint32_t *px, int x, int y, int w, int h, int blend, fh_check_fn check, void *ctx) {
    pthread_mutex_lock(&g_mu);
    if (g_borrowed) { g_px = NULL; g_cap = 0; g_borrowed = 0; }
    if (!px || w <= 0 || h <= 0) { g_have = 0; pthread_mutex_unlock(&g_mu); return; }
    const size_t n = (size_t)w * h;
    if (n > g_cap) { uint32_t *nb = realloc(g_px, n * 4); if (!nb) { g_have = 0; pthread_mutex_unlock(&g_mu); return; } g_px = nb; g_cap = n; }
    memcpy(g_px, px, n * 4);
    g_x = x; g_y = y; g_w = w; g_h = h; g_blend = blend; g_check = check; g_ctx = ctx; g_have = 1;
    pthread_mutex_unlock(&g_mu);
}

void fh_paint_current(int x, int y, int w, int h) {
    if (!g_on) return;
    pthread_mutex_lock(&g_mu);
    struct drm_mode_get_plane gp;
    memset(&gp, 0, sizeof gp);
    gp.plane_id = g_plane;
    if (!rio(g_fd, DRM_IOCTL_MODE_GETPLANE, &gp) && gp.fb_id) paint_locked(gp.fb_id, x, y, w, h);
    pthread_mutex_unlock(&g_mu);
}

void fh_stats(long *commits, long *painted) { *commits = g_commits; *painted = g_painted; }
