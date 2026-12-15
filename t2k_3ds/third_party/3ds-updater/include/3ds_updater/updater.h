#pragma once

/* updater.h -- public API of the 3DS self-update library.
 *
 * This is the surface a game talks to: bring the updater up, ask it to check for
 * a newer build, poll what it found, and (on the player's yes) install it in
 * place and relaunch. Everything network-, SD- and install-related runs on one
 * worker thread; the game only ever reads a published status from the main
 * thread, so a slow or dead network can never stall a frame.
 *
 * The library is meant to be compiled only when the build finds 3ds-curl and
 * 3ds-mbedtls. A host normally guards its call sites with its own feature macro
 * so a build without those portlibs excludes the library entirely.
 *
 * Design notes for reuse by another title:
 *   - Nothing about the host is baked in. Paths, release endpoints, artifact
 *     name and version come from UpdaterHostInfo (see updater_host.h) at init,
 *     and each endpoint can be overridden again at runtime by the host's
 *     updater.cfg. The host also implements the three hooks in that header.
 *   - The check is a failover chain, not a merge: the primary source wins when
 *     it answers, and the fallback is consulted only when the primary is
 *     unreachable or yields no usable artifact. The accepted source is reported
 *     in the result so the UI can say where the update came from. See
 *     select_update_candidate() in updater_3ds.cpp, the single place that
 *     policy lives.
 *   - A failed background check is silent by design: nothing here asks the UI to
 *     show anything unless an update was actually found. Only a failure after
 *     the player already said "yes" is worth surfacing.
 *   - No call here may block the caller on the network. init/shutdown/start_*
 *     return immediately; the work happens on the worker.
 */

#include <stdint.h>

#include "3ds_updater/updater_host.h"

/* Which remote source produced the accepted artifact. The download always
 * comes from this source — a version is never paired with another source's URL. */
enum class UpdaterSource : uint8_t {
    None = 0,
    ArchiveOrg,   /* archive.org metadata API (primary) */
    Github,       /* GitHub releases/latest API (fallback) */
};

/* Worker state machine. The main thread polls this to drive the UI; it only
 * ever moves forward within a phase and is safe to read at any time. */
enum class UpdaterStatus : uint8_t {
    Idle = 0,          /* nothing has run yet (or the updater is disabled) */
    Checking,          /* worker is querying the remote sources */
    UpToDate,          /* checked: no newer build */
    UpdateAvailable,   /* checked: a newer build exists; see updater_get_result */
    Downloading,       /* streaming the CIA to the install handle */
    Installing,        /* finalizing / committing the CIA over the running title */
    ReadyToRelaunch,   /* installed: relaunch to boot the new version */
    Failed,            /* terminal error; see UpdaterResult::error */
    Cancelled,         /* cancelled by the player */
};

/* Terminal failure reasons (UpdaterResult::error). Every one of these must
 * degrade silently to normal gameplay — none may stop the game booting. */
enum UpdaterError : int32_t {
    UPDATER_ERR_NONE = 0,
    UPDATER_ERR_NO_NETWORK,   /* WiFi not connected / socInit failed */
    UPDATER_ERR_DNS,          /* could not resolve the host */
    UPDATER_ERR_TLS,          /* TLS handshake / certificate failure */
    UPDATER_ERR_HTTP,         /* HTTP status != 200 */
    UPDATER_ERR_NO_MANIFEST,  /* reachable but no usable release info */
    UPDATER_ERR_NO_SPACE,     /* not enough free space for the CIA */
    UPDATER_ERR_SHORT_READ,   /* download ended early */
    UPDATER_ERR_INSTALL,      /* CIA install/commit failed */
    UPDATER_ERR_CANCELLED,    /* player cancelled */
};

/* Snapshot of the check result. Copied out by updater_get_result so the caller
 * owns the memory; the worker never keeps a pointer into it. */
struct UpdaterResult {
    UpdaterSource source;     /* which source produced the accepted artifact */
    UpdaterStatus status;     /* status snapshot at copy time */
    char     version[24];     /* remote version string, e.g. "1.18.3" ("" if none) */
    char     url[512];        /* download URL from the accepted source */
    uint64_t size;            /* remote CIA size in bytes (0 if unknown) */
    uint64_t mtime;           /* remote mtime (unix seconds); 0 if source has none */
    char     crc32[16];       /* archive.org crc32 hex ("" if source has none) */
    int32_t  local[3];        /* local version triple (major, minor, revision) */
    int32_t  remote[3];       /* remote version triple (0,0,0 when source has no tag) */
    int32_t  error;           /* last error code (0 = none); see UpdaterError */
    char     error_text[64];  /* short human-readable failure reason ("" if none) */
};

/* ---- lifecycle ---------------------------------------------------------- */

/* Load config and bring up the network subsystem. Pass the host's identity and
 * default endpoints (see updater_host.h); the call refuses and leaves the
 * updater inert if any required field is missing. Returns false on any failure —
 * the game ignores the result and plays. Safe to call more than once. Must be
 * paired with updater_shutdown(). */
bool updater_init(const UpdaterHostInfo *host);

/* Cancel any running work, join the worker and release the network subsystem.
 * Idempotent. Call in the teardown order before networking/music shutdown. */
void updater_shutdown(void);

/* ---- check -------------------------------------------------------------- */

/* Kick a single check pass on the worker (no-op if disabled or already
 * running). One pass per call; no retry storms. */
void updater_start_check(void);

/* Current worker status. Cheap, lock-free, safe from the main thread. */
UpdaterStatus updater_status(void);

/* Copy the current result into *out (zeroed if none yet). */
void updater_get_result(UpdaterResult *out);

/* ---- install ------------------------------------------------------------ */

/* Begin download + in-place install of the accepted artifact. Call only after
 * updater_status() == UpdateAvailable (i.e. the player said yes). */
void updater_start_install(void);

/* Cancel a running check or install and clean up any partial install. */
void updater_cancel(void);

/* Relaunch the running title so the freshly installed build boots. Only call
 * after updater_status() == ReadyToRelaunch. This sets APT's chainloader to
 * this title and RETURNS: the game must then quit normally, and closing
 * starts the version just put in place (3dsDL/FBI's proven exit).
 * UNVERIFIED ON HARDWARE: self-relaunch of a title that just overwrote itself
 * is the least-proven part of the updater (see updater_3ds.cpp). */
void updater_relaunch(void);

/* Download progress in bytes; total is 0 until the size is known. Either may
 * be NULL. */
void updater_get_progress(uint64_t *bytes_done, uint64_t *bytes_total);

/* ---- configuration ------------------------------------------------------ */

/* Whether the player has opted in to update checking (updater.cfg "checked").
 * Default 0 (opt-in). */
int  updater_check_enabled(void);

/* Set the opt-in flag and persist it to updater.cfg. */
void updater_set_enabled(int enabled);
