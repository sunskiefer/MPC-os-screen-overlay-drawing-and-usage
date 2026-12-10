# MPC Screen Overlay Framework

**Plugins that draw on the screen on Gen2 and new MPC OS** · L'Cronx · December 2026

A small, reusable framework for MPC OS / Force VST2 plugins that need **their own live graphics on the MPC screen**: an
overlay over the plugin page, such as a touch pad, meters, firmware screens or a whole web page. It works on:

| Machine | MPC OS | How it draws |
|---|---|---|
| Akai Force | 3.9.1 | **Layer mode**: a spare hardware layer (DRM overlay plane) above MPC's picture |
| Akai Force / Gen1 MPCs | 3.10.x, 3.11 beta | **Frame mode**: painted into MPC's own picture |
| Gen2 MPCs (Live III, XL, One G2, Key 37 G2) | 3.x | **Frame mode** |

The plugin starts in layer mode and switches to frame mode by itself when MPC won't leave the layer alone. One source tree
builds for armv7 (Force / Gen1) and aarch64 (Gen2).

Used in **FM1EXXL 0.1.13** (confirmed on Gen2 / MPC OS 3.11 beta, 2026-12-07) and **WEBSHRUB 0.1.8** (built, not yet run on
a device).

## 1. Why a framework is needed

On the Force with 3.9.1, a plugin can put its graphics on a spare display layer and MPC leaves it alone. XYZ, FM1EXXL and
WEBSHRUB were all built that way.

On newer MPC OS and on Gen2, MPC updates the display with atomic commits and **clears or takes back the spare layer on every
redraw**. Graphics on it flicker, flash only when something is touched, or stay black. A plugin needs another way to get its
pixels on screen without fighting MPC.

## 2. How it was found (FM1EXXL 0.1.9 → 0.1.13)

A tester ran FM1EXXL on a Gen2 MPC with MPC OS 3.11 beta and reported each step back:

| Build | What we tried | Result |
|---|---|---|
| 0.1.9 | Check the layer every 10 ms and put it back | Still flickered: MPC clears it on every update |
| 0.1.10 | **Frame mode**: paint into MPC's own picture (idea from open-mpc's draw-handler addin on the MPC Sample) | Right idea, screens black |
| 0.1.11 | MPC's pictures were read-only through the shared-buffer route; open them through MPC's own display connection instead | Screens showed |
| 0.1.12 | MPC's Q-Link panel covered the top-left marker, so the page looked gone | Page counts as present while either corner marker shows |
| 0.1.13 | MPC's selection highlight was drawn into the screen holes | Screens are no longer buttons. **Confirmed working** |

## 3. How frame mode works

1. **Start in layer mode.** Every 10 ms, check that the layer is still ours. After MPC takes it back 3 times, switch to frame
   mode (on 3.9.1 that never happens).
2. **Catch MPC's display calls.** Inside MPC's process, the `ioctl` entries of MPC and its libraries are pointed at a
   passthrough function. It forwards every call unchanged and only looks at the calls that put a picture on the display:
   atomic commit, page flip, set plane, set CRTC.
3. **Paint just before a picture is shown.** If the plugin's page is in that picture (its corner markers), the plugin's
   graphics are painted into it. When only the plugin's graphics change, the changed rectangle is painted into the picture
   already on the display.
4. **Paint only our pixels.** The skin uses one near-black **key colour, RGB (6, 14, 4)**, wherever the plugin draws. A pixel
   is painted only if it shows the key colour or what we painted there last time. MPC's Q-Link panel, popups and menus are
   never painted over, so they stay on top.
5. **Never paint the markers**, so the page can be found in every picture.
6. Touch is read directly from the touchscreen, as before. On Gen2 the framework picks the device that reports itself as a
   touchscreen, and reads 64-bit input events.

## 4. Framework files

| File | Job |
|---|---|
| `frame_hook.h / .c` | Hook MPC's display calls, open MPC's pictures, paint into them (process-wide) |
| the plugin's screen thread (`wsb_screen.c` / `screens_ovl.c`) | Layer mode, the switch to frame mode, drawing, page finding, touch |
| DRM setup (`wsb_drm.inc`) | MPC's CRTC, a spare plane, **MPC's primary plane** |
| `skin_post.py` | Skin art: key colour, corner markers, invisible MPC widgets where we draw |

## 5. API (`frame_hook.h`)

