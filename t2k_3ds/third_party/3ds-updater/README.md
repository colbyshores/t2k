# 3ds-updater

A self-update library for Nintendo 3DS homebrew titles. A game links it in, and
on boot (opt-in) it checks whether a newer build of that game is published, asks
the player, then downloads the new CIA and installs it **over the running title**
before relaunching into the new version.

It is deliberately host-agnostic: it contains no game paths, no release URLs and
no version macros of its own. Everything host-specific is supplied at init.

## What it does

- Checks a **primary** source, then a **fallback**, for a newer version.
- Streams the downloaded CIA straight into the install handle in bounded chunks,
  so a several-hundred-megabyte title never has to be buffered in RAM.
- Installs in place over the running title with FBI's recipe
  (`AM_StartCiaInstall` after preparing the SD title database,
  512 KiB chunks, `AM_FinishCiaInstall`), after an
  `AM_GetCiaRequiredSpace` free-space check, and cancels rather than
  leaving a pending title behind if anything fails.
- Relaunches by setting APT's chainloader to the title itself: the
  game then quits normally and the freshly installed build starts.
- Runs **all** network, SD and install work on one worker thread. The main
  thread only reads a published status, so a slow or dead network cannot stall a
  frame.

## Requirements

- devkitARM / libctru
- [`3ds-curl`](https://github.com/devkitPro/pacman-packages) and
  `3ds-mbedtls`:
  `pacman -S 3ds-curl 3ds-mbedtls`

The library is meant to be compiled only when those portlibs are present. A host
normally guards its own call sites with a feature macro and excludes
`src/updater_3ds.cpp` from the build when the portlibs are missing, so a tree
without them is byte-identical to one that never had the updater.

## Integrating

Include `include/3ds_updater/updater.h` (add `include/` to your include path) and
compile `src/updater_3ds.cpp`.

You then supply the host seam declared in `include/3ds_updater/updater_host.h`:

```c
struct UpdaterHostInfo {
    const char *cfg_dir, *cfg_path;        /* your writable config location   */
    const char *ca_path;                   /* where to write the CA bundle    */
    const char *temp_cia_path;             /* scratch space for the download  */
    const char *archive_meta_url;          /* primary: archive.org metadata   */
    const char *archive_dl_url;
    const char *archive_artifact_name;     /* the "files" entry that is the CIA */
    const char *github_url;                /* fallback: releases/latest API    */
    const char *user_agent_header;         /* full "User-Agent: ..." line      */
};

void updater_host_thread_init(void);            /* first thing on the worker   */
void updater_host_log(const char *msg);         /* diagnostics                 */
void updater_host_local_version(int out[3]);    /* your (major, minor, rev)    */
```

`updater_host_thread_init()` exists because embedded targets often require
per-thread numerical setup (for example Flush-to-Zero / Default-NaN on ARM). The
library never touches FPSCR itself and has no opinion about your numerical mode.

Call `updater_init(&your_host_info)` early, `updater_start_check()` once, then
poll `updater_status()` from your UI. On `UpdaterStatus::UpdateAvailable` ask the
player; on yes call `updater_start_install()`, show `updater_get_progress()`, and
when you reach `ReadyToRelaunch` call `updater_relaunch()`. Call
`updater_shutdown()` during your normal teardown, before you shut networking down.

**Release it early: it is not free while it sits there.** From `updater_init()`
until `updater_shutdown()`, the library holds a `socInit` buffer (1 MiB in the
T2K vendored copy; upstream uses 4 MiB — together with the 128 KiB worker stack
the 4 MiB left no room for `threadCreate()` on a 64 MiB CIA, so T2K patches it)
and a 128 KiB worker stack. Call `updater_shutdown()` as soon as the check
settles (`UpToDate`, `Failed`,
`Cancelled`) and before any heavy load, not only at exit. While an accepted
update is downloading, installing, or waiting at `ReadyToRelaunch`, keep the
game's "start" inputs locked, and handle the relaunch press before any early
"nothing happened this frame" exit in your menu loop.

`updater_cancel()` aborts an in-flight transfer within about a second (a curl
progress callback). DNS lookups cannot be cancelled: devkitPro's curl has no
threaded resolver, so a cancel during `getaddrinfo` lands when it returns.

Every endpoint in `UpdaterHostInfo` is only a default — each can be overridden at
runtime by the `key=value` config file at `cfg_path`, so a shipped title can be
retargeted without a rebuild. Unknown keys are ignored, so a newer config never
breaks an older build. Checking is **opt-in**: `checked=0` by default.

## Behaviour worth knowing

**Failover, not merge.** The primary source wins when it answers, and the
fallback is consulted only when the primary is unreachable or yields no usable
artifact. The accepted source and its download URL always travel together — a
version is never paired with a different source's URL. This policy lives in one
function, `select_update_candidate()` in `src/updater_3ds.cpp`; if you want
newest-across-sources instead of primary-wins, that is the one place to change.

**A failed check is silent.** If the player is offline, or both sources are down,
nothing is shown and the game just boots. Only a failure *after* the player
already agreed to an update is surfaced, because that is a failure they are
waiting on. This is a nice-to-have feature, not a necessity, and it should never
nag.

**TLS verification is never disabled.** `CURLOPT_SSL_VERIFYPEER` and
`CURLOPT_SSL_VERIFYHOST` stay on and a CA bundle is written to `ca_path` at every
init (so an updated bundle reaches the SD card with the update that carries it).
`include/3ds_updater/updater_ca.h` embeds 19 major public roots, RSA and ECC; it
is GENERATED by `tools/make_ca_header.sh` from `tools/ca_roots.txt` (the system
trust store) -- do not hand-edit it. `tools/check_ca_bundle.sh` proves on the host
that every endpoint verifies against it, including the hosts downloads redirect
to (archive.org's item servers; GitHub's release-asset hosts, which chain to
ISRG Root X1, while api.github.com chains to Sectigo E46). Run both after
retargeting the endpoints or when a host changes certificate authority. Until
2026-12-02 the bundle held two roots and the GitHub fallback could not connect.
A console whose clock is badly wrong fails the check with
`BADCERT_EXPIRED`/`BADCERT_FUTURE`; that is the clock, not the build.

## Status: hardware-verified in MDK (2026-11-30)

Confirmed on a physical 3DS in MDK, the canary deployment: TLS to
archive.org, the metadata comparison, the full download with live
progress, and installing over the running title. Still worth care:

- The worker stack size (128 KiB is a conservative guess; a stack overflow
  in the network path would be silent corruption).
- `statvfs` free-space reporting on `sdmc:` (only ever a best-effort gate).

## Lessons from the canary (2026-11-30, each cost a hardware cycle)

- **`amInit()` or every AM call fails `0xD8E007F7`** (invalid handle)
  at install time, after a perfect download.
- **archive.org's metadata is a LIST** of `{"name": ...}` objects, not
  a filename-keyed dict. Match the entry whose name equals the
  artifact name.
- **AM refuses same-version installs** (and outdated ones). Bump the
  title version every release; the comparison source and the CIA's
  packed title version must move together.
- **No total download timeout.** Failure is a stall: 0 bytes of
  progress for 30 consecutive seconds (`LOW_SPEED_LIMIT=1`,
  `LOW_SPEED_TIME=30`).
- **Speed lives in the socket buffers** (FBI PR #4): 48K/48K
  SO_RCVBUF/SO_SNDBUF via a sockopt callback, plus big staging.
  The soc defaults cap the TCP window at ~100 KB/s territory.
- **Redirects are the server's choice.** Follow up to 10 hops of any
  3xx, fail over between the direct item-server URL and the
  /download/ endpoint automatically, and log curl's own error text
  on refusal -- never guess from a generic failure.

## License

MIT — see [LICENSE](LICENSE). You may use this in a closed-source title; you are
not required to release your source. Including the copyright and license notice
in substantial copies is the only obligation, and attribution is appreciated but
not enforced beyond that.
