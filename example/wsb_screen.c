/* WEBSHRUB (L'Cronx): the overlay on the Force's screen and the touchscreen.
 * The whole plugin page (1280 x 628) is covered by a spare hardware plane of the display while WEBSHRUB's page is on screen
 * (found by its two marker pixel blocks, XYZ 0.0.2's method, which works on the Force's turned display):
 *   the top BAR_H rows: WEBSHRUB's bar (tiles placed by web/layout.txt), Meta4MPCXXL text sizes
 *   the rest: the web page's picture, or WEBSHRUB's folder browser while the page waits for files
 * Fingers on the web page go to the browser as real touches (the page scrolls under a finger, its knobs turn), fingers on
 * the bar press its tiles, fingers on the folder browser pick rows. Everything it does goes to web/webshrub.log. */
#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <drm/drm.h>
#include <drm/drm_mode.h>
#include <drm/drm_fourcc.h>
#include <linux/input.h>
#define STB_TRUETYPE_IMPLEMENTATION
#define STBTT_STATIC
#include "stb_truetype.h"
#include "wsb.h"
#include "frame_hook.h"

typedef struct { uint32_t handle, pitch, fb_id; uint64_t size; uint8_t *map; } ovl_buf_t;
typedef struct {
    wsb_t *w;
    int fd, crtc_index;
    uint32_t crtc_id, plane_id, format, disp_w, disp_h;
    uint64_t zpos_max;
    int has_zpos;
    ovl_buf_t buf[2];
    int bufd, pw, ph;
    int fb_err_logged, fb_logged, fmt_unknown, no_vblank;
    int have_page, rot, lw, lh, box_x, box_y, pl_x, pl_y, on_screen;
    unsigned fb_w, fb_h, geom;
    uint32_t primary;          /* MPC's own plane (its picture) on our CRTC */
    int frame_mode;            /* newer MPC OS / Gen2: MPC keeps clearing our plane, so the page is painted into MPC's picture */
    uint32_t *fpx;             /* frame mode: the page as it goes on the display (pw x ph, packed) */
    pthread_t thread;
    int started;
} overlay_t;

static void logf_(overlay_t *o, const char *fmt, ...) {
    char s[600];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(s, sizeof s, fmt, ap);
    va_end(ap);
    wsb_log(o->w, "screen: %s", s);
}

#include "wsb_drm.inc"

/* ================================================================ where the page is (XYZ 0.0.2, the pad being the whole page) */
static inline void ui_to_fb(int rot, int lw, int lh, int u, int v, int *x, int *y) {
    switch (rot) {
    case 0: *x = u; *y = v; break;
    case 1: *x = lh - 1 - v; *y = u; break;
    case 2: *x = lw - 1 - u; *y = lh - 1 - v; break;
    default: *x = v; *y = lw - 1 - u; break;
    }
}
static inline void fb_to_ui_f(int rot, int lw, int lh, float x, float y, float *u, float *v) {
    switch (rot) {
    case 0: *u = x; *v = y; break;
    case 1: *u = y; *v = (float)lh - x; break;
    case 2: *u = (float)lw - x; *v = (float)lh - y; break;
    default: *u = (float)lw - y; *v = x; break;
    }
}
static int marker_rot(const fbmap_t *m, int rot, int lw, int lh, int u, int v, const uint8_t mk[4][3]) {
    for (int k = 0; k < 4; k++) {
        int x, y;
        uint8_t c[3];
        ui_to_fb(rot, lw, lh, u + (k & 1), v + (k >> 1), &x, &y);
        if (!px_rgb(m, x, y, c) || !near_(c, mk[k])) return 0;
    }
    return 1;
}
static int page_here(const fbmap_t *m, int rot, int lw, int lh, int ox, int oy) {
    return marker_rot(m, rot, lw, lh, ox, oy, MARK_TL) && marker_rot(m, rot, lw, lh, ox + PAGE_W - 2, oy + PAGE_H - 2, MARK_BR);
}
/* at the known place: MPC's Q-Link panel (MPC 3 / Gen2, newer MPC OS) can slide over one corner of the page while a Q-Link
 * is touched. Either corner marker still there means the page is still up; both gone means MPC is on another page. */
static int page_known(const fbmap_t *m, const overlay_t *o) {
    return marker_rot(m, o->rot, o->lw, o->lh, o->box_x, o->box_y, MARK_TL) ||
           marker_rot(m, o->rot, o->lw, o->lh, o->box_x + PAGE_W - 2, o->box_y + PAGE_H - 2, MARK_BR);
}
static int find_page(const fbmap_t *m, int *rot, int *lw, int *lh, int *ox, int *oy) {
    for (int r = 0; r < 4; r++) {
        int LW = (r & 1) ? (int)m->h : (int)m->w, LH = (r & 1) ? (int)m->w : (int)m->h;
        if (LW < PAGE_W - 4 || LH < PAGE_H - 4) continue;
        for (int y0 = -2; y0 <= LH - PAGE_H + 2; y0++)
            for (int x0 = -2; x0 <= LW - PAGE_W + 2; x0++)
                if (page_here(m, r, LW, LH, x0, y0)) { *rot = r; *lw = LW; *lh = LH; *ox = x0; *oy = y0; return 1; }
    }
    return 0;
}
static int compute_plane(overlay_t *o) {
    int xa, ya, xb, yb;
    ui_to_fb(o->rot, o->lw, o->lh, o->box_x, o->box_y, &xa, &ya);
    ui_to_fb(o->rot, o->lw, o->lh, o->box_x + PAGE_W - 1, o->box_y + PAGE_H - 1, &xb, &yb);
    o->pl_x = xa < xb ? xa : xb;
    o->pl_y = ya < yb ? ya : yb;
    o->pw = abs(xa - xb) + 1;
    o->ph = abs(ya - yb) + 1;
    if ((long)o->pw * o->ph != (long)PAGE_W * PAGE_H || o->pw > o->bufd || o->ph > o->bufd || o->pl_x < 0 || o->pl_y < 0 ||
        o->pl_x + o->pw > (int)o->fb_w || o->pl_y + o->ph > (int)o->fb_h) {
        logf_(o, "the page does not fit on the display: plane %d,%d %dx%d on %ux%u", o->pl_x, o->pl_y, o->pw, o->ph, o->fb_w, o->fb_h);
        return -1;
    }
    o->geom++;
    return 0;
}
static int locate(overlay_t *o, int full) {
    fbmap_t m;
    if (scanout_open(o, &m)) { o->fmt_unknown = o->fb_err_logged > 0; return 0; }
    o->fmt_unknown = 0;
    o->fb_w = m.w; o->fb_h = m.h;
    int on = 0;
    if (o->have_page) on = page_known(&m, o);
    if (!on && full) {
        int r, lw, lh, ox, oy;
        if (find_page(&m, &r, &lw, &lh, &ox, &oy)) {
            int moved = !o->have_page || r != o->rot || lw != o->lw || ox != o->box_x || oy != o->box_y;
            o->rot = r; o->lw = lw; o->lh = lh; o->box_x = ox; o->box_y = oy;
            if (compute_plane(o) == 0) {
                o->have_page = 1; on = 1;
                if (moved) logf_(o, "WEBSHRUB's page found: display %ux%u, MPC's %dx%d screen turned %s, page at %d,%d; plane %d,%d %dx%d",
                                 m.w, m.h, lw, lh, r == 0 ? "not at all" : r == 1 ? "90 clockwise" : r == 2 ? "180" : "90 anticlockwise",
                                 ox, oy, o->pl_x, o->pl_y, o->pw, o->ph);
            } else o->have_page = 0;
        }
    }
    scanout_close(&m);
    return on;
}

