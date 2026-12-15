# AGENTS.md

Guide for coding agents (and humans) working on AstroML. The README covers what the project
is for; this file covers how the code is put together and how to change it safely.

## What this is

AstroML is a Magic Lantern **module** (`ASTRO.MO`) for the **Canon 6D, firmware 1.1.6**, built
against magiclantern_simplified `ed3e7c0`. It provides blind plate solving, a catalogue target
picker with a Live View guide arrow, polar alignment (north and south), and star focusing.
It is a rewrite of Midnight; `template_midnight/` (gitignored, optional) is the original that
the regression tests compare against.

The camera has an ARM CPU with **no FPU** and very little memory. All camera code is integer
fixed-point; angles are `1e-4 degree` integers, unit vectors are Q30, image pixels are Q4.

## Layout

| Path | Contents |
|---|---|
| `astro/` | Camera glue, built only with the ARM toolchain inside the ML tree: menu (`menu.c`), the single worker task (`worker.c`), Live View capture and solving (`capture.c`, `solve*.c`, `live.c`), drawing (`draw.c`), guiding (`guide.c`), polar alignment (`polar.c`), focus, location from photo GPS EXIF (`location.c`), USB/PTP to the companion (`usb.c`). |
| `astro/core/` | Portable C with no ML/DryOS headers. Compiled with host gcc for the tests. Solver (`sky_*.c`), WCS (`wcs.c`), star detection, overlays (`scene*.c`), time and alt/az, EXIF, polar geometry (`polar_math.c`), autofocus, PTP record packing. |
| `cameras.toml` | Every camera-specific value. Build, symbol checks, QEMU and tests all read it. Add or change a camera here and nowhere else. |
| `tools/` | `astroml` Typer CLI: `data` (sky index, catalogues), `package`, `cameras`, `fixtures`, `qemu`, `test`. All paths come from `tools/paths.py`. |
| `scripts/` | `setup_env.sh` (one-time: venv, ML tree, ARM toolchain, per-camera ML builds, data) and `build.sh` (module build + symbol check, `--package` for the zip). |
| `tests/` | pytest + ctypes over `astro/core` (`native.py` compiles it with UBSan). `camera_model.py` is an independent float camera model. `tests/data/*.PGM` are real 6D frames. |
| `companion/` | Separate Python package: a host-side app that talks to the camera over PTP (web UI, mount drivers, dithering, session planning). Has its own `pyproject.toml` and tests. |
| `roms/<camera>/` | **Gitignored, proprietary.** Canon ROM dumps for QEMU: `ROM0.BIN`, `ROM1.BIN`, and `SFDATA.BIN` (serial flash, needed by the 6D). Never commit them. |
| `.build/`, `.venv/`, `.astro-data/` | Gitignored outputs of setup: ML tree, toolchain, qemu-eos, generated sky index and catalogues. |

## Setup and commands

```sh
scripts/setup_env.sh          # once; downloads ML, the ARM toolchain, builds data (no sudo)
scripts/build.sh --package    # astro/build/astro.mo + dist/astroml.zip
astroml test all [--fast]     # host tests; --fast skips the slow statistical solver run
astroml test format-check     # clang-format (.clang-format)
astroml qemu setup            # build qemu-eos into .build/
astroml qemu sd --camera 6D   # virtual SD card with ML + the module
astroml qemu run --camera 6D --trim-rom0
```

