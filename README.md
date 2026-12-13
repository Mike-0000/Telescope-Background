# Telescope Background

A live Windows wallpaper for gigapixel telescope images, made for the NASA Nancy Grace Roman
Space Telescope first images (released 2026-12-07). The pan is never scaled: one image pixel is
one screen pixel. It pans very slowly across each image until every part with content has been
on screen, crossfades to the next image, and loops.

- **Lossless.** While panning, pixels go from the source file to the screen unchanged. The
  custom decoder is bit-exact, the cache stores raw RGB, and the GPU copies tiles with
  `CopySubresourceRegion` (no filtering, no resampling, no color conversion). The pan moves in
  whole pixels. `--verify-screen` checks this on the real desktop.
- **Overviews.** Every 4 passes the pan eases to a stop, zooms out (4x by default) to show the
  passes just toured, holds, zooms back in to the very same pixel and eases back to speed, in
  about 24 s. This is the only time a downscaled view is shown; `overview=0` turns it off.
  Optionally every Nth overview pulls back to the **whole image** instead, trimmed to its
  largest rectangle without the ragged black edges (`overview_whole_every`).
- **Behind the desktop icons**, like a normal wallpaper, on both Explorer layouts (Windows 11
  24H2+ and older Windows 10/11).
- **No third-party libraries.** C++17 and Windows APIs only (Win32, Direct3D 11, DXGI). The
  TIFF/BigTIFF decoder, LZW and Deflate (inflate) are written from scratch. Other formats
  (PNG, JPEG, BMP, ...) go through the Windows Imaging Component, which is part of Windows.
- **Light.** About 3-4% of one CPU core, ~0.1% GPU and ~40 MB of RAM while panning. Tiles are
  read with unbuffered I/O, so streaming tens of gigabytes doesn't fill memory.

## Install

