#pragma once

/* updater_host.h -- the seam a host application must implement.
 *
 * The updater library deliberately knows nothing about the game that uses it:
 * no game headers are included, no game paths are hardcoded, and no release
 * endpoints are baked in. Everything host-specific arrives either as a data
 * struct filled in by the host (UpdaterHostInfo, passed to updater_init) or as
 * one of the three functions declared here.
 *
 * These are plain C-linkage-free functions rather than callbacks in a struct
 * field of a std::function kind: the library is built for "C with classes"
 * embedded trees that ban exceptions, RTTI, virtuals and std::function, so the
 * seam stays ordinary functions with C++ language linkage only.
 */

#include <stdint.h>

/* Identity, paths and default endpoints supplied by the host.
 *
 * Every pointer must point at storage that outlives the updater's lifetime
 * (string literals or static buffers are what hosts normally pass). The library
 * copies what it needs into its own config struct at init; it never keeps the
 * struct itself beyond that.
 *
 * The endpoint fields are only DEFAULTS: the host's updater.cfg can override
 * each one at runtime, which is what lets a shipped title retarget the updater
 * without a rebuild. */
struct UpdaterHostInfo {
    /* Writable per-title config on the host's filesystem. */
    const char *cfg_dir;             /* directory created if missing        */
    const char *cfg_path;            /* key=value file, e.g. updater.cfg    */

    /* Where the library writes the CA bundle it needs for TLS verification. */
    const char *ca_path;

    /* Scratch path for the downloaded CIA before it is installed. The host must
     * have room here for the artifact (hundreds of MB for a full game CIA). */
    const char *temp_cia_path;

    /* Primary source: an archive.org metadata document, and the artifact file
     * inside it. mtime/size/crc32 come from the metadata; no download needed
     * just to decide whether an update exists. */
    const char *archive_meta_url;
    const char *archive_dl_url;
    const char *archive_artifact_name;   /* "files" entry to treat as the game */

    /* Fallback source, consulted only when the primary yields nothing usable. */
    const char *github_url;

    /* Complete "User-Agent: ..." header line, passed to curl whole. */
    const char *user_agent_header;
};

/* ---- host-implemented hooks -------------------------------------------- */

/* Called as the FIRST statement of the worker thread, before any library work.
 * The host uses this to establish whatever numerical/thread state its contract
 * requires on a new thread -- for example Flush-to-Zero and Default-NaN on ARM
 * float targets. The library never touches FPSCR itself; it has no opinion
 * about the host's numerical mode and does not change it mid-run. */
void updater_host_thread_init(void);

/* Diagnostic output. May be a no-op in a release build. Never called on the
 * main thread's frame path, so a slow implementation cannot stall a frame. */
void updater_host_log(const char *msg);

/* Fill out[0..2] with the host's own version as (major, minor, revision).
 * The library compares this against the remote version and never interprets
 * the host's version macros directly. A host with no version scheme should
 * fill zeros, which makes every remote tag look newer. */
void updater_host_local_version(int out[3]);
