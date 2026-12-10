# MPC OS screen overlay drawing and usage

A framework for MPC OS / Force VST2 plugins that need **their own live graphics on the MPC screen**: touch pads, meters,
firmware screens, jog wheels, a whole web page. It works the same on:

| Machine | MPC OS | How it draws |
|---|---|---|
| Akai Force | 3.9.1 | **Layer mode**: a spare hardware layer above MPC's picture |
| Akai Force / Gen1 MPCs | 3.10.x, 3.11 beta | **Frame mode**: painted into MPC's own picture |
| Gen2 MPCs (Live III, XL, One G2, Key 37 G2) | 3.x | **Frame mode** |

## Why

On the Force with 3.9.1 a plugin can draw on a spare display layer and MPC leaves it alone. On newer MPC OS and the Gen2
MPCs, MPC **clears that layer on every redraw**, so the graphics flicker, flash only when touched, or stay black.

## How

The plugin starts on the layer. If MPC takes it back 3 times, the plugin switches by itself to **frame mode**:

1. Inside MPC's process, MPC's display calls (atomic commit, page flip, set plane, set CRTC) pass through a small function
   that forwards every call unchanged.
2. Just before MPC shows a picture, the plugin checks that its page is in it (2×2 corner markers in the skin) and paints
   its graphics into that picture.
3. It paints only where the skin has the **key colour RGB (6, 14, 4)**, so MPC's Q-Link panel, popups and menus always stay
   on top.

On a Force with 3.9.1 nothing changes: the plugin keeps using the layer. One source tree builds for armv7 and aarch64.

## What's here

| Path | What |
|---|---|
| `src/frame_hook.h`, `src/frame_hook.c` | The framework (link `-ldl -lpthread`) |
| `example/wsb_screen.c`, `example/wsb_drm.inc` | A complete user of it (WEBSHRUB 0.1.8): layer mode, the switch, page finding, drawing, the touch reader for armv7 and aarch64 |
| `tools/skin_post_example.py` | Skin art for frame mode: key-colour background, corner markers, MPC widgets made invisible where the plugin draws |
| `docs/MPC-Screen-Overlay-Framework.pdf` | The full explanation: how it was found, API, internals, how to build or update a plugin with it (also as `docs/OVERLAY-FRAMEWORK.md`) |

## Using it in a plugin (short version)

1. Add `frame_hook.c` to the armv7 and aarch64 builds.
2. In DRM setup, record MPC's primary plane as well as a spare plane.
3. Draw on the layer. Every 10 ms check it's still yours; after 3 take-backs call `fh_install()`, then `fh_target()`.
4. In frame mode, render into a packed buffer: `fh_publish_shared()` once, then `fh_paint_current(rect)` per change. Use
   alpha 0 for markers and anything not yours.
5. Skin: the key colour wherever you draw, no MPC widgets there, corner markers on every page that draws.
6. Touch: open the device with `INPUT_PROP_DIRECT` first and read `struct input_event` (64-bit on Gen2).
7. Package armv7, aarch64 and SDK zips with `plugin.json` (MPC OS 3.10.1+).

The PDF has the details, the code and the full checklist.

## Status

| Plugin | Version | Status |
|---|---|---|
| FM1EXXL | 0.1.13 | Frame mode confirmed on a Gen2 MPC with MPC OS 3.11 beta (2026-12-07) |
| WEBSHRUB | 0.1.8 | Full-page frame mode, built and packaged; not yet run on a device |

Plugins that draw outside the wrapper and will move to it: VADER (on-device screen), XYZ / XYZ-SOUND / XYZ-SPLIT,
reMixXXL.

## Credits and licence

Developed in FM1EXXL (sunskiefer/FM1EXXL), built on the XYZ / VADER layer recipe, and inspired by open-mpc's draw-handler
addin for the MPC Sample. Thanks to the FM1EXXL tester on Gen2 / MPC OS 3.11 beta.

Licence: PolyForm Noncommercial 1.0.0 (see LICENSE). Bundled or referenced third-party code keeps its own licence.