Host requirements: `gcc`, `make`, `rsync`, `clang-format`, and [uv](https://docs.astral.sh/uv/)
(preferred; `setup_env.sh` also finds it in `~/.local/bin`, and falls back to `python3 -m venv` +
pip without it). Python deps live in `pyproject.toml`: extras `test` (pytest) and `build`
(docutils, whose `rst2html` ML's module build calls). Run tools from `.venv/bin/` or `uv run`.

`setup_env.sh` downloads an x86_64 ARM toolchain only when `arm-none-eabi-gcc` is not on PATH; on
an aarch64 host install `gcc-arm-none-eabi` + `libnewlib-arm-none-eabi` from the distribution.
ML's `readme2modulestrings.py` imports `distutils`, which Python 3.12+ removed: setup writes a
one-function stand-in to `.build/pyshim/`, and both scripts put it on `PYTHONPATH`.
QEMU build deps: `pkg-config libglib2.0-dev libpixman-1-dev zlib1g-dev ninja-build flex bison`;
the card tools need `mtools` (`mmd`, `mcopy`, `mdel`) on PATH. GTK is optional: without its headers
`astroml qemu setup` builds headless, so use `run --display none` and `keys --screenshot`.
In QEMU, `delete` opens ML, `spc` is SET, `q` opens a submenu, `right` switches tabs.

The 6D's `ROM0.BIN` holds the flash twice; `--trim-rom0` makes a halved copy under
`.build/roms/`.

Tests that need the generated sky index skip themselves when `.astro-data/` is missing
(`astroml data all`). `test_regress.py` needs `template_midnight/` (`astroml data reference`).

## Rules for changes

- **Core vs glue.** Put any logic that can be computed without the camera in `astro/core/` and
  test it from `tests/`. Glue in `astro/` should only capture, call core, draw and format text.
- **No floating point, no libc beyond what ML exports.** Use `fixed_math.h` (`astro_sincos`,
  `astro_atan2`, `astro_isqrt64`) and `sphere.h`. Watch int64 overflow in products of Q30 values.
- **Imports are checked.** `build.sh` checks every symbol the module imports against each
  camera's ML symbol list. A new libc/DryOS call may build and still be refused.
- **One worker.** Long work runs on the worker task (`worker.c`), started from menu handlers via
  `astro_request(ASTRO_ACTION_...)`. Foreground actions must poll `astro_cancel_requested()`.
  `astro_action` values are sent to the companion over USB: add new foreground actions right
  after the last foreground one, not in the middle.
- **Drawing.** Anything drawn on the bitmap overlay must be erased exactly (redraw in
  `COLOR_EMPTY`) and drawn under `BMP_LOCK`. Analysis images are 360x240; `astro_liveview_map`
  maps them to the 720x480 overlay.
- **Bindings.** When a core struct or function changes, update the ctypes mirror in
  `tests/native.py`; layouts must match byte for byte.
- **Style.** `.clang-format`, C99 (`gnu99`), GPL-2.0-only SPDX header on every file, comments that
  explain *why*. See `docs/CODE_STYLE.md` when present.
- **Data and privacy.** Never commit ROMs, `tests/data/raw/` CR2 originals (they carry serial
  numbers), or generated catalogues.

## Polar alignment (how it works)

The tracker turns the camera about its RA axis, so a sky point at any fixed pixel moves on a
circle around that axis. Two plate-solved frames taken **before and after turning the RA axis**
(at least 15 degrees, 30-90 recommended) are enough: the displacement of every pixel between
them is perpendicular to the axis, so cross products of two displacements give the axis
exactly, whatever the lens (`astro_polar_find_axis`). The axis' pixel is then fixed in the image
while the alt/az knobs move the whole mount, so Live View keeps re-solving and
`astro_polar_measure` reports the axis-to-pole error split into altitude and azimuth.

Menu flow (`Astro -> Polar alignment`):

0. **Find the pole** (optional, essential in the south): live arrow from the frame centre to
   the celestial pole of date, with its distance. Octans has no bright star (sigma Octantis is
   magnitude 5.4), so aim roughly at altitude = latitude, due south, and follow the arrow.
1. **Capture A**, tracking on, pointing near the pole.
2. **Rotate RA** 30-90 degrees, **capture B**. The axis is found and the remaining error shown
   ("Axis 0.52 deg off"): repeating 1 and 2 after adjusting is the verification.
3. **Adjust**: turn the alt/az knobs until the pole circle meets the reticle. With a location
   (`Location`, from a GPS-tagged photo) the path is drawn as an L, circle -> elbow ("ALT") ->
   reticle ("AZ"), and the text reads "Alt UP 0.25  Az LEFT 0.10 (east)"
   (`astro_polar_plan_moves`). Left/right are as seen behind the mount facing the pole: azimuth
   grows to the right at either pole, so that rule never flips, while the compass word does
   (left is west in the north, east in the south).
4. **Drift check**: with tracking on, re-solves for a few minutes and reports drift in
   arcsec/min, split into RA (tracker speed or balance) and Dec (polar error), plus the longest
   exposure that keeps drift under one full-size photo pixel (`core/drift.c`, `image_width_px`
   from `cameras.toml`).

**Photo source.** Live View cannot show the faint southern polar field, so `Polar alignment ->
Source` can be `Photo`: every step then takes a picture with the camera's own exposure settings
(`take_a_pic`), waits for the file counter to move, reads the review image from playback
(`astro_capture_photo` in `capture.c`, same buffer as the gallery solve) and shows it full screen
(`astro_result_show_polar`). Find and Adjust wait for SET before each next photo (`run_frames`
in `polar.c`), Drift repeats on its own; Q stops. A, B, Adjust and Drift must use one source, since
the axis is a pixel and the Live View and playback buffers need not crop the sensor alike
(`same_source_as_a`). For the same reason every frame must keep A's image scale
(`same_scale_as_a`): with Canon's Auto rotate on, a photo the RA turn rolled past ~45 degrees is
tagged portrait and shown rotated and shrunk in playback, which silently corrupts the axis.
Polar replay goes through the same loop, so QEMU exercises it.

**Full-screen view.** Results (one-shot solves, polar photo/replay frames) are drawn by
`result_view.c` over Canon's *playback* screen with Canon's front buffer held
(`canon_gui_disable_front_buffer`): the shooting screen keeps repainting its clock, battery and
GPS icon over anything drawn on it. Closing only requests the mode switch back
(`SetGUIRequestMode(0)`), because it runs in the key handler. QEMU cannot show photos in playback
(they decode black), so "Solve -> Last photo" can only be checked end to end on the camera;
`Developer -> Solve image file` exercises the same view.

The hemisphere comes from the location's latitude, or without one from the sign of the
declination the camera (step 0) or the found axis (steps 2-3) points at. Core functions take
the hemisphere explicitly and are tested for both (`tests/test_polar.py`,
`test_sky_solver.py::test_south_pole_is_covered`).

**Refraction needs no correction.** A solve maps each pixel to the catalogue position of the
star seen there, so an axis reported on the pole physically points at the refracted pole, where
the stars near it appear to turn. That is what an unguided tracker wants (and what a polarscope
gives). `test_polar.py::test_aligned_axis_points_at_the_refracted_pole` simulates it.

**Testing without a sky.** `astroml fixtures polar .astro-data --south --error 0.5` renders
`POLARA.PGM`/`POLARB.PGM` (camera 2 degrees from a mount axis that misses the pole by 0.5,
before and after a 50 degree RA turn); `astroml qemu sd` copies them to the card. With
`Developer -> Polar replay` ON, steps 0-3 solve those files once each instead of Live View, so
the whole camera-side flow runs in QEMU (step 2 should report about "0.50 deg off"; the emulator
clock's date shifts the pole of date slightly). `tests/test_polar_pipeline.py` runs the same
frames through detection, solving and the polar maths on the host.

## Target catalogues

`tools/data/dso.py` builds `DSO.BIN/.KEY/.NAM`. Catalogue IDs (M, NGC, IC, C, B, Sh2, Named) are
shared with `astro/core/catalog.h`. "Named" is a short alphabetical list (`NAMED` in `dso.py`)
of showpieces by name, weighted to the southern sky (Magellanic Clouds, Carina Nebula, Omega
Centauri, 47 Tucanae...); the LMC has no M/NGC/IC/C number at all. Its picker label and overlay
label are the common name. When the list changes, update `astro_catalogue_max` in
`astro/core/catalog.c` and the menu help; `tests/test_catalog_named.py` checks both match.
