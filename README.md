# T2K: Psychedelic Tube Shooter

A stereoscopic-native reimagining of Tempest 2000 for the Nintendo 3DS, VR, and other stereoscopic displays.

Tempest 2000 has always been about depth: a web opening away from you, lanes rushing up the tube, everything lit like neon. T2K rebuilds that feeling for the 3DS's glasses-free 3D screen. It was designed for stereoscopy from the beginning, so the geometry, particles, and effects all assume two eyes. The desktop tree carries a Vulkan renderer and an OpenXR stereo path, so the same simulation projects through a headset instead of being retrofitted.

![T2K banner](banner/t2k_composed.png)

## Download and play

The published build is a single Nintendo 3DS CIA, hosted on archive.org.

| | |
|---|---|
| CIA (direct download) | <https://archive.org/download/t2k-3ds/t2k.cia> |
| Item page | <https://archive.org/details/t2k-3ds> |
| FBI QR code | <https://archive.org/download/t2k-3ds/t2k_cia_qr.png> |
| Size | 230,159,296 bytes (219.5 MiB) |
| SHA-256 | `d4efcf2fbc484d920871ead42c646a39c2ad4d994a34ddb1beb73caa800f090a` |

The size and hash above are for the **currently published build**, tagged [`v1.13`](https://github.com/colbyshores/t2k/releases/tag/v1.13) and packaged by `t2k_3ds/tools/build_production.sh`. The CIA is repackaged for each release; use the SHA-256 to identify the exact build. The archive.org item publishes the same hash in its description so you can verify downloads. The announcement post, with screenshots and the QR code as a gallery image, is [on r/3dshomebrew](https://www.reddit.com/r/3dshomebrew/comments/1wulzrd/t2k_psychedelic_tube_shooter/).

**Performance in stereoscopic 3D:** approximately 25–30 fps on Old 3DS and 50–60 fps on New 3DS.

To put the CIA on a console, see [Installing on hardware](#installing-on-hardware). To build it yourself instead, see [Building from scratch](#building-from-scratch) — the prebuilt download above is 3DS only.

## What's new in v1.14

- **Deep 3D now stands out of the screen.** With the Deep style (the default), your ship and the near edge of the web sit in front of the screen and the tube runs back behind it. In v1.13, Deep kept everything behind the screen and looked nearly flat. If you switched to Classic, choose Deep under Options > 3D Style to see it. Classic is unchanged.

## What's new in v1.13

- **800px Mode** (Options, off by default): with the 3D slider all the way down, the top screen shows one picture at double horizontal resolution. Raise the slider and stereoscopic 3D comes back. The original 2DS cannot do this, so the row is not shown there.
- **3D Style** and **3D Depth** (Options): Deep, the new default, pushes the scene back behind the screen; Classic is the earlier look. 3D Depth sets how strong the effect is. Consoles without a 3D screen do not show these rows.
- The soundtrack is now one loudness from track to track. The Space Giraffe tracks were much louder than the rest and crackled.
- Original 2DS: the picture no longer goes black while the game keeps running. Its two screens share one backlight, which the game was switching off.
- In-game updates download over several connections at once, and the whole file is checked before it is installed.

## What's new in v1.10

- Updater status messages (`CHECKING`, `UPDATE READY - Y`, `DOWNLOADING NN`, `INSTALLING`, `RESTART - A`, `UPDATE FAILED`) are sized and centred to sit under the boot menu, glow like the DEMO word, and never exceed the menu's width.
- The updater worker now fits the 64 MiB heap (1 MiB socket buffer instead of 4 MiB), so the check actually starts on every 3DS.

## What's new in v1.07

- **In-game self-updater (3DS):** the title screen checks archive.org for a newer CIA and can download and install it in place. The menu footer shows `CHECKING`, `UPDATE READY - Y`, `DOWNLOADING NN`, `INSTALLING`, `RESTART - A`, and `UPDATE FAILED`; see [Updating in-game (3DS)](#updating-in-game-3ds).
- The HOME-menu publisher is now **killprocess** (was TSEngine Devs); the anonymous contributor is credited in [Credits](#credits).

## What's new in v1.03

- GATES bonus-round up/down controls now use the same averaged acceleration, friction, and velocity cap as left/right, so movement response matches across both axes. Vertical gate impulse shoves are unchanged.

## The game

T2K draws on cyberdelic art: glowing geometry, vivid color, and motion that pulse with the music, on a visual direction built from symmetry, repetition, and sacred geometry — shapes that seem to unfold as you travel through them. The audio-reactive visuals tie the picture to what you hear — see [Sound that drives the picture](#sound-that-drives-the-picture) — and photosensitivity safeguards are in the options menu.

The bottom screen is not a static menu. It is a jukebox holding music from across the Tempest line and its tube-shooter kin: Tempest 2000, Tempest 3000, Tempest 4000, TxK, and Space Giraffe. Play an entire album, pick individual tracks, or let the music advance with the levels so the soundtrack moves with you through the game. Tap the dark bottom screen to wake the deck.

T2K was not built in 2D and converted afterwards. The web, plasma, wireframe glow, explosions, particles, and feedback effects were tuned for stereoscopic 3D from the start. Depth is per eye where it matters: the tube grid and every line-built entity are projected through each eye's own matrix, while flat layers — HUD, fog, bloom — deliberately sit on the screen plane.

## Sound that drives the picture

- Tracker (MOD) music uses a clean-room ProTracker replayer, streamed as mono 16-bit PCM at 44.1 kHz through ndsp on a worker thread pinned to a spare CPU core.
- A real-time audio analyzer drives the star tunnel, a subtle bass-triggered change in web color, and a level select that moves with the beat. The FFT reuses samples already computed by the DSP-ADPCM decoder. A photosensitivity option limits the strength and speed of visual pulses.
- The published CIA bundles multiple DSP-compressed albums in romfs. Builds without third-party audio are also supported; see [Audio sources and rights](#audio-sources-and-rights).

## Gameplay

- 100 unique levels
- **The full arcade roster:** Flipper, Tanker and its variants, Spiker, Fuseball, Pulsar, Mirror, Adroid, and Reflector.
- **Powerups and bonuses:** An eight-slot ladder covers laser, jump, tremor, droid, and superzapper, with a warp token and a few surprises. Warp bonus rounds are included.
- **Camera:** four viewpoints — NEAR, MID (default), FAR, and a FIXED overview — cycled with SELECT, adjustable field of view, and C-Stick zoom on New 3DS.

## Controls

| Action | Button |
|---|---|
| Move claw | D-Pad ← / → or Circle Pad |
| Shoot | A |
| Jump | B |
| Tremor (web pulse) | X |
| Superzapper | Y |
| Pause / menu | START |
| Cycle camera viewpoint | SELECT |
| FOV zoom | C-Stick (New 3DS) |
| Music / jukebox deck | Touch (bottom screen) |

SELECT steps the camera viewpoint outward (NEAR → MID → FAR → FIXED overview) and wraps. The bottom screen stays dark until you tap it to wake the jukebox.

Every button above except the touch deck is remappable in **Options → Controls**, including the viewpoint cycle, which used to be fixed to SELECT. Binding a button takes it from whatever action held it and leaves that row `<unbound>`, so no two actions ever share a key; **Reset to Defaults** puts the shipped layout back.

## Shared technology

The 3DS and desktop targets share one simulation core. The engine's boundaries reflect the 3DS's hardware constraints.

- **One renderer interface, two GPU backends.** The flat C API in `t2k_core/src/rendering/render.h` uses free functions and opaque `void*` handles. Shared game code never sees a `GLuint` or `C3D_Tex`. The target selects its backend at build time, without a virtual renderer in the hot path.
- **Data-oriented C++.** Aggregate structs and free functions avoid virtual dispatch, RTTI, and exceptions in hot paths. The same simulation compiles for desktop Vulkan and the 3DS without conditional compilation removing gameplay.
- **Shared audio core.** A clean-room ProTracker MOD replayer, a DSP-ADPCM decoder, the FFT analyser, and the SFX bank live in `t2k_core/src/audio/`; each target only supplies the output sink.
- **Controlled allocation and error handling.** The code builds with `-fno-exceptions -fno-rtti`. JSON config and high scores use nlohmann's exception-free API. Per-frame, per-entity, and per-particle loops avoid STL heap growth; fixed arrays are sized from `constants.h`. Packed asset reads use an unaligned-access shim on ARM11.

## 3DS

The 3DS is the performance target and the reference for what the game contains. The hardware's limits are the reason the engine is shaped the way it is.

### PICA200 graphics engineering

The 3DS GPU has no programmable pixel shader, only six fixed-function combiner stages. T2K uses all six.

- **Six combiner stages at once.** The deepest surface pass chains two textures, tint, distance fog, and additive glow through the GPU's TEV stages.
- **Fog in the combiner.** Distance fade rides on vertex alpha, so there's no extra post pass.
- **Glow without a line primitive.** The PICA200 can't draw lines, so the tube's edge glow is built from billboard quads traced along every edge, per eye, with depth falloff.
- **Low-cost supersampling.** The frame renders oversized, then the display transfer downsamples it for a clean 2× supersample. On-device A/B profiling found little change in GPU time when the supersample was reduced.
- **Procedural textures.** A texture DSL executes on the CPU to RGBA8, then Morton/Z-order tile-swizzles into PICA ABGR8 textures. Level textures are generated on the fly, and a background worker on the second core prepares them ahead of time so levels load quickly.

### GPU vertex animation

- The undulating web **"tremor" wave** is a **static base mesh uploaded once per level** plus a **grid-only picasso vertex shader** that applies the wave displacement (`pos += normal · sin(phase) · tremor · √depth`) and distance fog on the **GPU vertex unit**.
- PICA has no `sin` instruction, so the shader uses a **polynomial approximation** over `[-π, π]` after range reduction (max error 0.0011, exact at 0/±π/2/±π — sub-pixel).
- The wave is bound **only** for the grid draw and restored afterward, so entities/HUD never wave.

### On-device performance work

- On-device profiling (`svcGetSystemTick`, one line / 60 frames to an FTP-pullable SD log) split into **CPU build vs. GPU wait**, with the build hoisted **before `C3D_FrameBegin(SYNCDRAW)`** so it overlaps the previous frame's GPU work (software pipelining).
- In A/B tests of many-pass stereo frames, draw submission and state changes dominated GPU time; halving the supersample barely moved it. Supersampling was inexpensive in those tested scenes.
- **Different bottlenecks by model:** The tested New 3DS scenes were GPU-bound; Old 3DS scenes were CPU-bound. Moving the web wave to the GPU mattered most on Old 3DS.
- Plasma trails composited at low res (32×32) to collapse two full-screen additive passes into one.

### Camera & options

- **Reference camera law.** The eye target is half the player's displacement from the tube axis plus a per-viewpoint offset, and it *approaches* that target at a constant step with a deadzone rather than a lerp. The camera deliberately cannot keep up during sustained movement; that lag is the effect. Switching viewpoints glides on the same spring instead of snapping.
- **Four viewpoints** (`t2k_core/src/game/camera.h`): NEAR (the reference-exact standoff), MID (default), FAR, and FIXED, which drops the follow for a static overview. Vertical bias interpolates with distance, so the eye rises as it pulls back rather than jumping.
- **Planar lift.** Flat and straight webs get a per-level lift derived from the web's own scatter matrix, so a line web reads as a receding sheet instead of edge-on. It is computed once per level — a property of the web, not a camera that chases geometry.
- **Field of view** defaults to 53° (the reference frustum is 53.13°). The New 3DS C-stick zooms it live within 40–75°; `fov_deg` in the SD config sets it on any model.
- **Options menu:** music, bonus-round music, the photosensitivity safeguard, and full control rebinding. Everything else — web opacity and brightness, glow strength, shot intensity, color cycle, soundtrack, FOV — lives in the on-SD JSON config under `sdmc:/3ds/t2k/`, which also holds persisted high scores.

## Desktop and VR code

The desktop build runs the same simulation as the 3DS and serves as a host-side correctness reference. The 3DS is the reference for game content; desktop rendering can use different effects. The aesthetic contract is documented in the local-only `docs/DOCTRINE.md`.

- **SDL2 + Vulkan 1.3 renderer** (`t2k_pc/src/rendering/renderer_vk.cpp` + `vk_*.cpp`, GLSL in `shaders/`): SDF vector lines and a bloom pyramid give the glow a softness the PICA200 can only fake with quads.
- **Live procedural textures in fragment shaders.** The same texture-DSL semantics that run on the CPU for the 3DS seethe per-pixel on desktop instead.
- **Multiview stereo for OpenXR.** The engine was built stereoscopic-native for the 3DS, so the VR path projects the same per-eye geometry through a headset instead of retrofitting a 2D game.
- **Host-side checks.** Harnesses use real engine data and matrix semantics to help localize bugs that otherwise appear only on hardware.

## Repository layout

| Path | What |
|---|---|
| `t2k_core/src/game/` | Core simulation (engine, enemies, weapons, collision, player, camera) — platform-agnostic, compiled into both targets |
| `t2k_core/src/rendering/` | The `render.h` / `font.h` seam headers + the shared geometry builders both backends consume |
| `t2k_core/src/audio/` | Shared audio core: ProTracker replayer, DSP-ADPCM decoder, FFT analyser, SFX bank |
| `t2k_core/src/data/` | Save/load (exception-free JSON), level + enemy data; `t2k_core/data/levels.json` is the level list |
| `t2k_core/src/ui/` | Seam-only menus / level select / touch panel (no SDL, no libctru) |
| `t2k_core/tools/` | Level generator + verifier, harnesses, bin2h |
| `t2k_3ds/` | The 3DS target: `Makefile`, `src/platform_3ds/` entry point, `src/rendering/renderer_c3d.cpp` (Citro3D), ndsp audio sinks, `shaders/*.v.pica` |
| `t2k_pc/` | The desktop target: `CMakeLists.txt`, `src/main.cpp` (SDL2), the Vulkan 1.3 renderer (`renderer_vk.cpp` + `vk_*.cpp`, GLSL in `shaders/`), SDL audio sinks |
| `soundtracks/` | The soundtrack pipeline: fetch → decode → DSP-ADPCM encode → album map, pinned by `track_map.json` |
| `docs/` | Local design notes and validation write-ups, including `DOCTRINE.md` (not in the public clone) |
| `tools/` | Build tooling and the vendored DSP-ADPCM encoder (`tools/vendor/`); the gate scripts under `tools/runner/` are tracked, the scheduler's own working material is not |

## Building from scratch

After installing the prerequisites below, run this from a clone:

```
./build.sh
```

The script runs these stages and reports the output path, size, and SHA-256 of `t2k_3ds/t2k.cia`:

| # | Stage | What happens |
|---|---|---|
| 1 | **bootstrap** | checks `git` / `make` / `python3` / `ffmpeg` — **not** devkitARM, which the `cia` and `production` stages check; installs the pinned Python build deps (`requirements-build.txt`) into the ambient interpreter if it already has them, otherwise into a project-local `.venv`; compiles the vendored DSP-ADPCM encoder into `tools/bin/dspadpcm` |
| 2 | **fetch** | downloads the source FLACs from KHInsider into `soundtracks/<album>/` — resumable, existing files are skipped |
| 3 | **audio** | `ffmpeg` → 32 kHz mono PCM → `dspadpcm` → `soundtracks/dsp/*.dsp`; copies the MOD album through unchanged; writes `dsp/albums.json`; hash-checks every output against `soundtracks/track_map.json`; stages the pool to `data/music/` |
| 4 | **cia** | `make -C t2k_3ds cia` → `t2k_3ds/t2k.cia` |
| 5 | **report** | artifact path, size, SHA-256 |

If the music fetch fails, the build can still finish without the DSP album pool. The embedded MOD tracks and album manifest remain available.

**The CIA banner is a network stage.** `make cia` defaults to `BANNER_MODE=model`, which fetches the pinned pycgfx checkout and creates a small venv to pip-install `gltflib` / `pillow` / `numpy` before converting the banner model (`t2k_3ds/tools/build_banner.sh`). So the `cia` stage reaches the network even when the music fetch is already done. For an offline build, set `BANNER_MODE=png` — `BANNER_MODE=png ./build.sh cia`, or `make -C t2k_3ds BANNER_MODE=png cia` — which packages the flat `t2k_3ds/cia/banner.png` kept in the tree for exactly that case.

### Targets

| Command | Does |
|---|---|
| `./build.sh` | bootstrap → fetch → audio → CIA |
| `./build.sh bootstrap` | deps + Python env + the vendored encoder, nothing else |
| `./build.sh fetch` | download the source FLACs only |
| `./build.sh audio` | encode the DSP pool + MOD copy + `albums.json` + stage `data/music/` |
| `./build.sh cia` | package the CIA from the current tree (dirty tree OK) |
| `./build.sh production` | the strict, traceable CIA — refuses a tree with **tracked** modifications (staged or unstaged); untracked files block only inside the declared build-input roots, so scratch elsewhere does not block. Always cleans, verifies banner / exheader / SMDH from the built bytes |
| `./build.sh pc` | the desktop oracle (SDL2 + Vulkan 1.3) |
| `./build.sh verify` | hash the built pool against `soundtracks/track_map.json` |
| `./build.sh check` | the repo gate suite (VFP hot-path contract, ARM11 math audit, R11 screen, level/demo audits) |
| `./build.sh clean` | generated pool + staging + build trees (keeps downloaded FLACs and `.venv`) |

### Flags

| Flag | Effect |
|---|---|
| `--no-audio` | build a smaller CIA without third-party audio (`T2K_MUSIC_POOL=none`) |
| `--skip-fetch` | never hit the network; fail if the source FLACs are absent |
| `--venv` | force a project-local `.venv` even if the system interpreter already has the deps (keeps conda/system site-packages out of the build) |
| `--force` | re-encode every track even when it already matches the pinned hash — proves the map still holds under a changed encoder/ffmpeg |

`./build.sh --help` prints this too.

### Prerequisites

- **System:** `git`, `make`, `python3` (3.10+), `ffmpeg`, `curl`. `curl` is a hard prerequisite of `tools/bootstrap.sh`, which refuses preflight without it (and `t2k_3ds/tools/3ds_push.sh` uses it to push a build to the console over FTP). On Debian/Ubuntu also install `python3-venv` — both `build.sh` and `build_banner.sh` create venvs with `python3 -m venv`, which fails without that package.
- **3DS build:** devkitPro — `devkitARM`, `libctru`, `citro3d`, `picasso`. Read from `$DEVKITPRO` / `$DEVKITARM`, defaulting to `/opt/devkitpro`.
- **Python:** `beautifulsoup4`, `curl_cffi`, `pyflakes` — installed automatically by the bootstrap stage from `requirements-build.txt`.
- **Desktop build — and the gate suite:** CMake ≥ 3.16, the SDL2 dev package, and `glslang` on PATH (or `$VULKAN_SDK/bin`). These are **not** optional if you only want a CIA: gate #1 of `tools/check.sh` is `make pc`, so `./build.sh check` and `tools/bootstrap.sh` both need the desktop toolchain. A Vulkan 1.3 driver is only needed to *run* the desktop build, not to build it. `SDL2_mixer` is genuinely optional — CMake drops to `WITH_AUDIO=OFF` when it is absent and the desktop build still configures and runs, just without sound.

## Audio sources and rights

The published CIA includes music from commercial games. Those recordings are separate from the MIT-licensed engine code; the code license does not cover them. The source FLACs and encoded `.dsp` pool are not committed to this repository, but the build script can fetch and encode them. `./build.sh --no-audio` creates a build without third-party audio. Check the rights to any recordings before redistributing a build that contains them.

`soundtracks/track_map.json` pins each pool file's name, album, order, and SHA-256. The DSP-ADPCM encoder is vendored at `tools/vendor/gc-dspadpcm-encode` (MIT). The audio stage verifies encoded outputs against the map.

The five source albums are fetched from KHInsider into `soundtracks/`:

| Album | Folder | KHInsider source |
|---|---|---|
| Tempest 2000 | `tempest2000_soundtrack/` | `tempest-2000-the-soundtrack-1995` (12) |
| Tempest 3000 | `tempest3000_soundtrack/` | `tempest-3000-nuon-gamerip-2000` (19) |
| Tempest 4000 | `tempest4000_soundtrack/` | `tempest-4000-gamerip` (144 → deduped) |
| TxK | `TxK/` | `txk-ps-vita-gamerip-2014` (21) |
| Space Giraffe | `Space_Giraffe/` | `space-giraffe-windows-gamerip-2009` (4) |

The Tempest 2000 MOD album is not fetched — `soundtracks/mod/*.mod` is tracked, streams natively, and is copied into the pool rather than re-encoded. The deployable names come from the `mods[]` entries in `soundtracks/track_map.json`, which rename by title, not by index: `mod/t2k-1.mod` → `00_thermalresolution.mod`, `mod/t2k-5.mod` → `01_mindseye.mod`, and so on.

If KHInsider challenges the automated fetch, solve the challenge in a browser and pass the matching clearance cookie and user agent to the fetch stage:

```
KHINSIDER_COOKIE='cf_clearance=…' KHINSIDER_UA='<the UA that solved it>' ./build.sh fetch
```

`cf_clearance` is bound to the User-Agent that solved the challenge, so the two must match.

### One command, bare clone to verified CIA

`tools/bootstrap.sh` is the one command. From a bare clone it pulls in the music files, converts them to DSP-ADPCM, builds, and verifies the CIA **by component** — fetch 2.17 GiB of FLAC from KHInsider, encode the pinned pool, run the gates, run `make production`, hash the components. Budget **hours** on a slow link: the fetch alone is 2.17 GiB, then the encode, then a full clean rebuild.

```
tools/bootstrap.sh
```

Every stage is idempotent and resumable, because a run this long will outlast a network. An interruption — Cloudflare, a dropped link, a ctrl-C — is answered by **re-running the same command**, not by cleanup. `--dry-run` prints the stage plan and the toolchain fingerprint and runs nothing; `--skip-music` builds without third-party audio; `--strict` forwards `--strict` to `tools/check.sh` so an INCOMPLETE gate fails the run instead of warning (opt-in — see [Gates](#gates)); `--make-baseline` regenerates the component baseline on the reference machine; every stage's start, end, and exit code is logged to `docs/validation/bootstrap-<stamp>.log`.

| Stage | What runs | Gate |
|---|---|---|
| preflight | tools, devkitARM, python deps, disk floor, toolchain fingerprint | hard |
| tools | vendored DSP encoder; pinned makerom / bannertool (self-healing cache) | hard |
| fetch | `soundtracks/download.py`, then `verify_sources.py` | hard — sources must hash to the pins |
| audio | `soundtracks/build.py --stage`, then `--verify-only` | hard, except exit 2 (below) |
| gates | `tools/check.sh` | hard; an INCOMPLETE gate is a WARN, never a pass (see [Gates](#gates)) |
| cia | `make production` | hard |
| verify | component manifest, compared against the committed baseline | hard on mismatch |

Prerequisites:

| Requirement | Detail |
|---|---|
| devkitARM | with libctru, citro3d, picasso — read from `$DEVKITPRO` / `$DEVKITARM` |
| Python | `beautifulsoup4` and `curl_cffi` importable from the **bare `python3` on PATH** — `tools/bootstrap.sh` calls `python3` directly and does *not* activate the `.venv` that `./build.sh` creates. On a PEP 668 distro (Debian 12 / Ubuntu 24.04 and its derivatives, including the reference Pop!_OS 24.04) a bare `pip install` is refused with `externally-managed-environment`, so either create and activate a venv first — `python3 -m venv .venv && . .venv/bin/activate && pip install -r requirements-build.txt` — or install with `pip install --break-system-packages`. Needs the `python3-venv` package on Debian/Ubuntu. |
| System | `git`, `make`, `cmake`, `ffmpeg` / `ffprobe`, `curl`, a C compiler, and `python3-venv` on Debian/Ubuntu |
| Disk | ≥ 8 GB free — 2.17 GiB FLAC + ~214 MiB encoded pool (staged twice) + build tree + ~229 MB CIA |

The fetch is **HTML scraping behind Cloudflare**, not an API. It is resumable and expected to be re-run on failure; if the site challenges hard, solve the challenge in a browser and pass `KHINSIDER_COOKIE` / `KHINSIDER_UA` as above. Do not expect one unattended run to be enough on a hostile day.

**What "the same artifact" means here, stated honestly.** The `.cia` itself is **not** byte-reproducible, and we are not patching makerom to make it so: makerom seeds `rand()` from `time(0)` for its ticket and content IDs and fills the romfs from an unsorted `readdir()`, so two correct builds of identical inputs get different `.cia` bytes. Equality is defined **by component** — `t2k.elf`, `t2k.3dsx`, `banner.cgfx`, `banner.bnr`, `t2k.smdh`, and a canonical (readdir-order-independent) romfs hash — and those match **bit-for-bit** across machines when the toolchain matches *and the artifact is built at the rev the baseline was stamped at*. Verify with:

```
python3 t2k_3ds/tools/cia_component_hashes.py --compare t2k_3ds/tools/cia_component_baseline.json
```

The committed baseline is stamped at `207c22f6`, and the `t2k.elf` row is compared **by its embedded rev stamp**, not blindly by bytes: at the stamped rev a byte difference is a hard `MISMATCH`, and at any later commit the row prints `REV-DRIFT 207c22f6 -> <your rev>; bytes not compared` and the run still exits 0. So on any commit after the stamped one the expected output is `REV-DRIFT` on the `t2k.elf` row and `MATCH` on the rest (`t2k.3dsx`, `banner.cgfx`, `banner.bnr`, `t2k.smdh`, the canonical romfs hash), with `0 mismatch(es)`. `REV-DRIFT` is expected across commits and is **not** a mismatch; `MISMATCH` (same rev, different bytes) and `REV-UNEXTRACTED` are, and `--strict-rev` upgrades `REV-DRIFT` to a failure for release verification at a known commit. The `t2k.cia sha256` the run also prints is informational and never compared. Do not chase a `.cia` hash mismatch — chase a component `MISMATCH`.

The packaging tools are pinned by commit, and a stale cache re-fetches and rebuilds itself rather than failing:

| Tool | Repo | Pinned rev |
|---|---|---|
| makerom | 3DSGuy/Project_CTR | `d52c2b0e788c2d085763d7c5dcc4b2edd9ffb7d8` (0.19.0) |
| bannertool | carstene1ns/3ds-bannertool | `734d33be79fd3f8c29c6296158f06ac7c5ca9dcb` (v1.2.3) |
| pycgfx | skyfloogle/pycgfx | `1f78850086f3a77c41e07162e842f97a5bf3c18a` |

The committed baseline was produced on — and cross-machine component equality is claimed for — this measured toolchain:

| Component | Version |
|---|---|
| OS / glibc | Pop!_OS 24.04 x86_64 / 2.39 |
| devkitARM | r67.1-1 — arm-none-eabi gcc 15.2.0, binutils 2.45.1, newlib 4.6.0.20260123-4 |
| libctru / citro3d | 2.7.0 / 1.7.1-2 |
| Python | 3.13.2 — bs4 4.13.4, curl_cffi 0.15.0 |
| ffmpeg / libswresample | 6.1.1-3ubuntu5 / 4.12.100 |
| host gcc / GNU Make / cmake | 13.3.0 / 4.3 / 3.28.3 |
| banner venv | gltflib 1.0.13, pillow 12.3.0, numpy 2.5.3 |

A different ffmpeg/libswresample is the usual reason `.dsp` hashes differ; that is a warning, not a failure (duration is the contract). A different devkitARM or makerom changes the components themselves.

**For an automated agent.** The non-interactive sequence is one command:

```
tools/bootstrap.sh 2>&1 | tee bootstrap.log; echo "exit=$?"
```

`bootstrap.sh` exit codes: `0` = verified (warnings possible — read the log), `1` = a named stage hard-failed, **do not ship**, `2` = bad usage. Inside the run, `soundtracks/build.py` exit `2` is a **warning by design** — every file was built but some hashes differ from the pin, which is what a different ffmpeg build legitimately produces — and bootstrap prints the affected files and continues; `tools/check.sh` exit `2` from the level verifier means the same thing there — everything checkable passed but some rows could not be re-derived — and bootstrap downgrades the gates stage to WARN rather than PASS. Every other non-zero exit is fatal. `verify_sources.py` exit 1 means pinned sources are missing or corrupt: re-run the fetch, do not proceed. Stated plainly: the per-stage pieces are each verified on the reference machine, but the full bare-clone end-to-end run on a second machine is the **outstanding validation** — treat a first run elsewhere as evidence, not as a guarantee.

## Gates

`./build.sh check` runs the repo's verification suite (both target builds, the VFP hot-path contract, the ARM11 math audit, the R11 integer-div screen, level + warp-window + demo audits, the `@vfp-exempt` pin floor, pyflakes).

> The gate suite **is tracked**. `tools/runner/` ships nine files in every clone — `gates_vfp.py`, `audit_arm11_math.py`, `audit_r11_idiv.py`, `audit_c_with_classes.py` and `tools/runner/contracts/` (the hot-path contract, the corpus and the blessed baselines) — so `./build.sh check` and `tools/bootstrap.sh` run the gates from a bare clone. What is gitignored under `tools/runner/` is only the swarm scheduler's own working material (`state.json`, `runner.lock`, `logs/`, `__pycache__/`); the `.gitignore` ignores `/tools/runner/*` and then un-ignores exactly those nine paths. `docs/` **is** gitignored and untracked (0 tracked files), so the validation logs and design notes are working material of the primary checkout, but nothing that builds or gates the game is.
>
> Two gates have inputs that are *not* in any clone, and both are reported the same way. The level verifier re-derives the Tempest/Tubes provenance rows from the Typhoon extraction's `webs/all_webs.json`, a **sibling repo**; without it `t2k_core/tools/verify.sh` exits `2` — every checkable row passed, those rows could not be re-derived. And `gen_albums.py --check` resolves the album manifest and the bonus-round reservation against the music pool in `data/music/`, which is gitignored because the recordings are copyrighted; with no pool every album resolves to zero playable files. Neither is a failure on a bare clone: `tools/check.sh` reports each as **INCOMPLETE** — a loud warning naming what went unverified, recorded in the summary, exit 0, and never printed as a pass. For a complete run, supply both inputs:
>
> ```
> export T2K_TYPHOON_WEBS=/path/to/typhoon/webs/all_webs.json
> python3 soundtracks/build.py --stage
> ```
>
> For release gating, where INCOMPLETE must not be survivable:
>
> ```
> tools/check.sh --strict
> ```

## Installing on hardware

A CIA has to be **installed**, not merely copied: getting the file onto the card is one step, and FBI installing it into the title database is a second. The soundtrack lives in the CIA's romfs and is read in place, so nothing needs to be copied to `sdmc:` besides the CIA itself. First boot seeds `sdmc:/3ds/t2k/t2k_config.json` from the template bundled in the CIA; that file is yours to edit (controls, audio source, render toggles).

Three ways to get the published CIA onto a console, all using the file and hash from [Download and play](#download-and-play):

1. **Scan the QR with FBI.** FBI's QR/URL download path installs directly from `https://archive.org/download/t2k-3ds/t2k.cia`. The code is at `https://archive.org/download/t2k-3ds/t2k_cia_qr.png` and is also a gallery image in the [announcement post](https://www.reddit.com/r/3dshomebrew/comments/1wulzrd/t2k_psychedelic_tube_shooter/).
2. **FBI → Add URL.** Enter the direct URL by hand: `https://archive.org/download/t2k-3ds/t2k.cia`.
3. **Download on a PC, copy the CIA across.** Pull `t2k.cia` on a computer, check it against the SHA-256 above, and put the file on the SD card — then open it in FBI and choose install. **This is the fast route:** downloading on a computer and transferring the file over FTP is much faster than pulling 218.7 MiB over the 3DS's own Wi-Fi.

Any other CIA installer works the same way as route 3. Whichever route you took, the HOME-menu entry should read **T2K** / *Psychedelic Tube Shooter* / **killprocess**.

Anything you build yourself should go through `./build.sh production`, not a bare `cia`: it refuses a tree with tracked modifications (untracked scratch outside the build-input roots does not block it), always builds from clean, and re-reads the shipped bytes to verify the HOME-menu identity, the 16-bit stereo banner audio and the DSP-RAM exheader mapping — the three traps that build green and fail silently on a console.

## Updating in-game (3DS)

The 3DS build checks archive.org for a newer CIA while you sit on the title screen, and installs it over the running title if you want it to. One line at the bottom of the menu says where it is:

| Line | What it means |
|---|---|
| `CHECKING` | the background check is running |
| `UPDATE READY - Y` | a newer build is published |
| `DOWNLOADING NN` | the CIA is downloading to the card (B cancels) |
| `INSTALLING` | the title is being overwritten in place |
| `RESTART - A` | the new build is in place |
| `UPDATE FAILED` | the check or the install failed; the game is unaffected |

- **Y** takes the offer, **B** cancels a download, **A** restarts into the installed build. These are menu-only — Y is the zapper in a game.
- No level starts while an update is downloading, installing or waiting for its restart, and the updater gives its memory back before a level loads.
- Nothing happens until you accept: the check is silent, and so is a failed check.
- The update source is `https://archive.org/download/t2k-3ds/t2k.cia` (archive.org item `t2k-3ds`); the GitHub release API is the fallback for when archive.org cannot answer.
- To turn the check off, set `checked=0` in `sdmc:/3ds/t2k/updater.cfg` on the card. The file is created on first boot and is yours to edit.
- A build made without the `3ds-curl` and `3ds-mbedtls` devkitPro portlibs has no updater at all — the menu line and the controls are simply absent.

## Desktop (correctness oracle)

```
./build.sh pc      # -> t2k_pc/build/t2k
```

## Make targets

`build.sh` is the front door; the underlying `make` targets still work: `make pc`, `make 3ds`, `make cia`, `make production`, `make check`, `make clean`. `make -C t2k_3ds clean` is mandatory when flipping any `-D` build flag.

## Ports & platform gating

- **API gate** `__3DS__` / `PLATFORM_3DS` — SDL2+GL vs libctru+Citro3D.
- **CPU gate** `ARM` / `PLATFORM_ARM` — unaligned-access shims, ARMv6K vs ARMv7 ops.
- Kept independent, and gameplay logic is never `#ifdef`'d out to make a platform build pass.

## Contributing

PRs are welcome when they follow the [`AGENTS.md`](AGENTS.md) contract. That file is the enforceable ARM11/VFP math contract (hot-path rules, FPSCR requirements, exemption grammar), and it exists so the code stays oriented around the capabilities of the ARM11 at all times. A change that violates the contract isn't merged, however good it looks on desktop.

## Credits

- **killprocess** — design, code, and the 3DS/desktop ports.
- **TSEngine Devs** — additional development by a contributor who wishes to remain anonymous. The HOME-menu publisher is `killprocess`; this is where that contributor is credited.

## License

The **TSEngine** codebase (all C++ sources, build files, shaders, and tooling) is released under the **MIT License** — see [`LICENSE`](LICENSE).

Game assets are separate. Bundled audio and sound effects reproduced or derived from commercial games remain under their respective copyrights and are not covered by the MIT grant. Some assets are tracked in this repository; others are acquired by the build pipeline. Use `--no-audio` for a build without third-party audio, or supply assets you have rights to redistribute. See [`NOTICE.txt`](NOTICE.txt) for the full breakdown of asset categories and the vendored third-party library licenses.