**[Download TelescopeBackground-Setup.exe](https://github.com/Mike-0000/Telescope-Background/releases/latest/download/TelescopeBackground-Setup.exe)**
and double-click it. That is the whole install; do the same on every PC.

- Windows 10 or 11, 64-bit, any GPU with Direct3D 11. Installs for your account only; no
  administrator rights.
- Setup asks where to keep the images (it suggests a drive with enough room), then downloads
  NASA's six Roman images (18 GB) in the background. Each one is prepared once and the
  downloaded TIFF is deleted; the prepared copies take about 30 GB in all. The first image
  (Fornax A, 1.1 GB) is on your desktop within minutes; hover over the tray icon to see the
  progress. Your normal wallpaper stays until then.
- The program is not code-signed, so SmartScreen may say "Windows protected your PC": click
  **More info**, then **Run anyway**.
- **Update:** run a newer Setup; it keeps your images, progress and settings.
- **Uninstall:** Settings > Apps > Installed apps > Telescope Background. It asks whether to
  delete the images too.

What Setup does: it copies the program to `%LOCALAPPDATA%\TelescopeBackground`, starts it at
sign-in (HKCU `Run` key), adds a Start menu shortcut and a Settings > Apps entry, and starts it.

### Your own images

Put any TIFF/BigTIFF, PNG, JPEG or BMP into the images folder (tray > Open images folder). The
first time the wallpaper sees an image, it decodes it once into a tile cache (about 3 bytes of
disk per pixel), in a background process at below-normal priority. Images you add are never
deleted. `TelescopeBackground.exe --prepare` does it in the foreground with progress output.

### Build from source

```powershell
build.cmd                                  # Visual Studio 2022 or later with the C++ workload
build\TelescopeBackground.exe              # the one-click setup, same as the release download
build\TelescopeBackground.exe --install --images D:\Telescope\images --cache D:\Telescope\cache
build\TelescopeBackground.exe --run        # run from the build folder without installing
```

### Releasing

GitHub Actions (`.github/workflows/build.yml`) builds every push and runs the decoder tests. To
publish a release, bump `src/version.h` and push a matching tag:

```powershell
git tag v1.4.0; git push origin v1.4.0
```

The workflow attaches `TelescopeBackground-Setup.exe` and its SHA-256 to the release, and the
download link above always points at the newest one.

## Use

Tray icon (star): right-click for **Next image**, **Previous image**, **Pause**, **Open images
folder**, **Settings...** and **Exit**. Hover it to see the current image, its progress and the
time left. Left-click to pause or resume.

Command line, run against the running instance:

| | |
|---|---|
| `--next`, `--prev`, `--pause`, `--resume`, `--exit` | control it |
| `--status` | what it is showing (image, offset, progress) |
| `--settings` | open the settings window |
| `--verify-screen` | pause, capture the desktop, compare with the image pixels, resume |
| `--check-paths [W H]` | plan every prepared image and check that no position shows margin or solid black |
| `--check-overviews [W H] [--zoom Z] [--whole N]` | plan every prepared image's overviews and check each wide view against the margin; per image it prints the largest zoom the image allows, the zooms its stops got, the disk read and staging lead of the largest, its whole-image rectangle, and why any block has no overview. `--zoom` and `--whole` try another `overview_zoom` or `overview_whole_every` without saving it |
| `--prepare` | build missing caches now |
| `--download-images [DIR]` | download the missing NASA images now (resumable) |
| `--uninstall [--delete-data]` | remove; `--delete-data` also deletes the NASA images, prepared copies and settings |
| `--uninstall` | stop and remove (keeps images, caches and settings) |

From PowerShell, pipe the output (`... --status | Out-String`) so the shell waits for it.

## Settings

Tray > **Settings...** opens the settings window (`--settings` from the command line). It has
four pages:

- **Motion**: the pan speed (slider, number or presets from 10 to 1000 px/s, with the exact
  cadence it gives on your display) and how much of each image to tour: every part, a fixed
  number of passes, or a time limit per image, met with fewer passes, by panning faster, or by
  moving on when the time is up. A panel shows how long one loop of all images takes.
- **Overview**: whether to zoom out every few passes, how often, how far (1.5x to 64x; a high
  value pulls back as far as each image allows), how long each zoom and the hold take, and how
  long one overview lasts. **Show the whole image every N overviews** makes every Nth overview
  (1 = all of them) pull back until the whole image is on screen instead.
- **Images**: every image with its size, passes, share shown, speed and tour time for your
  screen, recalculated as you change settings. Untick images to leave them out. Order (by name or
  shuffle), random start point, crossfade length, minimum time per image, black margins.
- **System**: when to pause (locked, fullscreen app, on battery), folders, NASA downloads and
  decoder threads, plus links to config.ini and the log.

**Apply** and **OK** take effect at once: the running wallpaper re-plans the current image and
keeps its place. Changing a folder or the download settings restarts the wallpaper.

Everything is stored in `%LOCALAPPDATA%\TelescopeBackground\config.ini`. Edited by hand, it
applies when the wallpaper restarts.

| key | default | |
|---|---|---|
| `images_dir` | | source images (TIFF/BigTIFF, PNG, JPEG, BMP, ...) |
| `cache_dir` | | tile caches |
| `speed` | 30 | pan speed in px/s (1-2000; older files: `fps`). The view moves whole pixels on every n-th display refresh; the cadence with the highest frame rate within 15% of the speed is used, e.g. 1 px every 5th refresh = 33 px/s at 165 Hz, 3 px every 2nd refresh = 247.5 px/s |
| `tour` | full | `full`: every part of each image; `passes`: exactly `rows` passes; `time`: at most `minutes_per_image` per image |
| `rows` | 8 | passes per image when `tour=passes` |
| `minutes_per_image` | 60 | time limit when `tour=time` |
| `time_fit` | passes | how `tour=time` fits a longer tour: `passes` (fewer passes, further apart, same speed), `speed` (every part, panned faster) or `cut` (the normal tour, then the next image) |
| `overlap` | 0.10 | share of the screen height that neighbouring passes have in common |
| `skip_empty` | 1 | keep the view inside the image data: black mosaic margins and holes are never shown |
| `shuffle` | 0 | random order (avoiding recent images) instead of by name |
| `random_start` | 0 | start each image at a random point of its tour; it wraps round to show the rest |
| `min_seconds_per_image` | 120 | images with a shorter tour stay on screen this long |
| `disabled_images` | | file names left out of the rotation, separated by `\|` |
| `fade_seconds` | 3 | crossfade between images |
| `overview` | 1 | every few passes, ease to a stop, zoom out to show the passes just toured, hold, then zoom back in to the same pixel and carry on (`0`: always pan at 1:1, exactly as before) |
| `overview_every_passes` | 4 | passes between overviews (1-64) |
| `overview_zoom` | 4 | how far to zoom out, 1.5 to 64 times; decimals are fine (`5.5` or `5,5`). Each overview zooms out as far as it can up to this, so a high value means "as far as each image allows": the image's size sets the limit (a 55320-pixel-wide image allows about 21.6x on a 2560x1440 screen; 64x needs an image 64 screens wide), and so does the 512 MB staging limit (16x on a single 4K screen falls back to about 13.6x; three 1440p screens side by side get at most about 6x), down to 1.5x. Larger zooms read much more of the image from disk before each overview: about 0.2 GB at 4x, 2.9 GB at 16x and 5 GB at 21.6x on a 2560x1440 screen, read in the background starting from 20 s to several minutes ahead; a stop too near to be read in time is skipped |
| `overview_whole_every` | 0 | every Nth overview shows the whole image instead (1-64; `1` = every overview, `0` = never): the image's largest rectangle that holds none of the ragged black margin, fitted to the screen with black bars along the other side (Orion on 2560x1440: 51840x47616 px at about 33x, 77% of the image). The stop is placed where the pan is inside that rectangle; on a pass that does not run through it, that overview is a normal one and the next one tries again. It reads more of the image before the overview (up to about 7 GB, starting about 2 minutes ahead) and may stage up to 1 GB (about 370 MB on 2560x1440) |
| `overview_zoom_seconds` | 6 | seconds each zoom, out and back in, takes (1-60) |
| `overview_hold_seconds` | 8 | seconds the zoomed-out view is held (0-600) |
| `pause_when_locked` | 1 | hold the pan while locked or the display is off |
| `pause_when_fullscreen` | 1 | stop drawing while a fullscreen game or presentation runs |
| `pause_on_battery` | 0 | hold the pan while running on battery |
| `ingest_threads` | 0 | decoder threads (0 = half the logical CPUs) |
| `download_nasa_images` | 1 | download NASA's Roman images when they are missing |
| `keep_downloaded_images` | 0 | keep the downloaded TIFFs after preparing them (0 saves ~18 GB) |

Showing every part of an image takes a long time at 1:1. At 33 px/s (165 Hz) on a 2560x1440
screen: Fornax A 3 h, Abell 3128 3 h 15 min, Carina 7 h 20 min, LMC 8 h 15 min, Galactic Center
15 h, Orion 17 h 30 min; about 54 hours for the whole loop. With the default settings, overviews
add about 24 s per 4 passes, roughly 1-2% of these times. For shorter tours raise the speed
or pick a time limit per image: at 165 px/s with `tour=time` and 60 minutes, the loop takes about
5 hours. Progress is saved, so the pan continues where it left off after a restart.

The pan never resamples or blurs: every frame of it is an exact copy of image pixels shifted by
one whole pixel. Only an overview shows a smaller view, built on demand on a background thread
from the 1:1 tiles (2x2 box averages in linear light, and for a zoom that is not a power of two
an area-weighted average for the last step; nothing extra is cached). It never shows margin,
and images under 1.5 screens wide or tall get none. Windows HDR, Night light or Auto Color Management change what the display shows
after composition, so turn those off if you compare screenshots with the source.

### Black margins

The mosaics have ragged black borders (the LMC is a tilted parallelogram, Orion has notched
edges) and a few black holes inside. While preparing an image, every 4x4-pixel cell is
classified: cells that are mostly exact black and connect to the image border are margin, as
are groups of black cells around a solid 48x48 px black square (holes). Black cells touching
the margin are its ragged edge. The image is then divided into 32x32 blocks, and a block is
usable only if no margin or edge lies in it or within 8 px of it. The planner keeps the whole
screen on usable blocks at every position. Where a pass cannot continue through usable area it
crossfades to the next usable stretch instead of panning over black. Real dark sky is not
affected: it has scattered stars and only a few percent of exactly black pixels.
`TelescopeBackground.exe --check-paths` plans every image and checks each position
independently; `--check-overviews` does the same for every overview's wide view.

## How it works

| file | |
|---|---|
| `src/desktop.cpp` | finds the wallpaper layer. On 24H2+, `Progman` owns `SHELLDLL_DefView` (icons) and a `WorkerW` (static wallpaper); our window becomes a child of `Progman` directly below the icons. On older builds, message `0x052C` splits the desktop and our window goes into the `WorkerW` behind the icons. Re-attaches after Explorer restarts. |
| `src/renderer.cpp` | D3D11 flip-model swap chain on that window, a GPU tile cache (512x512 tiles), exact tile copies. A pixel shader is used only during crossfades. |
| `src/planner.cpp` | serpentine path of horizontal passes inside the usable blocks, integer pixel positions, crossfade jumps between separate usable stretches. |
| `src/overview*.cpp` | overviews: where each stops and how far it can zoom out, the background thread that builds the wide view from the 1:1 tiles, the zoom shader, `--check-overviews`. |
| `src/cache.cpp` | `.tbc` tile cache: raw RGB tiles, the usable-area map (margin detection above), and the source file's size and timestamp (a changed source is decoded again). |
| `src/decode_tiff.cpp`, `inflate.cpp`, `lzw.cpp` | TIFF and BigTIFF; strips or tiles; uncompressed, LZW, Deflate or PackBits; horizontal predictor; 8/16-bit; decoded in parallel. |
| `src/decode_wic.cpp` | Windows Imaging Component fallback for other formats. |
| `src/main.cpp` | frame loop (timed from DWM's vblank clock with a high-resolution waitable timer; presents with vsync), tray, ingest scheduling, session lock, display power, fullscreen detection, command line. |
| `src/setup.cpp`, `src/install.cpp` | one-click setup dialog, per-user install, Settings > Apps entry, uninstall. |
| `src/download.cpp` | resumable WinHTTP downloads of the NASA images. |
| `src/verify.cpp` | `--verify-screen`. |
| `tests/decode_test.cpp` | decoder tests (`build.cmd decode_test`). |
| `tests/overview_test.cpp` | overview planning tests (`build.cmd overview_test`). |

## Credits

Images: NASA, STScI and the Roman Space Telescope team
([first images](https://science.nasa.gov/mission/roman-space-telescope/first-images/)). They
are downloaded from NASA by the program and are not part of this repository. Code: MIT license.