```c
#define FH_KEY_R 6
#define FH_KEY_G 14
#define FH_KEY_B 4
static inline int fh_is_key(uint32_t px);                     /* the key colour, either R/B order */

int  fh_install(void (*log)(const char *));                   /* hook ioctl once per process; 0 = ok */
void fh_target(int fd, uint32_t crtc_id, uint32_t primary);   /* MPC's display fd, CRTC, primary plane; fd -1 = off */
typedef int (*fh_check_fn)(void *ctx, const uint8_t *map, uint32_t pitch,
                           uint32_t w, uint32_t h, uint32_t fmt);
void fh_publish(const uint32_t *px, int x, int y, int w, int h, int blend,
                fh_check_fn check, void *ctx);                /* copied */
void fh_publish_shared(uint32_t *px, int x, int y, int w, int h,
                       fh_check_fn check, void *ctx);         /* read in place */
void fh_paint_current(int x, int y, int w, int h);           /* changed part, display coords; w <= 0 = all */
void fh_stats(long *commits, long *painted);
```

Pixels are 32-bit `0xAARRGGBB`. **Alpha 0 = not ours** (leave MPC's pixel), **alpha 255 = ours**.

## 6. Internals

**Hooking** (`fh_install`): walk every loaded object with `dl_iterate_phdr`, find the `DT_JMPREL` / `DT_REL(A)` entries for
`ioctl` whose slot points at libc's `ioctl`, `mprotect` the page and swap in `fh_ioctl`. libc, the loader, the vdso and the
plugin itself are skipped. The library pins itself with `RTLD_NODELETE`, so the hook never points at unloaded code.
`ElfW()` makes the same code work for REL (armv7) and RELA (aarch64).

```c
g_real = (ioctl_fn)dlsym(RTLD_DEFAULT, "ioctl");
dladdr((void *)fh_install, &di);
dlopen(di.dli_fname, RTLD_NOW | RTLD_NOLOAD | RTLD_NODELETE);    /* pinned for good */
dl_iterate_phdr(patch_object, NULL);
/* patch_object(): each relocation whose symbol is "ioctl" */
void **slot = (void **)(base + r_offset);
if (*slot != (void *)g_real) continue;                 /* only slots that point at libc's ioctl */
mprotect(page, pg * 2, PROT_READ | PROT_WRITE);
__atomic_store_n(slot, (void *)fh_ioctl, __ATOMIC_SEQ_CST);
```

**Passthrough** (`fh_ioctl` / `shown_fb`): for MPC's display fd only, read the FB about to be shown:

- an atomic commit's `FB_ID` for MPC's primary plane (the property id is looked up once in `fh_target`; test-only commits
  are ignored)
- a page flip or set-CRTC on our CRTC
- a set-plane on the primary plane

Then paint, then always call the real `ioctl`.

```c
static int fh_ioctl(int fd, unsigned long req, void *arg) {
    if (g_on && fd == g_fd && arg && (req == DRM_IOCTL_MODE_ATOMIC || req == DRM_IOCTL_MODE_PAGE_FLIP ||
                                      req == DRM_IOCTL_MODE_SETPLANE || req == DRM_IOCTL_MODE_SETCRTC)) {
        uint32_t fb = shown_fb(req, arg);
        if (fb) { lock; paint_locked(fb, 0, 0, 0, 0); unlock; }
    }
    return g_real(fd, req, arg);                /* always passed on unchanged */
}
```

**Opening MPC's pictures** (`fb_get`, 4-entry LRU cache, since MPC cycles 2–3 pictures):

- `GETFB2` gives the handle, pitch, size and format.
- First choice is `MAP_DUMB` plus `mmap` on MPC's own DRM fd, which is writable on MPC 3 / 3.11 beta.
- The fallback is a PRIME dma-buf export opened `DRM_RDWR`, which is read-only there.
- GETFB2's own handle is closed afterwards with `GEM_CLOSE`; the mapping keeps the picture.

**Painting** (`paint_locked`):

```c
if (g_check && !g_check(g_ctx, f->map, f->pitch, f->w, f->h, f->fmt)) return;   /* not our page */
for (y = y0; y < y1; y++) for (x = x0; x < x1; x++) {
    uint32_t cur = d[x] | 0xff000000u;
    if (!(mn[x] && cur == mn[x]) && !fh_is_key(cur)) { mn[x] = 0; continue; }   /* MPC's pixel: leave it */
    uint32_t c = p[x];
    if ((c >> 24) == 0) { if (mn[x]) { d[x] = key; mn[x] = 0; } continue; }     /* alpha 0: not ours */
    if (sw) c = swap_rb(c);                                                       /* XBGR pictures */
    d[x] = mn[x] = c | 0xff000000u;
}
```

`mine[]` (`mn`) remembers, per picture and per pixel, what we wrote last time. dma-buf pictures are wrapped in
`DMA_BUF_IOCTL_SYNC`. MPC's commits paint the whole box; `fh_paint_current(rect)` paints only the changed rectangle.

**Switching** (the plugin's screen thread):

```c
if (type == 1 && gp.crtc_id == o->crtc_id) o->primary = planes[i];   /* DRM setup: MPC's picture */

if (!plane_still_ours(o, o->buf[0].fb_id)) {            /* every 10 ms: fb/crtc ours? zpos on top? */
    set_plane(o, o->buf[0].fb_id, o->pl_x, o->pl_y);    /* put it back */
    if (++retaken >= 3 && o->primary && !fh_install(frame_log)) {
        set_plane(o, 0, 0, 0);
        fh_target(o->fd, o->crtc_id, o->primary);
        o->frame_mode = 1;
    }
}
o->fpx = calloc((size_t)o->pw * o->ph, 4);             /* the page as it lies on the display */
fh_publish_shared(o->fpx, o->pl_x, o->pl_y, o->pw, o->ph, frame_check, o);
```

**Is the page still there?**

```c
static int page_known(const fbmap_t *m, const overlay_t *o) {   /* either corner: the Q-Link panel may cover one */
    return marker_rot(m, o->rot, o->lw, o->lh, o->box_x, o->box_y, MARK_TL) ||
           marker_rot(m, o->rot, o->lw, o->lh, o->box_x + PAGE_W - 2, o->box_y + PAGE_H - 2, MARK_BR);
}
```

## 7. Building a plugin on the framework

**Skin**

- The key colour (6, 14, 4) everywhere the plugin will draw.
- No MPC widget pixels in those areas: make knob filmstrips and label colours transparent (`"colour": "00000000"`), or
  place widgets outside them.
- 2×2 corner markers on every page that draws: top-left `MARK_TL`, bottom-right `MARK_BR`. Use different top-left colours
  per page if the plugin must know which page is up.

**Code**

1. Add `frame_hook.c` to the build (armv7 and aarch64; link `-ldl -lpthread`).
2. In DRM setup, record MPC's primary plane (`type == 1` on your CRTC) as well as a spare plane.
3. Draw on the layer as usual. Every 10 ms, call `plane_still_ours()`: put the layer back if it was taken, and after 3
   take-backs call `fh_install()`, then `set_plane(off)` and `fh_target(fd, crtc, primary)`.
4. In frame mode, render into a packed buffer the size of your box on the display. Call `fh_publish_shared()` once per
   geometry, then `fh_paint_current(rect)` for each change.
5. Write alpha 0 for marker pixels and anything that isn't yours.
6. Page check: accept the page while **either** corner marker shows.
7. Exit: `fh_publish(NULL, …)`, `fh_target(-1, 0, 0)`.
8. Only one plugin instance per process owns the display.

**Touch**

- Open the touchscreen with `INPUT_PROP_DIRECT` first, then any device with positions.
- Use the kernel's `struct input_event` (16 bytes on armv7, 24 bytes on aarch64).
- Map raw positions to display pixels with the device's axis ranges, then to page coordinates with the same rotation used
  for drawing.

**Packaging for all machines**

- `armv7` zip (Force / Gen1), `aarch64` zip (Gen2), and an SDK zip (MPC OS 3.10.1+, both builds in one folder, copied by
  hand), made with the catalog's packaging tools (`release.py`, `sdk_zip.py`).
- MPC OS 3.10.1+ needs the `plugin.json` those tools write.
- Anything a plugin runs (helpers, a browser) should live in the plugin's own folder: on Gen2 and new OS, USB/SD/SSD drives
  are mounted `noexec`, but the plugin's folder can run code. Keep `/tmp` as a last resort.

## 8. What it makes possible

- **Overlays on any MPC:** live graphics the skin format can't do (meters, firmware screens, X/Y pads, step grids, a whole web
  page), the same on the Force (old and new OS) and on Gen2.
- **MPC's UI stays on top for free:** the Q-Link panel, popups and menus are never painted over.
- **One code path:** the automatic fallback means a plugin built on the framework behaves exactly as before on 3.9.1 and
  switches itself on newer firmware.

## 9. Costs and limits

- **CPU:** painting happens inside MPC's own display updates. Keep drawn areas small and paint only what changed. A
  full-page overlay (WEBSHRUB) is the heaviest case.
- **Tearing:** a change painted into the picture already on the display can tear for one frame. The next MPC commit paints a
  clean picture.
- **It depends on MPC's current display path:** CPU-mapped pictures handed to the display through DRM ioctls. If a future
  MPC OS composes on the GPU or stops letting its pictures be opened for writing, frame mode stops working. The plugin then
  stays on the layer, and its sound and controls keep working.
- **MPC's process:** the plugin runs inside MPC, as all VST2 plugins on these machines do. Nothing is installed into the
  system.

## 10. What it means for VADER and the other L'Cronx plugins

Plugins that only use the wrapper's skin (knobs, buttons, Q-Links) need nothing: MPC draws them itself on every machine.
Every plugin that **draws outside the wrapper** (its own picture on a display layer, and usually its own touch reading) needs
this framework to work on new MPC OS and Gen2. The quick test: if its source calls `DRM_IOCTL_MODE_SETPLANE` or opens
`/dev/input` itself, it belongs here.

| Plugin | What it draws outside the wrapper | What the framework changes |
|---|---|---|
| **VADER** (future update) | The 0.5.x live screen (`src/overlay.c`): the orbit/shape picture drawn on a layer over the screen box. Set aside for the phone companion screen | An on-device screen can come back on the Force (old and new OS) and on Gen2. Only the screen box (656×296) is painted, which keeps the cost small. The box art becomes the key colour, and its existing markers are used. PLUG and the companion screen stay as they are |
| **XYZ / XYZ-SOUND / XYZ-SPLIT** (Pseudo-X-Y-pad) | The X/Y pad on a layer, with touch read directly | Add `frame_hook`, paint the pad box in the key colour, add an aarch64 build, and read touch with 64-bit events on Gen2 |
| **reMixXXL** (and reMixXXL CUE) | The spinning jog wheels on a layer, with touch read directly. The waveform code is dormant | Needed for the Gen2 / new OS port: the wheels in frame mode, and touch through the same reader. The dormant waveform could later go through the same path |
| **FM1EXXL** | The 4 firmware screens | Where the framework came from: 0.1.13, confirmed on Gen2 |
| **WEBSHRUB** | The whole page (web browser picture, bar, folder browser) | 0.1.8: full-page frame mode |

**Updating one of them, step by step**

1. Start from the last tested version of the plugin (the house rule), and give the update a new version number.
2. Copy `frame_hook.c / .h` in unchanged. Add the primary-plane line to its DRM setup, and add the take-back check and the
   switch to its screen thread.
3. Point its drawing at the packed buffer in frame mode, with alpha 0 for markers and anything not its own.
4. Change its skin art so the drawn area is the key colour (6, 14, 4), and make any MPC widget transparent there.
5. Use the 64-bit-safe touch reader (`struct input_event`, `INPUT_PROP_DIRECT` first).
6. Build armv7 and aarch64, and package armv7 / aarch64 / SDK zips with `plugin.json`. Mark the new builds "not yet run on a
   device" until someone tests them.
7. On a Force with 3.9.1 the plugin keeps using the layer exactly as before, so its tested behaviour there doesn't change.

## 11. Status

| Plugin | Version | Status |
|---|---|---|
| FM1EXXL | 0.1.13 | Frame mode confirmed on a Gen2 MPC with MPC OS 3.11 beta (2026-12-07) |
| WEBSHRUB | 0.1.8 | Full-page frame mode, built and packaged; not yet run on a device |
| WEBSHRUB | 0.1.7 | Layer mode, tested on the Force (MPC OS 3.9.1) |

## Credits

Developed in FM1EXXL (sunskiefer/FM1EXXL, `src/frame_hook.c`), built on the XYZ / VADER layer recipe, and inspired by
open-mpc's draw-handler addin for the MPC Sample. Thanks to the FM1EXXL tester on Gen2 / MPC OS 3.11 beta.
Licence: PolyForm Noncommercial 1.0.0 (L'Cronx). Bundled third-party code keeps its own licence.