/* ================================================================ drawing: the page picture (land), BGRA, PAGE_W x PAGE_H */
static uint32_t *land;
#define COL(r, g, b) (0xFF000000u | ((uint32_t)(r) << 16) | ((uint32_t)(g) << 8) | (uint32_t)(b))
#define C_BG COL(16, 18, 20)
#define C_TILE COL(44, 48, 54)
#define C_TILE_ON COL(70, 140, 44)
#define C_PRESS COL(110, 110, 110)
#define C_INK COL(255, 255, 255)
#define C_DIM COL(150, 156, 160)
#define C_ACCENT COL(155, 225, 93)
#define C_SEL COL(47, 95, 31)

static void fill(int x, int y, int w, int h, uint32_t c) {
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > PAGE_W) w = PAGE_W - x;
    if (y + h > PAGE_H) h = PAGE_H - y;
    for (int j = 0; j < h; j++) { uint32_t *p = land + (size_t)(y + j) * PAGE_W + x; for (int i = 0; i < w; i++) p[i] = c; }
}

/* ---- text: Titillium Web SemiBold (OFL) through stb_truetype; sizes are Meta4MPCXXL 0.1.2's (30 px tiles and rows,
 * 34 px headers, 40 px big messages), never smaller */
typedef struct { int px, ok, ascent; float scale; uint8_t *bm[96]; int w[96], h[96], xo[96], yo[96], adv[96]; } face_t;
static stbtt_fontinfo g_font;
static uint8_t *g_ttf;
static int g_font_ok;
static face_t g_faces[4];

static void font_load(wsb_t *w) {
    char p[700];
    snprintf(p, sizeof p, "%s/TitilliumWeb-SemiBold.ttf", w->data_dir);
    FILE *f = fopen(p, "rb");
    if (!f) { wsb_log(w, "font %s: %s", p, strerror(errno)); return; }
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    g_ttf = malloc((size_t)n);
    if (g_ttf && fread(g_ttf, 1, (size_t)n, f) == (size_t)n && stbtt_InitFont(&g_font, g_ttf, stbtt_GetFontOffsetForIndex(g_ttf, 0))) g_font_ok = 1;
    fclose(f);
    wsb_log(w, "font %s", g_font_ok ? "loaded" : "NOT readable");
}
static face_t *face(int px) {
    for (int i = 0; i < 4; i++) if (g_faces[i].ok && g_faces[i].px == px) return &g_faces[i];
    for (int i = 0; i < 4; i++) if (!g_faces[i].ok) {
        face_t *fc = &g_faces[i];
        fc->px = px;
        fc->scale = stbtt_ScaleForPixelHeight(&g_font, (float)px);
        int asc, desc, gap;
        stbtt_GetFontVMetrics(&g_font, &asc, &desc, &gap);
        fc->ascent = (int)lroundf(asc * fc->scale);
        for (int c = 32; c < 128; c++) {
            int adv, lsb;
            stbtt_GetCodepointHMetrics(&g_font, c, &adv, &lsb);
            fc->adv[c - 32] = (int)lroundf(adv * fc->scale);
            fc->bm[c - 32] = stbtt_GetCodepointBitmap(&g_font, 0, fc->scale, c, &fc->w[c - 32], &fc->h[c - 32], &fc->xo[c - 32], &fc->yo[c - 32]);
        }
        fc->ok = 1;
        return fc;
    }
    return &g_faces[0];
}
static int text_w(int px, const char *s) {
    if (!g_font_ok) return (int)strlen(s) * px / 2;
    face_t *fc = face(px);
    int x = 0;
    for (; *s; s++) { int c = (unsigned char)*s; if (c < 32 || c > 127) c = '?'; x += fc->adv[c - 32]; }
    return x;
}
/* text at (x, top) clipped to clip_w; returns its width */
static int text(int x, int top, int px, const char *s, uint32_t col, int clip_w) {
    if (!g_font_ok) return 0;
    face_t *fc = face(px);
    int pen = x, limit = x + clip_w, base = top + fc->ascent;
    int cr = (col >> 16) & 255, cg = (col >> 8) & 255, cb = col & 255;
    for (; *s; s++) {
        int c = (unsigned char)*s;
        if (c < 32 || c > 127) c = '?';
        int k = c - 32;
        if (pen + fc->adv[k] > limit) break;
        const uint8_t *bm = fc->bm[k];
        for (int j = 0; bm && j < fc->h[k]; j++) {
            int y = base + fc->yo[k] + j;
            if (y < 0 || y >= PAGE_H) continue;
            for (int i = 0; i < fc->w[k]; i++) {
                int xx = pen + fc->xo[k] + i;
                if (xx < 0 || xx >= PAGE_W || xx >= limit) continue;
                int a = bm[j * fc->w[k] + i];
                if (!a) continue;
                uint32_t *p = land + (size_t)y * PAGE_W + xx;
                int r = (*p >> 16) & 255, g = (*p >> 8) & 255, b = *p & 255;
                r += (cr - r) * a / 255; g += (cg - g) * a / 255; b += (cb - b) * a / 255;
                *p = COL(r, g, b);
            }
        }
        pen += fc->adv[k];
    }
    return pen - x;
}
/* the longest end of s that fits in w pixels (paths: their last folders matter most) */
static const char *tail_fit(int px, const char *s, int w) {
    while (*s && text_w(px, s) > w) s++;
    return s;
}
static void text_center(wsb_rect_t r, int px, const char *s, uint32_t col) {
    int tw = text_w(px, s);
    if (tw > r.w - 8) tw = r.w - 8;
    text(r.x + (r.w - tw) / 2, r.y + (r.h - px * 13 / 10) / 2, px, s, col, r.w - 8);
}

