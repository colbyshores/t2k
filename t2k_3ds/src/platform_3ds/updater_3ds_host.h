#pragma once
// ============================================================================
// updater_3ds_host.h -- T2K's seam to the 3DS self-updater
// (t2k_3ds/third_party/3ds-updater, include/3ds_updater).
//
// The library is host-agnostic: it knows no game paths, no release URLs and no
// version macros. Everything T2K-specific arrives here -- the SD paths, the
// archive.org item, the GitHub fallback, the user agent, the version triple
// (from t2k_3ds/cia/VERSION) and the three worker hooks.
//
// The updater is compiled only when the build finds 3ds-curl and 3ds-mbedtls
// (the Makefile defines THREEDS_UPDATER). Without them every function here is
// inert: no network, no socket, no worker, no status line -- and the game
// plays exactly as before.
//
// ALL the network, SD and install work happens on the library's own worker
// thread. The game only reads a published status, so a dead network cannot
// stall a frame (the library's header says so, and it is the reason this seam
// is a status reader and not a controller).
// ============================================================================

#include <stdint.h>

namespace ts {
namespace updater3ds {

// Mirrors the library's UpdaterStatus values (its header has the meaning).
enum class State : int32_t {
    Unavailable = -1,   // not compiled in, or init refused
    Idle = 0,
    Checking,
    UpToDate,
    UpdateAvailable,
    Downloading,
    Installing,
    ReadyToRelaunch,
    Failed,
    Cancelled
};

// Bring the updater up and start ONE background check. The game ignores the
// result and plays either way: a refused init leaves the updater inert.
void initAndCheck();

// Give the updater's memory back to the game (worker joined, soc/AM/curl
// closed). The updater is a MAIN-MENU feature and holds ~4.4 MB of the main
// heap while it is up -- the 4 MiB socket buffer and the 128 KiB worker
// stack -- which the 64 MiB mode (the CIA, and every Old 3DS) cannot spare
// during a level. Called as soon as a check settles with nothing to offer,
// and unconditionally before any level load. Idempotent; once released it is
// not brought back this session (one check per boot).
void release(const char* why);

// Join the worker before networking/music teardown. Idempotent.
void shutdownNow();

// True from the moment an update is taken until the game restarts into it:
// downloading, installing, and ready to relaunch. The menu starts no game in
// any of them -- a level load releases the updater, which would cancel the
// download or stop an install mid-write.
bool busy();

State state();

// Y takes an offered update; B cancels a running download.
void startInstall();
void cancel();

// Set APT's chainloader to this title. The caller must then quit NORMALLY
// (the chainloader starts the build just put in place).
void relaunchNow();

// Download progress in bytes (total 0 until the size is known).
void progress(uint64_t* done, uint64_t* total);

// One line for the menu footer: the updater's state in the player's words.
// Empty when the updater has nothing to say (and on a build without it).
const char* statusText();

// The failure detail ("" when not failed) and its error code (0 = none).
const char* errorText();
int32_t errorCode();

} // namespace updater3ds
} // namespace ts
