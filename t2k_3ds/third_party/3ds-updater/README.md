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
until `updater_shutdown()`, the library holds a 1 MiB `socInit` buffer
(memaligned from the main heap) and a 128 KiB worker stack. It used to be
4 MiB — that 4.4 MB was enough to run a game out of main heap mid-level on a
CIA in 64 MB mode (MDK 1.0.3) — and 1 MiB is the size 3dsDL ships with: the
48K/48K socket buffers (below) are what actually buys the throughput, and the
rest of the reservation only ever held queued TCP window. Call
`updater_shutdown()` as soon as the check settles (`UpToDate`, `Failed`,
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

`connections=1..4` (default **4**) sets how many parallel HTTP range
connections download the CIA at once, each writing its own byte range into the
temp file. `1` keeps the legacy single-stream
path; unknown sizes and artifacts under 1 MiB always use the single stream.
A server that ignores `Range` is detected before any body byte lands and the
download falls back to the single stream on that route. The default is 4 —
the 3dsDL shape — and the pool budget below is sized so 4 connections fit
with the whole heap beyond it left for the TLS sessions.

The writer pool is **one buffer per connection (connections buffers) taken
from a FIXED budget** (`DL_POOL_BUDGET`, 1536 KiB): the pool AND every
connection's curl receive buffer (capped at `DL_CURL_BUF_MAX`, 128 KiB) must
fit inside it, and the whole rest of the heap is left for the mbedTLS
sessions — roughly 150-250 KiB each. The size for a part count is the largest
of {256K, 128K, 64K, 32K, 16K} whose whole shape fits the budget and whose
malloc succeeds; the plan is a fixed function of the part count, deliberately
independent of the heap (`mallinfo()` undercounts never-sbrk'd heap and says
nothing about contiguity — an earlier reserve scheme built on it rejected the
very shapes that work on the appliance). At the current budget this picks
2 x 256 KiB at connections=2 and 4 x 256 KiB at connections=4 (exactly the
budget — the 3dsDL FileBufferSize/CurlBufferSize shape). Only when no
buffer size fits or allocates at a part count does the ladder shed a
connection, and only when nothing fits at all does the download fall back to
the single stream. The chosen shape is logged once per attempt
(`updater: multi buffers P x K KiB (parts=P) pool_bytes=<bytes>`) and carried
on the route/stats lines as `buf=K`.

Allocating the pool is not the same as affording TLS. The Old 3DS appliance
(bench c2/c4, 2026-12-29/30) showed both failure faces: a pool sized off the
heap left TLS nothing (`ssl_init failed` rc=35, CA read rc=77, send rc=27 —
the attempt died after paying connect twice), and at connections=4 even the
fixed 4 x 16 KiB plan allocated while the fourth TLS sessions OOMed at send
(rc=27 `Failed sending HTTP request`, zero bytes).

A connection that fails never costs the bytes that landed. One that drops asks
again for what its range still misses; one that gets no byte four times in a
row, runs out of memory or is refused by the server is closed, and the open
connections share its range. The others keep receiving meanwhile. Only when no
connection is left does the download fall back to the single stream on the same
route, then to the next route.

The finished file is read back before AM sees it: its length, each block's
CRC-32 as received, and the whole file against the CRC-32 archive.org publishes
(`updater: verify ok|FAILED bytes=.. crc32=.. published=..`). A mismatch is
refused. GitHub's API publishes no CRC-32, so a file from there gets the first
two checks only. The console is kept from sleeping while an install runs.

## 3DS host requirements (linker and services)

- **Link with `-Wl,--wrap=poll` whenever this library is compiled in.** The
  library defines `__wrap_poll` (3dsDL's `socket_wait.cpp` idea): libctru's
  `poll()` sleeps INSIDE the soc service, so a curl `multi_wait` parks the soc
  worker for the whole timeout; the wrap asks the service with `poll(0)` and
  sleeps on the calling thread instead — 1 ms steps for the first 5 ms of a
  wait, 5 ms to 50 ms, 20 ms after. The flag is also what resolves
  `__real_poll`: without it the link FAILS, it does not silently degrade.
  (Turok's `Makefile.3ds` passes it whenever the updater object is in the
  link.)
- **`sslcInit(0)` entropy.** The library calls `sslcInit(0)` in `updater_init()`
  and `sslcExit()` in `updater_shutdown()`; without the sslc service
  mbedTLS's RNG has no kernel entropy source and the handshake runs on weak
  seeding. libctru refcounts both calls (verified in `libctru.a`: the service
  is initialized only on the 0->1 transition), so a host that also uses sslc
  is unaffected either way.
- **Shared DNS + TLS session cache.** The multi download hangs every easy
  handle off one `CURLSH` sharing `CURL_LOCK_DATA_DNS` and
  `CURL_LOCK_DATA_SSL_SESSION` (with `LightLock`-backed curl lock callbacks),
  so N connections pay one DNS lookup and — after the first full handshake —
  session-resume the rest. This is internal to the library; the host needs no
  setup beyond the two points above.
- The 1 MiB `socInit` buffer and the 48K/48K `SO_RCVBUF`/`SO_SNDBUF` sockopt
  (the FBI PR #4 lesson) are set by the library itself in `updater_init()`.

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
- **AM refuses same-version installs** (and outdated ones). The archive.org
  path compares the item's own `metadata.version` with the build's version
  (`src/updater_policy.h`, `decide_archive`): an item version that is not
  newer is never offered, and a newer one is offered unless the hosted
  artifact is the one recorded as installed (or already refused by AM). The
  recorded artifact is written only from facts: a finished install, or AM
  answering "already exists", which is reported as up-to-date. Without a
  usable version the size/mtime identity test is the fallback. Bump the title
  version every release; the item version and the CIA's packed title version
  must move together. Upload the CIA first and set the version after it (a
  version set first only costs an already-installed check for a copy whose
  recorded artifact is stale).
- **Read the item version only from the top-level `metadata` object.** The
  response lists `files` first, and archive.org's derived files (the item
  torrent, always) carry `"source":"metadata"`; a substring search for
  `"metadata"` lands there and finds no version (the 2026-12-16 guard did).
  `tests/` runs the policy on a captured response: `make -C tests`.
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