/* ================================================================ the bar */
static const char *TILE_ID[T_COUNT] = {"title", "wheel", "z100", "z150", "z200", "reload", "status"};
static void layout_load(wsb_t *w) {
    wsb_rect_t def[T_COUNT] = {{0, 0, 230, 64}, {236, 6, 260, 52}, {502, 6, 120, 52}, {628, 6, 120, 52}, {754, 6, 120, 52},
                               {880, 6, 150, 52}, {1036, 0, 244, 64}};
    memcpy(w->tiles, def, sizeof def);
    char p[700];
    snprintf(p, sizeof p, "%s/layout.txt", w->data_dir);
    FILE *f = fopen(p, "r");
    if (!f) { wsb_log(w, "no layout.txt: the bar's tiles are at their default places"); return; }
    char line[256], id[32];
    int x, y, ww, hh;
    while (fgets(line, sizeof line, f)) {
        if (line[0] == '#') continue;
        if (sscanf(line, "%31s %d %d %d %d", id, &x, &y, &ww, &hh) != 5) continue;
        for (int t = 0; t < T_COUNT; t++)
            if (!strcmp(id, TILE_ID[t])) {
                wsb_rect_t r = {x, y, ww, hh};
                w->tiles[t] = r;
                if (y < 0 || y + hh > BAR_H || x < 0 || x + ww > PAGE_W)
                    wsb_log(w, "layout.txt: %s at %d,%d %dx%d reaches outside the bar (0,0 1280x%d): drawn where you put it", id, x, y, ww, hh, BAR_H);
            }
    }
    fclose(f);
    wsb_log(w, "layout.txt read");
}

static int g_press = -1;   /* the tile a finger is on */
static void draw_bar(wsb_t *w) {
    fill(0, 0, PAGE_W, BAR_H, C_BG);
    wsb_rect_t *t = w->tiles;
    text_center(t[T_TITLE], 34, "WEBSHRUB", C_ACCENT);
    char s[96];
    snprintf(s, sizeof s, "WHEEL: %s", w->pick ? "ROWS" : "SCROLL");
    fill(t[T_WHEEL].x, t[T_WHEEL].y, t[T_WHEEL].w, t[T_WHEEL].h, g_press == T_WHEEL ? C_PRESS : C_TILE);
    text_center(t[T_WHEEL], 30, s, C_INK);
    static const float Z[3] = {1.0f, 1.5f, 2.0f};
    static const char *ZT[3] = {"100%", "150%", "200%"};
    for (int i = 0; i < 3; i++) {
        wsb_rect_t r = t[T_Z100 + i];
        int on = fabsf(w->zoom - Z[i]) < 0.01f;
        fill(r.x, r.y, r.w, r.h, g_press == T_Z100 + i ? C_PRESS : on ? C_TILE_ON : C_TILE);
        text_center(r, 30, ZT[i], C_INK);
    }
    fill(t[T_RELOAD].x, t[T_RELOAD].y, t[T_RELOAD].w, t[T_RELOAD].h, g_press == T_RELOAD ? C_PRESS : C_TILE);
    text_center(t[T_RELOAD], 30, "RELOAD", C_INK);
    char st[160];
    pthread_mutex_lock(&w->ui_lock);
    snprintf(st, sizeof st, "%s", w->status);
    pthread_mutex_unlock(&w->ui_lock);
    if (!strcmp(st, "SHRUB")) {
        double bpm = w->page_bpm > 0 ? w->page_bpm : w->host_bpm;
        if (bpm > 0) snprintf(st, sizeof st, "%.0f BPM %s", bpm, w->host_playing ? "PLAY" : "STOP");
        else snprintf(st, sizeof st, "READY");
    }
    wsb_rect_t r = t[T_STATUS];
    text(r.x + 6, r.y + (r.h - 39) / 2, 30, tail_fit(30, st, r.w - 12) == st ? st : st, C_DIM, r.w - 12);
}

/* ================================================================ the web page's picture */
static void copy_web(wsb_t *w, int x, int y, int ww, int hh) {
    uint8_t *m = __atomic_load_n(&w->fb_map, __ATOMIC_ACQUIRE);
    if (!m || memcmp(m, "WSBF", 4)) return;
    int fw = *(uint32_t *)(m + 4), fh = *(uint32_t *)(m + 8);
    if (fw != WEB_W || fh > WEB_H) return;
    if (x < 0) { ww += x; x = 0; }
    if (y < 0) { hh += y; y = 0; }
    if (x + ww > WEB_W) ww = WEB_W - x;
    if (y + hh > fh) hh = fh - y;
    for (int j = 0; j < hh; j++) {
        const uint32_t *s = (const uint32_t *)(m + 64) + (size_t)(y + j) * WEB_W + x;
        uint32_t *d = land + (size_t)(BAR_H + y + j) * PAGE_W + x;
        for (int i = 0; i < ww; i++) d[i] = s[i] | 0xFF000000u;
    }
}
static int web_has_frames(wsb_t *w) {
    uint8_t *m = __atomic_load_n(&w->fb_map, __ATOMIC_ACQUIRE);
    return m && !memcmp(m, "WSBF", 4) && *(uint32_t *)(m + 12) > 0;
}
static void draw_waiting(wsb_t *w) {
    fill(0, BAR_H, PAGE_W, WEB_H, C_BG);
    char st[160];
    pthread_mutex_lock(&w->ui_lock);
    snprintf(st, sizeof st, "%s", w->status);
    pthread_mutex_unlock(&w->ui_lock);
    wsb_rect_t r = {0, BAR_H + WEB_H / 2 - 60, PAGE_W, 60};
    text_center(r, 40, st, C_INK);
    wsb_rect_t r2 = {0, BAR_H + WEB_H / 2 + 10, PAGE_W, 50};
    text_center(r2, 30, "THE FIRST START TAKES A WHILE", C_DIM);
}

/* ================================================================ the folder browser */
#define PK_HEAD 60
#define PK_ROW 58
#define PK_FOOT 76
#define PK_ROWS ((WEB_H - PK_HEAD - PK_FOOT) / PK_ROW)
static wsb_rect_t pk_btn[3];   /* CANCEL, OPEN, ALL HERE / USE THIS FOLDER */

static int accept_file(wsb_t *w, const char *name) {
    const char *a = w->pick_accept;
    if (!a[0] || !strcmp(a, "*")) return 1;
    const char *dot = strrchr(name, '.');
    char tok[64];
    while (*a) {
        int n = 0;
        while (*a && *a != ',' && n < 63) tok[n++] = *a++;
        tok[n] = 0;
        if (*a == ',') a++;
        if (tok[0] == '.' && dot && !strcasecmp(dot, tok)) return 1;
        if (!strcmp(tok, "application/json") && dot && !strcasecmp(dot, ".json")) return 1;
    }
    return 0;
}
static int ent_cmp(const void *a, const void *b) {
    const wsb_entry_t *x = a, *y = b;
    if (x->is_dir != y->is_dir) return y->is_dir - x->is_dir;
    const char *nx = strrchr(x->path, '/'), *ny = strrchr(y->path, '/');
    return strcasecmp(nx ? nx + 1 : x->path, ny ? ny + 1 : y->path);
}
static void pick_read(wsb_t *w) {
    free(w->entries);
    w->entries = NULL;
    w->n_entries = 0;
    w->sel = 0;
    w->top = 0;
    int cap = 64, n = 0;
    wsb_entry_t *e = malloc(sizeof *e * (size_t)cap);
    if (!e) return;
    if (strcmp(w->cwd, "/")) { snprintf(e[n].path, sizeof e[n].path, ".."); e[n].is_dir = 2; n++; }
    DIR *d = opendir(w->cwd);
    if (d) {
        struct dirent *de;
        while ((de = readdir(d)) && n < 5000) {
            if (de->d_name[0] == '.') continue;
            char p[1024];
            snprintf(p, sizeof p, "%s/%s", strcmp(w->cwd, "/") ? w->cwd : "", de->d_name);
            struct stat st;
            if (stat(p, &st)) continue;
            int dir = S_ISDIR(st.st_mode);
            if (!dir && (w->pick_dir || !S_ISREG(st.st_mode) || !accept_file(w, de->d_name))) continue;
            if (n == cap) { cap *= 2; wsb_entry_t *ne = realloc(e, sizeof *e * (size_t)cap); if (!ne) break; e = ne; }
            snprintf(e[n].path, sizeof e[n].path, "%s", p);
            e[n].is_dir = dir;
            n++;
        }
        closedir(d);
    } else wsb_log(w, "folder %s: %s", w->cwd, strerror(errno));
    int first = n && e[0].is_dir == 2 ? 1 : 0;
    qsort(e + first, (size_t)(n - first), sizeof *e, ent_cmp);
    w->entries = e;
    w->n_entries = n;
    w->sel = first < n ? first : 0;
}
void wsb_pick_open(wsb_t *w, int dir, int multi, const char *accept) {
    w->pick_dir = dir;
    w->pick_multi = multi;
    snprintf(w->pick_accept, sizeof w->pick_accept, "%s", accept);
    struct stat st;
    if (!w->cwd[0] || stat(w->cwd, &st) || !S_ISDIR(st.st_mode)) {
        char p[700];
        snprintf(p, sizeof p, "%s/Presets", w->home);
        snprintf(w->cwd, sizeof w->cwd, "%s", (w->home[0] && !stat(p, &st) && S_ISDIR(st.st_mode)) ? p : "/media");
    }
    pick_read(w);
    w->scroll_acc = 0;
    w->pick = 1;
    __atomic_or_fetch(&w->changed, 1u, __ATOMIC_RELEASE);   /* the wheel's name on MPC's side: ROWS */
    __atomic_add_fetch(&w->ui_rev, 1, __ATOMIC_RELEASE);
}
static void pick_finish(wsb_t *w, int ok, const char **paths, int n) {
    for (int i = 0; i < w->n_pick_paths; i++) free(w->pick_paths[i]);
    free(w->pick_paths);
    w->pick_paths = NULL;
    w->n_pick_paths = 0;
    if (ok && n > 0) {
        w->pick_paths = calloc((size_t)n, sizeof(char *));
        for (int i = 0; w->pick_paths && i < n; i++) w->pick_paths[w->n_pick_paths++] = strdup(paths[i]);
    }
    w->pick = 0;
    w->pick_result = ok && n > 0 ? 1 : 2;
    __atomic_or_fetch(&w->changed, 1u, __ATOMIC_RELEASE);
    __atomic_add_fetch(&w->ui_rev, 1, __ATOMIC_RELEASE);
}
static void pick_up(wsb_t *w) {
    char *s = strrchr(w->cwd, '/');
    if (s && s != w->cwd) *s = 0; else snprintf(w->cwd, sizeof w->cwd, "/");
    pick_read(w);
}
static void pick_activate(wsb_t *w, int i) {
    if (i < 0 || i >= w->n_entries) return;
    wsb_entry_t *e = &w->entries[i];
    if (e->is_dir == 2) { pick_up(w); }
    else if (e->is_dir) { snprintf(w->cwd, sizeof w->cwd, "%s", e->path); pick_read(w); }
    else { const char *p = e->path; pick_finish(w, 1, &p, 1); return; }
    __atomic_add_fetch(&w->ui_rev, 1, __ATOMIC_RELEASE);
}
static void pick_all(wsb_t *w) {
    if (w->pick_dir) { const char *p = w->cwd; pick_finish(w, 1, &p, 1); return; }
    const char **ps = calloc((size_t)(w->n_entries + 1), sizeof(char *));
    int n = 0;
    for (int i = 0; ps && i < w->n_entries; i++) if (!w->entries[i].is_dir) ps[n++] = w->entries[i].path;
    pick_finish(w, n > 0, ps, n);
    free(ps);
}
static void pick_keep_visible(wsb_t *w) {
    if (w->sel < w->top) w->top = w->sel;
    if (w->sel >= w->top + PK_ROWS) w->top = w->sel - PK_ROWS + 1;
    if (w->top < 0) w->top = 0;
}
void wsb_pick_wheel(wsb_t *w, int rows) {
    if (!w->n_entries) return;
    w->sel += rows;
    if (w->sel < 0) w->sel = 0;
    if (w->sel >= w->n_entries) w->sel = w->n_entries - 1;
    pick_keep_visible(w);
    __atomic_add_fetch(&w->ui_rev, 1, __ATOMIC_RELEASE);
}
static void draw_pick(wsb_t *w) {
    int y0 = BAR_H;
    fill(0, y0, PAGE_W, WEB_H, C_BG);
    fill(0, y0, PAGE_W, PK_HEAD, COL(28, 32, 36));
    char h[1200];
    snprintf(h, sizeof h, "%s  %s", w->pick_dir ? "PICK A FOLDER:" : "LOAD:", w->cwd);
    int lw = text_w(34, w->pick_dir ? "PICK A FOLDER:  " : "LOAD:  ");
    text(16, y0 + (PK_HEAD - 44) / 2, 34, w->pick_dir ? "PICK A FOLDER:" : "LOAD:", C_ACCENT, PAGE_W);
    text(16 + lw, y0 + (PK_HEAD - 44) / 2, 34, tail_fit(34, w->cwd, PAGE_W - 32 - lw), C_INK, PAGE_W - 32 - lw);
    int ly = y0 + PK_HEAD;
    for (int r = 0; r < PK_ROWS; r++) {
        int i = w->top + r;
        if (i >= w->n_entries) break;
        wsb_entry_t *e = &w->entries[i];
        int y = ly + r * PK_ROW;
        if (i == w->sel) fill(0, y, PAGE_W, PK_ROW - 2, C_SEL);
        else fill(0, y + PK_ROW - 2, PAGE_W, 2, COL(30, 34, 38));
        const char *nm = strrchr(e->path, '/');
        nm = nm ? nm + 1 : e->path;
        char line[1100];
        if (e->is_dir == 2) snprintf(line, sizeof line, "<  UP ONE FOLDER");
        else if (e->is_dir) snprintf(line, sizeof line, "[ ]  %s", nm);
        else snprintf(line, sizeof line, "%s", nm);
        text(24, y + (PK_ROW - 39) / 2, 30, line, e->is_dir ? C_ACCENT : C_INK, PAGE_W - 48);
    }
    if (w->n_entries <= (strcmp(w->cwd, "/") ? 1 : 0)) {
        wsb_rect_t r = {0, ly + PK_ROW, PAGE_W, PK_ROW};
        text_center(r, 30, w->pick_dir ? "NO FOLDERS HERE" : "NO FILES OF THIS KIND HERE", C_DIM);
    }
    int fy = PAGE_H - PK_FOOT + 6;
    wsb_rect_t b0 = {20, fy, 240, PK_FOOT - 12}, b1 = {280, fy, 240, PK_FOOT - 12}, b2 = {540, fy, 420, PK_FOOT - 12};
    pk_btn[0] = b0; pk_btn[1] = b1; pk_btn[2] = b2;
    fill(b0.x, b0.y, b0.w, b0.h, C_TILE); text_center(b0, 30, "CANCEL", C_INK);
    fill(b1.x, b1.y, b1.w, b1.h, C_TILE_ON); text_center(b1, 30, "OPEN", C_INK);
    if (w->pick_dir || w->pick_multi) {
        fill(b2.x, b2.y, b2.w, b2.h, C_TILE);
        text_center(b2, 30, w->pick_dir ? "USE THIS FOLDER" : "LOAD ALL HERE", C_INK);
    } else pk_btn[2].w = 0;
    char cnt[64];
    int files = 0;
    for (int i = 0; i < w->n_entries; i++) if (!w->entries[i].is_dir) files++;
    if (!w->pick_dir) snprintf(cnt, sizeof cnt, "%d FILE%s", files, files == 1 ? "" : "S");
    else cnt[0] = 0;
    text(980, fy + (PK_FOOT - 12 - 39) / 2, 30, cnt, C_DIM, 290);
}

/* ================================================================ onto the display */
/* the rectangle (page pixels) turned into the plane's buffer, straight into the shown buffer */
/* the corner markers' pixels, left out of the page painted into MPC's picture (frame mode) so MPC's markers stay visible and
 * the page can still be found */
static int is_marker(int u, int v) { return (u < 2 && v < 2) || (u >= PAGE_W - 2 && v >= PAGE_H - 2); }
static void put_rect(overlay_t *o, int rx, int ry, int rw, int rh) {
    if (rx < 0) { rw += rx; rx = 0; }
    if (ry < 0) { rh += ry; ry = 0; }
    if (rx + rw > PAGE_W) rw = PAGE_W - rx;
    if (ry + rh > PAGE_H) rh = PAGE_H - ry;
    if (rw <= 0 || rh <= 0) return;
    ovl_buf_t *b = &o->buf[0];
    long stride = o->frame_mode ? o->pw : (long)(b->pitch / 4);
    uint32_t *d = o->frame_mode ? o->fpx : (uint32_t *)b->map;
    if (!d) return;
    int x0, y0, x1, y1, x2, y2;
    ui_to_fb(o->rot, o->lw, o->lh, o->box_x, o->box_y, &x0, &y0);
    ui_to_fb(o->rot, o->lw, o->lh, o->box_x + 1, o->box_y, &x1, &y1);
    ui_to_fb(o->rot, o->lw, o->lh, o->box_x, o->box_y + 1, &x2, &y2);
    long sa = (long)(y1 - y0) * stride + (x1 - x0), sb = (long)(y2 - y0) * stride + (x2 - x0);
    long base = (long)(y0 - o->pl_y) * stride + (x0 - o->pl_x);
    for (int j = ry; j < ry + rh; j++) {
        long row = base + (long)j * sb;
        const uint32_t *s = land + (size_t)j * PAGE_W;
        if (o->frame_mode) {
            for (int i = rx; i < rx + rw; i++) d[row + (long)i * sa] = is_marker(i, j) ? 0 : (s[i] | 0xFF000000u);
        } else
            for (int i = rx; i < rx + rw; i++) d[row + (long)i * sa] = s[i];
    }
    if (o->frame_mode) {   /* the changed part, in display coordinates, painted into the picture on the display now */
        int ax, ay, bx, by;
        ui_to_fb(o->rot, o->lw, o->lh, o->box_x + rx, o->box_y + ry, &ax, &ay);
        ui_to_fb(o->rot, o->lw, o->lh, o->box_x + rx + rw - 1, o->box_y + ry + rh - 1, &bx, &by);
        int px = ax < bx ? ax : bx, py = ay < by ? ay : by;
        fh_paint_current(px, py, abs(ax - bx) + 1, abs(ay - by) + 1);
    }
}

/* MPC (newer MPC OS / Gen2) can take our plane back or put it under its own picture. 1: still ours and on top */
static int plane_still_ours(overlay_t *o, uint32_t fb_id) {
    struct drm_mode_get_plane gp;
    memset(&gp, 0, sizeof gp);
    gp.plane_id = o->plane_id;
    if (xioctl(o->fd, DRM_IOCTL_MODE_GETPLANE, &gp)) return 1;
    int ok = gp.fb_id == fb_id && gp.crtc_id == o->crtc_id;
    if (o->has_zpos && o->zpos_max) {
        uint64_t z = 0;
        uint32_t pid = 0;
        if (get_prop_u64(o->fd, o->plane_id, DRM_MODE_OBJECT_PLANE, "zpos", &z, &pid, NULL, NULL) == 1 && z != o->zpos_max) {
            struct drm_mode_obj_set_property sp = {.value = o->zpos_max, .prop_id = pid, .obj_id = o->plane_id, .obj_type = DRM_MODE_OBJECT_PLANE};
            xioctl(o->fd, DRM_IOCTL_MODE_OBJ_SETPROPERTY, &sp);
            ok = 0;
        }
    }
    return ok;
}

/* frame mode: is WEBSHRUB's page in the picture MPC is about to show? */
static int frame_check(void *ctx, const uint8_t *map, uint32_t pitch, uint32_t w, uint32_t h, uint32_t fmt) {
    overlay_t *o = (overlay_t *)ctx;
    fbmap_t m;
    memset(&m, 0, sizeof m);
    m.map = (uint8_t *)map; m.pitch = pitch; m.w = w; m.h = h; m.fmt = fmt;
    return page_known(&m, o);
}
static overlay_t *g_log_ovl;
static void frame_log(const char *msg) { if (g_log_ovl) logf_(g_log_ovl, "%s", msg); }

/* ================================================================ the touchscreen (XYZ's reader), routed */
typedef struct input_event ev32_t;   /* the kernel's own layout: 16 bytes on the Force (armv7), 24 on Gen2 (aarch64) */
enum { OWN_NONE, OWN_BAR, OWN_WEB, OWN_PICK };
typedef struct {
    int fd, mt, minx, maxx, miny, maxy, slot;
    struct { int down, fresh, x, y, owner, tile; float sx, sy, lx, ly, px, py; int dragged; } s[10];
    long nevents;
} touch_t;
#define TBIT(a, n) (((a)[(n) / 8] >> ((n) % 8)) & 1)

static int touch_open(overlay_t *o, touch_t *t) {
    memset(t, 0, sizeof *t);
    t->fd = -1;
    char cand[40][64];
    int nc = 0;
    snprintf(cand[nc++], 64, "/dev/input/touchscreen0");
    for (int i = 0; i < 32 && nc < 40; i++) snprintf(cand[nc++], 64, "/dev/input/event%d", i);
    /* two rounds: first only screens that say they are touchscreens (INPUT_PROP_DIRECT: Gen2 also has other devices with
     * positions), then anything with positions (the Force's) */
    for (int round = 0; round < 2; round++)
    for (int i = 0; i < nc; i++) {
        int fd = open(cand[i], O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) continue;
        if (round == 0) {
            uint8_t props[(INPUT_PROP_MAX + 8) / 8 + 1];
            memset(props, 0, sizeof props);
            if (ioctl(fd, EVIOCGPROP(sizeof props), props) < 0 || !TBIT(props, INPUT_PROP_DIRECT)) { close(fd); continue; }
        }
        char name[96] = "?";
        ioctl(fd, EVIOCGNAME(sizeof name), name);
        uint8_t abs_[(ABS_MAX + 8) / 8 + 1];
        memset(abs_, 0, sizeof abs_);
        ioctl(fd, EVIOCGBIT(EV_ABS, sizeof abs_), abs_);
        int mt = TBIT(abs_, ABS_MT_POSITION_X) && TBIT(abs_, ABS_MT_POSITION_Y);
        int st = TBIT(abs_, ABS_X) && TBIT(abs_, ABS_Y);
        if (!mt && !st) { close(fd); continue; }
        struct input_absinfo ax, ay;
        if (ioctl(fd, EVIOCGABS(mt ? ABS_MT_POSITION_X : ABS_X), &ax) || ioctl(fd, EVIOCGABS(mt ? ABS_MT_POSITION_Y : ABS_Y), &ay)) { close(fd); continue; }
        if (ax.maximum <= ax.minimum || ay.maximum <= ay.minimum) { close(fd); continue; }
        t->fd = fd; t->mt = mt;
        t->minx = ax.minimum; t->maxx = ax.maximum; t->miny = ay.minimum; t->maxy = ay.maximum;
        logf_(o, "touch: %s \"%s\": x %d..%d, y %d..%d, multitouch %d", cand[i], name, t->minx, t->maxx, t->miny, t->maxy, mt);
        return 0;
    }
    logf_(o, "touch: no touchscreen found");
    return -1;
}

static int hit(wsb_rect_t r, float x, float y) { return r.w > 0 && x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h; }

static void bar_action(wsb_t *w, int tile) {
    static const float Z[3] = {1.0f, 1.5f, 2.0f};
    if (tile >= T_Z100 && tile <= T_Z200) { w->zoom = Z[tile - T_Z100]; w->want_zoom_send = 1; wsb_log(w, "zoom %.0f%%", w->zoom * 100); }
    else if (tile == T_RELOAD) { w->want_reload = 1; wsb_log(w, "reload"); }
}

static void pick_tap(wsb_t *w, float x, float y) {
    if (hit(pk_btn[0], x, y)) { pick_finish(w, 0, NULL, 0); return; }
    if (hit(pk_btn[1], x, y)) { pick_activate(w, w->sel); return; }
    if (hit(pk_btn[2], x, y)) { pick_all(w); return; }
    int ly = BAR_H + PK_HEAD;
    if (y >= ly && y < ly + PK_ROWS * PK_ROW) {
        int i = w->top + (int)((y - ly) / PK_ROW);
        if (i < w->n_entries) {
            if (i == w->sel) pick_activate(w, i);
            else { w->sel = i; __atomic_add_fetch(&w->ui_rev, 1, __ATOMIC_RELEASE); }
        }
    }
}

static void touch_sync(overlay_t *o, touch_t *t, int shown) {
    wsb_t *w = o->w;
    float fw = (float)(o->fb_w ? o->fb_w : o->disp_w), fh = (float)(o->fb_h ? o->fb_h : o->disp_h);
    for (int i = 0; i < 10; i++) {
        typeof(t->s[0]) *f = &t->s[i];
        if (!f->down) {
            if (f->owner == OWN_WEB) wsb_send(w, "T e %d %.0f %.0f", i, f->lx, f->ly - BAR_H);
            else if (f->owner == OWN_BAR) { if (g_press == f->tile) { bar_action(w, f->tile); g_press = -1; __atomic_add_fetch(&w->ui_rev, 1, __ATOMIC_RELEASE); } }
            else if (f->owner == OWN_PICK && w->pick && !f->dragged) pick_tap(w, f->sx, f->sy);
            f->owner = OWN_NONE; f->fresh = 0;
            continue;
        }
        float dx = ((float)(f->x - t->minx) / (float)(t->maxx - t->minx)) * fw;
        float dy = ((float)(f->y - t->miny) / (float)(t->maxy - t->miny)) * fh;
        float u = 0, v = 0;
        fb_to_ui_f(o->rot, o->lw, o->lh, dx, dy, &u, &v);
        float lx = u - (float)o->box_x, ly = v - (float)o->box_y;
        int inside = shown && lx >= 0 && lx < PAGE_W && ly >= 0 && ly < PAGE_H;
        if (f->fresh) {
            f->fresh = 0;
            f->owner = OWN_NONE;
            f->sx = lx; f->sy = ly; f->px = lx; f->py = ly; f->dragged = 0;
            if (!inside) continue;
            if (ly < BAR_H) {
                f->owner = OWN_BAR; f->tile = -1;
                for (int k = 0; k < T_COUNT; k++) if (k != T_TITLE && k != T_STATUS && k != T_WHEEL && hit(w->tiles[k], lx, ly)) f->tile = k;
                if (f->tile >= 0) { g_press = f->tile; __atomic_add_fetch(&w->ui_rev, 1, __ATOMIC_RELEASE); }
            } else if (w->pick) f->owner = OWN_PICK;
            else if (w->connected) { f->owner = OWN_WEB; wsb_send(w, "T s %d %.0f %.0f", i, lx, ly - BAR_H); }
            f->lx = lx; f->ly = ly;
            continue;
        }
        if (f->owner == OWN_WEB && (fabsf(lx - f->lx) >= 1 || fabsf(ly - f->ly) >= 1)) {
            wsb_send(w, "T m %d %.0f %.0f", i, lx, ly - BAR_H);
        } else if (f->owner == OWN_BAR && f->tile >= 0) {
            int on = hit(w->tiles[f->tile], lx, ly);
            if (on != (g_press == f->tile)) { g_press = on ? f->tile : -1; __atomic_add_fetch(&w->ui_rev, 1, __ATOMIC_RELEASE); }
        } else if (f->owner == OWN_PICK) {
            if (fabsf(ly - f->sy) > 24) f->dragged = 1;
            if (f->dragged) {
                int rows = (int)((f->py - ly) / PK_ROW);
                if (rows) {
                    w->top += rows;
                    if (w->top > w->n_entries - PK_ROWS) w->top = w->n_entries - PK_ROWS;
                    if (w->top < 0) w->top = 0;
                    f->py -= (float)rows * PK_ROW;
                    __atomic_add_fetch(&w->ui_rev, 1, __ATOMIC_RELEASE);
                }
            }
        }
        f->lx = lx; f->ly = ly;
    }
}

static void touch_read(overlay_t *o, touch_t *t, int shown) {
    ev32_t ev[64];
    for (;;) {
        ssize_t n = read(t->fd, ev, sizeof ev);
        if (n <= 0) { if (n < 0 && errno == ENODEV) { logf_(o, "touch: device gone"); close(t->fd); t->fd = -1; } return; }
        int cnt = (int)(n / (ssize_t)sizeof(ev32_t));
        for (int k = 0; k < cnt; k++) {
            t->nevents++;
            if (ev[k].type == EV_ABS) {
                int c = ev[k].code, v = ev[k].value;
                if (t->mt) {
                    if (c == ABS_MT_SLOT) t->slot = v < 0 ? 0 : v > 9 ? 9 : v;
                    else if (c == ABS_MT_TRACKING_ID) { if (v < 0) t->s[t->slot].down = 0; else { t->s[t->slot].down = 1; t->s[t->slot].fresh = 1; } }
                    else if (c == ABS_MT_POSITION_X) t->s[t->slot].x = v;
                    else if (c == ABS_MT_POSITION_Y) t->s[t->slot].y = v;
                } else {
                    if (c == ABS_X) t->s[0].x = v; else if (c == ABS_Y) t->s[0].y = v;
                }
            } else if (ev[k].type == EV_KEY && ev[k].code == BTN_TOUCH && !t->mt) {
                t->s[0].down = ev[k].value != 0;
                if (ev[k].value) t->s[0].fresh = 1;
            } else if (ev[k].type == EV_SYN && ev[k].code == SYN_REPORT) {
                touch_sync(o, t, shown);
            }
        }
    }
}

/* ================================================================ the thread */
static double now_ms(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6; }

static void *screen_thread(void *p) {
    overlay_t *o = p;
    wsb_t *w = o->w;
    o->bufd = PAGE_W;   /* square buffers, big enough for the page turned either way */
    font_load(w);
    layout_load(w);
    land = malloc((size_t)PAGE_W * PAGE_H * 4);
    touch_t t;
    t.fd = -1;
    int tries = 0;
    while (!w->stop && drm_setup(o)) {
        for (int i = 0; i < 2; i++) destroy_buffer(o, &o->buf[i]);
        if (++tries >= 3) { logf_(o, "giving up: no overlay (the page can't be shown)"); goto done; }
        for (int i = 0; i < 30 && !w->stop; i++) usleep(100000);
    }
    if (w->stop || !land) goto done;
    touch_open(o, &t);
    logf_(o, "live");
    int shown = 0, looks = 0, full = 1, fails = 0, was_pick = 0, had_frames = 0;
    unsigned ui_seen = ~0u, geom_seen = ~0u;
    double last_look = 0, last_draw = 0, last_check = 0;
    long retaken = 0;
    unsigned fpx_geom = ~0u;
    wsb_rect_t pend = {0, 0, 0, 0};
    while (!w->stop) {
        if (t.fd >= 0) {
            struct pollfd pf = {.fd = t.fd, .events = POLLIN};
            if (poll(&pf, 1, 5) > 0 && (pf.revents & POLLIN)) touch_read(o, &t, shown);
        } else usleep(5000);
        double now = now_ms();
        if (now - last_look >= 100) {
            int on = locate(o, (looks++ % 5) == 0);
            if (on != o->on_screen) logf_(o, "page %s", on ? "on screen" : "not on screen");
            o->on_screen = on;
            last_look = now;
        }
        /* the folder browser follows the data wheel */
        if (w->pick) {
            float acc = w->scroll_acc;
            int rows = (int)acc;
            if (rows) { w->scroll_acc = acc - (float)rows; wsb_pick_wheel(w, rows); }
        }
        int on = o->on_screen && !o->fmt_unknown && o->have_page;
        if (!on) {
            if (shown) { if (!o->frame_mode) set_plane(o, 0, 0, 0); shown = 0; logf_(o, "hidden"); }
            continue;
        }
        /* newer MPC OS / Gen2: MPC can take the plane back; put it straight back, and when it keeps doing so, paint the page
         * into MPC's own picture instead (FM1EXXL 0.1.13's way), so nothing flickers */
        if (shown && !o->frame_mode && now - last_check >= 10) {
            last_check = now;
            if (!plane_still_ours(o, o->buf[0].fb_id)) {
                if (++retaken <= 20 || retaken % 500 == 0) logf_(o, "MPC took the plane back (%ld times): set again", retaken);
                set_plane(o, o->buf[0].fb_id, o->pl_x, o->pl_y);
                if (retaken >= 3 && o->primary) {
                    g_log_ovl = o;
                    if (!fh_install(frame_log)) {
                        set_plane(o, 0, 0, 0);
                        fh_target(o->fd, o->crtc_id, o->primary);
                        o->frame_mode = 1;
                        shown = 0; full = 1; fpx_geom = ~0u;
                        logf_(o, "frame mode: the page is painted into MPC's picture from now on");
                    } else logf_(o, "frame mode not possible: staying on the plane");
                }
            }
        }
        if (o->frame_mode && fpx_geom != o->geom) {   /* the page's place on the display: a buffer of that size, shared with the hook */
            fh_publish(NULL, 0, 0, 0, 0, 0, NULL, NULL);
            free(o->fpx);
            o->fpx = calloc((size_t)o->pw * o->ph, 4);
            if (!o->fpx) { logf_(o, "frame mode: no memory"); break; }
            fh_publish_shared(o->fpx, o->pl_x, o->pl_y, o->pw, o->ph, frame_check, o);
            fpx_geom = o->geom; full = 1;
        }
        if (now - last_draw < 15) continue;   /* a new picture is put up as soon as it comes (the page draws 30 a second) */
        /* what is new: the bar or the browser (ui_rev), the web page's picture (dirty) */
        unsigned ui = __atomic_load_n(&w->ui_rev, __ATOMIC_ACQUIRE);
        int pick = w->pick, frames = web_has_frames(w);
        if (o->geom != geom_seen || !shown) full = 1;
        wsb_rect_t d;
        pthread_mutex_lock(&w->dirty_lock);
        d = w->dirty;
        w->dirty.w = 0;
        pthread_mutex_unlock(&w->dirty_lock);
        int any = 0;
        if (full || ui != ui_seen || pick != was_pick || frames != had_frames) {
            draw_bar(w);
            if (pick) draw_pick(w);
            else if (frames) copy_web(w, 0, 0, WEB_W, WEB_H);
            else draw_waiting(w);
            pend.x = 0; pend.y = 0; pend.w = PAGE_W; pend.h = (pick || full || pick != was_pick || frames != had_frames || !frames) ? PAGE_H : BAR_H;
            if (pend.h == BAR_H && d.w) { copy_web(w, d.x, d.y, d.w, d.h); pend.h = PAGE_H; }
            ui_seen = ui; was_pick = pick; had_frames = frames;
            any = 1;
        } else if (d.w && !pick && frames) {
            copy_web(w, d.x, d.y, d.w, d.h);
            pend.x = d.x; pend.y = BAR_H + d.y; pend.w = d.w; pend.h = d.h;
            any = 1;
        }
        if (!any) continue;
        if (!o->no_vblank && !o->frame_mode) {
            union drm_wait_vblank wv;
            memset(&wv, 0, sizeof wv);
            wv.request.type = _DRM_VBLANK_RELATIVE | (o->crtc_index ? (unsigned)(o->crtc_index << _DRM_VBLANK_HIGH_CRTC_SHIFT) & _DRM_VBLANK_HIGH_CRTC_MASK : 0);
            wv.request.sequence = 1;
            if (xioctl(o->fd, DRM_IOCTL_WAIT_VBLANK, &wv)) { o->no_vblank = 1; logf_(o, "WAIT_VBLANK: %s (drawing without it)", strerror(errno)); }
        }
        put_rect(o, pend.x, pend.y, pend.w, pend.h);
        last_draw = now;
        if (o->frame_mode) { shown = 1; geom_seen = o->geom; full = 0; continue; }
        if (full || o->geom != geom_seen) {
            if (set_plane(o, o->buf[0].fb_id, o->pl_x, o->pl_y)) {
                if (++fails == 1 || fails % 300 == 0) logf_(o, "SETPLANE: %s (%d so far)", strerror(errno), fails);
                if (errno == EACCES || errno == EPERM) { logf_(o, "not the display's master: no overlay"); break; }
                shown = 0;
            } else { shown = 1; logf_(o, "shown: plane at %d,%d, %dx%d", o->pl_x, o->pl_y, o->pw, o->ph); }
            geom_seen = o->geom;
            full = 0;
        }
    }
    set_plane(o, 0, 0, 0);
    if (o->frame_mode) { fh_publish(NULL, 0, 0, 0, 0, 0, NULL, NULL); fh_target(-1, 0, 0); o->frame_mode = 0; }
done:
    free(o->fpx); o->fpx = NULL;
    for (int i = 0; i < 2; i++) destroy_buffer(o, &o->buf[i]);
    if (t.fd >= 0) close(t.fd);
    free(land); land = NULL;
    logf_(o, "stopped");
    return NULL;
}

void wsb_screen_start(wsb_t *w) {
    overlay_t *o = calloc(1, sizeof *o);
    if (!o) return;
    o->w = w;
    o->fd = -1;
    w->screen = o;
    if (access("/proc/self/fd", R_OK)) { wsb_log(w, "no /proc/self/fd: no overlay"); return; }
    if (pthread_create(&o->thread, NULL, screen_thread, o) == 0) o->started = 1;
    else wsb_log(w, "no screen thread");
}

void wsb_screen_stop(wsb_t *w) {
    overlay_t *o = w->screen;
    if (!o) return;
    if (o->started) pthread_join(o->thread, NULL);
    free(o);
    w->screen = NULL;
}
