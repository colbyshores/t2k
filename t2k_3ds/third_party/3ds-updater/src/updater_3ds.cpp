/* updater_3ds.cpp -- in-game updater implementation for the 3DS.
 *
 * Compiled ONLY when the build finds 3ds-curl + 3ds-mbedtls (THREEDS_UPDATER,
 * see Makefile.3ds). When those portlibs are absent this file is excluded and
 * every call site in the game is compiled out, so the game is byte-identical to
 * a tree with no updater.
 *
 * What it does (all on one worker thread, never on the frame loop — AGENTS.md
 * P5): on a check it queries archive.org first and GitHub only as a fallback,
 * decides whether a newer build exists, and publishes the result. On the
 * player's yes it downloads the CIA to the SD card, then installs it IN PLACE
 * over the running title (AM_StartCiaInstallOverwrite) and asks to relaunch.
 *
 * The worker copies the MusicStream idiom exactly (music_3ds.cpp): a class
 * owning a Thread + LightLock + volatile exit flag, threadCreate with a
 * documented stack, updater_host_thread_init() as the FIRST line of thread_entry
 * (AGENTS.md R1 — FPSCR is per-thread), a 25 ms svcSleepThread poll loop under
 * the lock, and threadJoin+threadFree in shutdown.
 *
 * NOTHING here is verified on hardware: the curl/mbedtls TLS handshake on stock
 * firmware, overwriting the running title in place, and self-relaunch are all
 * owner-gated device checks (AGENTS.md P6). Every failure path degrades to a
 * silent (or at most a one-line, non-blocking) message and the game always
 * boots. See the report for the explicit unverified list.
 */

#ifdef THREEDS_UPDATER

#include <3ds.h>
#include <curl/curl.h>
#include <sys/socket.h>
#include <poll.h>               /* pollfd/nfds_t for the __wrap_poll below */

#include <stdio.h>
#include <stdlib.h>
#include <malloc.h>          /* memalign for the soc buffer (mallinfo is NOT used: the pool budget is fixed) */
#include <string.h>
#include <stdint.h>
#include <sys/statvfs.h>
#include <sys/stat.h>
#include <strings.h>

#include "3ds_updater/updater.h"
#include "3ds_updater/updater_ca.h"
#include "3ds_updater/updater_host.h"
#include "updater_policy.h"
#include "updater_download_policy.h"

namespace {

using updater_policy::parse_version;
using updater_policy::compare_version;
using updater_policy::json_string;
using updater_policy::json_object_containing;
using updater_policy::json_named_object;
using updater_policy::archive_metadata_version;
using updater_policy::ArchiveFacts;
using updater_policy::ArchiveVerdict;
using updater_policy::decide_archive;
using updater_policy::archive_direct_url;
using updater_dl_policy::crc32_begin;
using updater_dl_policy::crc32_update;
using updater_dl_policy::crc32_finish;
using updater_dl_policy::crc32_of;
using updater_dl_policy::parse_hex32;

/* ---- configuration / endpoints ---------------------------------------- */

/* Everything host-specific arrives through updater_init()'s UpdaterHostInfo.
 * These are the library's working copies, filled once at init before any use;
 * the library holds no paths, endpoints or artifact names of its own. */
UpdaterHostInfo g_host = {};


/* Worker sizing. The TLS handshake (mbedtls X.509 + record layer) is the stack
 * hog; 128 KiB is a conservative guess that MUST be confirmed on device — a
 * worker stack overflow is silent corruption in the network path.
 * The network context buffer is 1 MiB, NOT the usual 4 MiB libctru arena: the
 * 3dsDL downloader runs its whole TLS/HTTP stack on a 1 MiB soc buffer on the
 * same hardware, and on a CIA in 64 MB mode every MiB here comes straight out
 * of the main heap the game needs (vault: 40-incidents/2026-12-01-updater-held-
 * 4mb-main-heap-cia-oom). Dropping 4 MiB -> 1 MiB hands ~3 MiB back — which is
 * what pays for the bigger buffer pool and the four TLS sessions below. */
constexpr u32  WORKER_STACK_SIZE = 128 * 1024;
constexpr u32  SOC_BUFFER_SIZE   = 1 * 1024 * 1024;
constexpr int  WORKER_POLL_MS    = 25;

/* Bounded buffers: the manifest is small (metadata JSON); the CIA is streamed
 * in bounded chunks and NEVER buffered whole (the CIA is ~284 MB). */
constexpr size_t MANIFEST_CAP   = 2u * 1024u * 1024u;   /* 2 MiB manifest ceiling */
constexpr size_t INSTALL_CHUNK  = 512u * 1024u;         /* 512 KiB stream chunk (3dsDL/FBI) */
constexpr int    DEFAULT_TIMEOUT_SEC = 20;              /* per-source bound */

/* svcGetProcessInfo type that yields the running process's program/title ID. */
constexpr u32 PROCESSINFO_PROGRAM_ID = 0x10000;

constexpr Result AM_ALREADY_EXISTS = (Result)0xC8E083FC;

/* ---- updater config (key=value, tolerant, forwards-compatible) --------- */

struct UpdaterCfg {
    int   checked;                 /* opt-in master switch (default 0) */
    int   timeout_sec;             /* per-source network bound */
    int   connections;             /* parallel range downloads, clamped 1..4 (default 4) */
    char  archive_meta[256];
    char  archive_dl[512];
    char  github[256];
    char  ca_path[256];
    u64   installed_size;          /* artifact this install was built from */
    u64   installed_mtime;
};

void cfg_set_defaults(UpdaterCfg *c)
{
    c->checked = 0;
    c->timeout_sec = DEFAULT_TIMEOUT_SEC;
    c->connections = 4;            /* the 3dsDL shape: 4 range connections by default. The pool
                                    * budget (DL_POOL_BUDGET) is sized for 4 x 256 KiB + curl buffers;
                                    * a heap that cannot give four TLS sessions sheds parts on the
                                    * same route (see download_multi), it never dies */
    snprintf(c->archive_meta, sizeof(c->archive_meta), "%s", g_host.archive_meta_url);
    snprintf(c->archive_dl,   sizeof(c->archive_dl),   "%s", g_host.archive_dl_url);
    snprintf(c->github,       sizeof(c->github),       "%s", g_host.github_url);
    snprintf(c->ca_path,      sizeof(c->ca_path),      "%s", g_host.ca_path);
    c->installed_size = 0;
    c->installed_mtime = 0;
}

/* Trim trailing CR/LF/space/tab in place. */
void trim_end(char *s)
{
    size_t n = strlen(s);
    while (n > 0 && (s[n-1] == '\r' || s[n-1] == '\n' || s[n-1] == ' ' || s[n-1] == '\t'))
        s[--n] = '\0';
}

/* One tolerant key=value line, modeled on controls_3ds.cpp::parse_line.
 * Unknown keys and malformed lines are ignored so a future cfg never breaks
 * an older build. */
void cfg_parse_line(UpdaterCfg *c, char *line)
{
    trim_end(line);
    if (line[0] == '#' || line[0] == '\0') return;

    char *eq = strchr(line, '=');
    if (!eq) return;
    *eq = '\0';
    char *key = line;
    char *val = eq + 1;
    while (*val == ' ' || *val == '\t') val++;

    if      (strcmp(key, "checked") == 0)          c->checked = atoi(val) ? 1 : 0;
    else if (strcmp(key, "timeout_sec") == 0)      { int t = atoi(val); if (t > 0) c->timeout_sec = t; }
    else if (strcmp(key, "connections") == 0)      { int n = atoi(val); if (n < 1) n = 1; if (n > 4) n = 4; c->connections = n; }
    else if (strcmp(key, "archive_url") == 0)      snprintf(c->archive_meta, sizeof(c->archive_meta), "%s", val);
    else if (strcmp(key, "archive_download_url") == 0) snprintf(c->archive_dl, sizeof(c->archive_dl), "%s", val);
    else if (strcmp(key, "github_url") == 0)       snprintf(c->github, sizeof(c->github), "%s", val);
    else if (strcmp(key, "ca_path") == 0)          snprintf(c->ca_path, sizeof(c->ca_path), "%s", val);
    else if (strcmp(key, "installed_size") == 0)   c->installed_size = strtoull(val, nullptr, 10);
    else if (strcmp(key, "installed_mtime") == 0)  c->installed_mtime = strtoull(val, nullptr, 10);
    /* unknown keys ignored on purpose */
}

void cfg_load(UpdaterCfg *c)
{
    cfg_set_defaults(c);
    FILE *f = fopen(g_host.cfg_path, "r");
    if (!f) return;                 /* no cfg -> defaults (opt-in off) */
    char line[600];
    while (fgets(line, sizeof(line), f))
        cfg_parse_line(c, line);
    fclose(f);
}

void cfg_save(const UpdaterCfg *c)
{
    mkdir(g_host.cfg_dir, 0777);           /* harmless if it exists */
    FILE *f = fopen(g_host.cfg_path, "w");
    if (!f) return;
    fprintf(f, "# updater settings — edit by hand or use the in-game menu.\n");
    fprintf(f, "# checked=1 opts in to update checking on boot (default 0).\n");
    fprintf(f, "checked=%d\n", c->checked);
    fprintf(f, "timeout_sec=%d\n", c->timeout_sec);
    fprintf(f, "# connections=1..4 parallel HTTP range downloads of the CIA (default 4; 1 = single stream).\n");
    fprintf(f, "# The writer pool is one buffer per connection inside a fixed budget; its size\n");
    fprintf(f, "# adapts 256K->16K, it sheds a connection when a shape cannot be allocated or a\n");
    fprintf(f, "# TLS session does not fit, and falls back to the single stream only at the floor.\n");
    fprintf(f, "connections=%d\n", c->connections);
    fprintf(f, "# remote endpoints (override to reuse this updater for another title).\n");
    fprintf(f, "archive_url=%s\n", c->archive_meta);
    fprintf(f, "archive_download_url=%s\n", c->archive_dl);
    fprintf(f, "github_url=%s\n", c->github);
    fprintf(f, "ca_path=%s\n", c->ca_path);
    fprintf(f, "# identity of the artifact this install was built from (set on install).\n");
    fprintf(f, "installed_size=%llu\n", (unsigned long long)c->installed_size);
    fprintf(f, "installed_mtime=%llu\n", (unsigned long long)c->installed_mtime);
    fclose(f);
}

/* ---- version, JSON and offer policy: updater_policy.h ---------------- */

void local_version(int out[3])
{
    /* The host owns its version scheme; the library never reads its macros. */
    updater_host_local_version(out);
}

/* ---- curl write sinks -------------------------------------------------- */

struct ManifestBuf {
    char  *data;
    size_t len;
    size_t cap;
    bool   overflow;
};

size_t manifest_write(char *ptr, size_t size, size_t nmemb, void *userp)
{
    ManifestBuf *m = (ManifestBuf *)userp;
    size_t add = size * nmemb;
    if (m->len + add > m->cap) { m->overflow = true; return 0; }   /* abort */
    char *grown = (char *)realloc(m->data, m->len + add + 1);
    if (!grown) { m->overflow = true; return 0; }
    m->data = grown;
    memcpy(m->data + m->len, ptr, add);
    m->len += add;
    m->data[m->len] = '\0';
    return add;
}

/* Redirects are the server's choice, not ours: archive.org moves
 * downloads between mirrors with 301/302s whenever it likes. So the
 * mechanism ACCOUNTS for them instead of avoiding them: follow up to
 * 10 hops, pin redirect protocols to HTTPS explicitly, and capture
 * curl's own error text on failure so the log says what the stack
 * actually refused. */
void apply_redirect_policy(CURL *curl, char *errbuf)
{
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 10L);
    curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS_STR, "https");
    if (errbuf) curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, errbuf);
}

/* Socket buffers for every transfer (Steveice10/FBI PR #4, measured on
 * hardware there): the soc service's defaults cap the TCP receive
 * window over high-latency links. 48K/48K was their measured fastest
 * of the sizes the stack accepts (64K+ reliably breaks the TLS
 * handshake mid-flight). Errors are ignored; the stack clamps. */
int updater_sockopt(void * /*userdata*/, curl_socket_t fd, curlsocktype /*purpose*/)
{
    int rcvbuf = 48 * 1024;
    int sndbuf = 48 * 1024;
    setsockopt(fd, SOL_SOCKET, SO_RCVBUF, (const void *)&rcvbuf, sizeof(rcvbuf));
    setsockopt(fd, SOL_SOCKET, SO_SNDBUF, (const void *)&sndbuf, sizeof(sndbuf));
    return CURL_SOCKOPT_OK;
}

/* Cancel for every transfer, including the parts no write callback sees
 * (connect, the TLS handshake, a stalled body): curl calls this at least
 * about once a second while a transfer runs, and a non-zero return aborts it
 * with CURLE_ABORTED_BY_CALLBACK. Without it a cancelled CHECK ran on to its
 * CURLOPT_TIMEOUT (timeout_sec per source, archive.org then GitHub), so a host
 * that shuts the updater down to take its memory back (shutdown() sets the
 * flag, then joins) could block for that long. NOT covered: the name lookup.
 * devkitPro's curl is built --disable-threaded-resolver and this library sets
 * NOSIGNAL, so getaddrinfo blocks with no callback; a cancel lands after it.
 * select_update_candidate() checks the flag between sources so a cancel does
 * not pay a second lookup. */
int cancel_xferinfo_cb(void *userp, curl_off_t, curl_off_t, curl_off_t, curl_off_t)
{
    const volatile bool *flag = (const volatile bool *)userp;
    return (flag && *flag) ? 1 : 0;
}

/* ---- shared DNS + TLS session cache ---------------------------------------
 * Every easy handle this library creates (the metadata fetches, one per multi
 * part, the single-stream download) points at ONE process-wide CURLSH sharing
 * the DNS cache and the TLS session-resumption tickets. Route failover, a shed
 * retry and the next check in the same session then skip the name lookup and
 * most of a second handshake instead of re-resolving and re-verifying from zero
 * (3dsDL's net::sharedCache — its study measured the repeated CA parse +
 * handshake as a fixed cost per connection). Only the worker thread ever uses a
 * handle, so nothing is truly concurrent here; the lock callbacks exist because
 * curl REQUIRES them once anything is shared, and they stay correct if a future
 * host drives the library from more than one thread. No CONNECT share: two
 * parts on one connection is not what ranges are for. */
CURLSH *g_share = nullptr;
constexpr int SHARE_LOCK_SLOTS = 8;      /* curl_lock_data runs NONE(0)..CONNECT(6) */
LightLock g_share_locks[SHARE_LOCK_SLOTS];
bool g_share_locks_ready = false;

void share_lock_cb(CURL *, curl_lock_data data, curl_lock_access, void *)
{
    const int i = (int)data;
    if (i >= 0 && i < SHARE_LOCK_SLOTS) LightLock_Lock(&g_share_locks[i]);
}

void share_unlock_cb(CURL *, curl_lock_data data, void *)
{
    const int i = (int)data;
    if (i >= 0 && i < SHARE_LOCK_SLOTS) LightLock_Unlock(&g_share_locks[i]);
}

/* Idempotent: repeated init()/shutdown() cycles rebuild it. A failure leaves
 * g_share null and every handle simply keeps its own cache — the old behaviour. */
void share_acquire()
{
    if (g_share) return;
    if (!g_share_locks_ready) {
        for (int i = 0; i < SHARE_LOCK_SLOTS; i++) LightLock_Init(&g_share_locks[i]);
        g_share_locks_ready = true;
    }
    g_share = curl_share_init();
    if (!g_share) {
        updater_host_log("updater: share init failed, no DNS/session cache\n");
        return;
    }
    curl_share_setopt(g_share, CURLSHOPT_LOCKFUNC, share_lock_cb);
    curl_share_setopt(g_share, CURLSHOPT_UNLOCKFUNC, share_unlock_cb);
    if (curl_share_setopt(g_share, CURLSHOPT_SHARE, (long)CURL_LOCK_DATA_DNS) != CURLSHE_OK ||
        curl_share_setopt(g_share, CURLSHOPT_SHARE, (long)CURL_LOCK_DATA_SSL_SESSION) != CURLSHE_OK) {
        updater_host_log("updater: share setup failed, no DNS/session cache\n");
        curl_share_cleanup(g_share);
        g_share = nullptr;
    }
}

/* Must run while curl is globally initialized and after the worker is joined
 * (the worker was the only handle user). */
void share_release()
{
    if (!g_share) return;
    curl_share_cleanup(g_share);
    g_share = nullptr;
}

/* ---- measurement (run-data/TODO.md 11.1) ----------------------------------
 * Integer milliseconds only: R4 bans double in the 3DS build, and curl's
 * *_TIME_T getinfos are integer microseconds, so every conversion here is an
 * integer divide by a constant. This runs once per download route and once per
 * install -- cold worker path, never inside a frame. osGetTime() is libctru's
 * clock in ms (tools/updater_test/mock: a monotonic host clock). */
u64 now_ms() { return osGetTime(); }
u64 ms_since(u64 then) { const u64 n = now_ms(); return n > then ? n - then : 0; }

/* Integer KB/s; 0 when the window is too small to divide by. */
u64 kbps_of(u64 bytes, u64 ms) { return ms > 0 ? (bytes / 1024) * 1000 / ms : 0; }

/* One route's timings, ms. curl phase times stay -1 when the phase never
 * happened (no TLS on a plain route, a failure before connect). */
struct RouteTiming {
    u64 wall_ms = 0;      /* curl_easy_perform + the final sink flush */
    u64 open_ms = 0;      /* fopen of the temp file (SD); multi: open+SetSize */
    u64 close_ms = 0;     /* fclose: flushes stdio's own buffer to the SD; multi: FSFILE_Flush+Close */
    u64 write_ms = 0;     /* fwrite time inside the sink: the SD write share */
    int parts = 0;        /* multi: the number of range connections (0 = single stream) */
    int buf_kb = 0;       /* multi: the pool buffer size actually allocated, KiB (0 = single stream) */
    int w_calls = 0;      /* multi: FSFILE_Write calls */
    int retries = 0;      /* multi: requests that failed and were asked again for their missing bytes */
    long long dns_ms = -1, conn_ms = -1, tls_ms = -1, ttfb_ms = -1, total_ms = -1;
    char ip[48] = "";     /* CURLINFO_PRIMARY_IP (an IPv6 literal fits) */
};

/* Pull the integer curl timings after a perform. The *_TIME_T values are
 * microseconds since the request started, -1 when the phase was skipped. */
void collect_route_timing(CURL *curl, RouteTiming &t)
{
    curl_off_t v = -1;
    if (curl_easy_getinfo(curl, CURLINFO_NAMELOOKUP_TIME_T, &v) == CURLE_OK && v >= 0)    t.dns_ms   = (long long)(v / 1000);
    if (curl_easy_getinfo(curl, CURLINFO_CONNECT_TIME_T, &v) == CURLE_OK && v >= 0)       t.conn_ms  = (long long)(v / 1000);
    if (curl_easy_getinfo(curl, CURLINFO_APPCONNECT_TIME_T, &v) == CURLE_OK && v >= 0)    t.tls_ms   = (long long)(v / 1000);
    if (curl_easy_getinfo(curl, CURLINFO_STARTTRANSFER_TIME_T, &v) == CURLE_OK && v >= 0) t.ttfb_ms  = (long long)(v / 1000);
    if (curl_easy_getinfo(curl, CURLINFO_TOTAL_TIME_T, &v) == CURLE_OK && v >= 0)         t.total_ms = (long long)(v / 1000);
    char *ip = nullptr;
    if (curl_easy_getinfo(curl, CURLINFO_PRIMARY_IP, &ip) == CURLE_OK && ip && ip[0])
        snprintf(t.ip, sizeof(t.ip), "%s", ip);
}

/* Streams straight to the SD temp file. Aborts (returns != requested) if the
 * player cancels, the worker is exiting, or a write fails. */
struct FileSink {
    FILE  *file;
    u64    written;
    volatile bool *abort_flag;
    volatile u64 *progress;   /* mirrors written for get_progress readers */
    LightLock *plock = nullptr;  /* the updater's lock: a u64 store can tear on ARM11 */
    u64    write_ms = 0;      /* time spent in fwrite: the SD write share of the route */
    /* Staging: curl hands over <=16K chunks; flushing 64K at a time
     * quarters the fwrite calls into the SD layer (FBI PR #4's shape). */
    char   stage[64 * 1024];
    size_t staged = 0;
    u64    landed = 0;      /* bytes actually written to the card: what progress publishes */
    bool flush()
    {
        if (staged == 0) return true;
        const u64 t0 = now_ms();
        size_t n = fwrite(stage, 1, staged, file);
        write_ms += ms_since(t0);
        if (n != staged) return false;
        landed += staged;
        staged = 0;
        if (progress) {   /* publish at flush granularity (64K), under the updater lock, monotonic:
                          * a same-route fallback restarts this stream at 0 and must not walk the
                          * player's percent backwards. Publish LANDED, not `written`: `written` runs
                          * ahead of the stage by the current callback's bytes, so when the total is
                          * an exact multiple of the stage the final flush() early-returns and a
                          * `written`-based publish would leave progress one callback short of the
                          * whole file. */
            if (plock) { LightLock_Lock(plock); if (landed > *progress) *progress = landed; LightLock_Unlock(plock); }
            else if (landed > *progress) *progress = landed;
        }
        return true;
    }
};

size_t file_write_cb(char *ptr, size_t size, size_t nmemb, void *userp)
{
    FileSink *s = (FileSink *)userp;
    size_t want = size * nmemb;
    if (s->abort_flag && *s->abort_flag) return 0;
    const char *in = ptr;
    size_t left = want;
    while (left > 0) {
        size_t room = sizeof(s->stage) - s->staged;
        size_t take = left < room ? left : room;
        memcpy(s->stage + s->staged, in, take);
        s->staged += take;
        in += take;
        left -= take;
        if (s->staged == sizeof(s->stage) && !s->flush()) return 0;
    }
    s->written += want;
    return want;   /* progress is published in flush(), under the updater lock */
}

/* ---- multi-connection range download (TODO 11.2/11.3) -----------------
 *
 * WHY: one connection is bounded by receive-window / RTT (48 KB over ~100 ms is
 * about 480 KB/s), and the single-stream path writes the SD while it is NOT
 * receiving. archive.org answers HTTP range requests, and the owner's PC
 * measurement (run-data/TODO.md 11) got ~3x the single-stream rate from four
 * parallel parts of the same file.
 *
 * SHAPE (3dsDL's: everything on the existing worker thread):
 *  - N contiguous byte ranges, one curl easy handle per range, driven by ONE
 *    curl_multi. Every range starts on DL_SPLIT_ALIGN, so SD writes are aligned.
 *  - The temp file is pre-sized to the exact artifact size (FSFILE_SetSize); a
 *    part's full buffer is written at its absolute offset from the receive
 *    callback. The installed title is untouched until the whole file is down
 *    (11.6's atomicity).
 *  - A connection that fails loses nothing that landed: it asks again for the bytes
 *    its range still misses while the others keep receiving. One that cannot be
 *    opened (no heap for its TLS session, refused by the server) is closed, and
 *    its range is shared out among the connections that work.
 *  - Each block's CRC-32 is kept, and the install refuses a block that does not
 *    read back as it was received.
 *
 * MEMORY (Old 3DS, the game keeps ~10 MiB of main heap; measured 2026-12-29,
 * reshaped 2026-12-30 to the 3dsDL downloader's numbers):
 *   soc buffer 1 MiB (3dsDL runs its whole downloader on 1 MiB; the older 4 MiB
 *   libctru default was eating the heap the TLS sessions need - see the worker
 *   sizing comment above) + worker 128 KiB
 *   + buffer pool (parts) x buf_size PLUS one curl receive buffer per connection
 *     min(DL_CURL_BUF_MAX, buf_size), all from a FIXED conservative budget
 *     DL_POOL_BUDGET = 1536 KiB; buf_size is adaptive over
 *     {256K,128K,64K,32K,16K} but ONLY within that budget. At the default
 *     connections=4 that is exactly 3dsDL's shape: 4 x 256 KiB pool buffers +
 *     4 x 128 KiB curl buffers = 1536 KiB.
 *   + one mbedTLS session per connection (roughly 150-250 KiB each, honest
 *     estimate not measured), which now live in the ~3 MiB the smaller soc
 *     buffer gave back. Default connections=4; 4 is the tested ceiling (cfg
 *   clamps). The measured history that shaped this, all from the Old 3DS
 *   appliance bench: (a) 2026-12-29, with the 4 MiB soc buffer: a fixed 256 KiB
 *   pool could not be allocated at all (bench c2), so EVERY connections=2
 *   download silently degraded to a single stream; (b) a malloc-only adaptive
 *   pool DID allocate (3 x 128 KiB at parts=2 on c2, 5 x 64 KiB at parts=4 on
 *   c4) and then every TLS session OOMed - rc=35 "mbedTLS: ssl_init failed",
 *   rc=27 "Failed sending HTTP request", rc=77 CA-cert read "PK - Memory
 *   allocation failed"; (c) sizing the pool against the FREE HEAP (mallinfo)
 *   with a per-connection TLS reserve then REJECTED the working small plans
 *   outright (c2 fordblks ~352 KiB < the 360448 B parts=2 reserve), and
 *   mallinfo().fordblks proved unreliable in both directions - it undercounts
 *   app-heap that was never sbrk'd and says nothing about contiguity - so
 *   selection does not depend on it. The pool therefore takes a FIXED budget
 *   (DL_POOL_BUDGET below) and the whole remaining heap is left for the mbedTLS
 *   sessions. Selection: for the requested part count take the largest ladder
 *   size B with
 *       parts*B + parts*min(DL_CURL_BUF_MAX, B) <= DL_POOL_BUDGET
 *   whose malloc succeeds; when no size allocates at this part count, shed a
 *   part (down to 2); when even 2 x 16 KiB cannot be allocated, the download
 *   degrades to the single-stream path, and it never fails from that. Under the
 *   96 KiB budget of 2026-12-29 the appliance picked 2 x 32 KiB (parts=2) and
 *   4 x 16 KiB (parts=4), and it ANSWERED the TLS question on 2026-12-30: at
 *   connections=2 two mbedTLS sessions fit (bench c2: 2 x 32 KiB, http=206,
 *   byte-exact, ~99 kbps); at connections=4 they did not (bench c4: the pool
 *   allocated, parts 0/1 downloaded, parts 2/3 died at SEND with rc=27 "Failed
 *   sending HTTP request" got=0 - curl out of memory for the TLS record
 *   buffers). So a connection that fails that way is closed, which hands its
 *   mbedTLS session's heap back, and the connections that did open take over its
 *   range (see download_multi); nothing they received is thrown away.
 *
 * RANGE SAFETY: a part's header callback aborts the transfer unless the FINAL
 * response (after any redirects) is 206 with a Content-Range total matching
 * the artifact size — a server that ignores Range and answers 200 is detected
 * before any body byte can corrupt the part layout, and the caller falls back
 * to the legacy single-stream path on that same route.
 */

/* Pool buffer size ladder, tried largest to smallest (see MEMORY above: the Old 3DS heap
 * could not always give the fixed 256 KiB pool, and every degraded connection cost the whole
 * multi win). download_multi tries the REQUESTED part count at every size that fits the pool
 * budget before shedding a part, so the part count survives and the buffers shrink
 * first. The 16 KiB floor is deliberate: the
 * writer does one FSFILE_Write per buffer, and below 16 KiB the per-write
 * overhead starts to eat the SD-overlap win multi exists for. */
constexpr size_t DL_BUF_SIZES[] = { 256 * 1024, 128 * 1024, 64 * 1024, 32 * 1024, 16 * 1024 };
constexpr int    DL_BUF_SIZES_N = (int)(sizeof DL_BUF_SIZES / sizeof DL_BUF_SIZES[0]);
constexpr size_t DL_BUF_MAX     = DL_BUF_SIZES[0];   /* tried first: New 3DS / roomy heap keeps 256 KiB */

/* The pool's FIXED total budget (Old 3DS appliance bench 2026-12-29/30, reshaped
 * 2026-12-30 to the 3dsDL downloader's numbers). The heap that is left after the
 * pool is what every mbedTLS session has to live in (~150-250 KiB each,
 * estimated), and the measured history is in MEMORY above: a bigger pool that
 * leaves TLS nothing always fails (rc=27/35/77), and sizing the pool against
 * mallinfo() instead rejected the shapes that work. So the pool takes a fixed
 * allowance and the heap keeps the rest - and because the soc buffer dropped
 * 4 MiB -> 1 MiB (3dsDL's size), that allowance can now BE 3dsDL's shape:
 * 4 connections x 256 KiB pool buffers + 4 x 128 KiB curl receive buffers =
 * exactly 1536 KiB, with the ~3 MiB the soc buffer gave back holding the four
 * TLS sessions. A shape (P parts, buffer size B) is tried only when
 *     P*B + P*min(DL_CURL_BUF_MAX, B)  <=  DL_POOL_BUDGET
 * - the pool AND every connection's curl receive buffer inside the budget,
 * nothing counted twice. That admits 2 x 256 KiB (768 KiB used) at parts=2 and
 * 4 x 256 KiB (1536 KiB) at parts=4 - the largest ladder sizes, and the shapes
 * the host suite pins (S33). */
constexpr size_t DL_POOL_BUDGET      = 1536 * 1024;  /* pool + curl receive buffers, TOTAL */
constexpr size_t DL_CURL_BUF_MAX     =  128 * 1024;  /* per-easy CURLOPT_BUFFERSIZE cap in multi */

#ifdef TUROK_UPDATER_HOSTTEST
/* host-test hooks: the test's --wrap=malloc injector needs the ladder to fail ONLY pool
 * allocations (curl's own buffers are 64 KiB+1 single-stream and 128 KiB+1 multi, and must
 * keep working), and the budget tests read back what the pool actually chose - including the
 * budget and the curl-buffer cap themselves, so no test hardcodes them. The pool plan is a
 * fixed function of the part count now (DL_POOL_BUDGET), so there is nothing heap-shaped to
 * inject - which is exactly what S33c proves. */
extern "C" int updater_ht_dl_buf_size(void) { return (int)DL_BUF_MAX; }
extern "C" long long updater_ht_pool_budget(void) { return (long long)DL_POOL_BUDGET; }
extern "C" int updater_ht_curl_buf_max(void) { return (int)DL_CURL_BUF_MAX; }
extern "C" int updater_ht_buf_size_count(void) { return DL_BUF_SIZES_N; }
extern "C" int updater_ht_buf_size_at(int i) { return (i >= 0 && i < DL_BUF_SIZES_N) ? (int)DL_BUF_SIZES[i] : -1; }
extern "C" int updater_ht_is_buf_size(int sz)
{
    for (int i = 0; i < DL_BUF_SIZES_N; i++) if ((int)DL_BUF_SIZES[i] == sz) return 1;
    return 0;
}
static volatile int g_ht_chosen_buf_kb = 0, g_ht_chosen_parts = 0;
extern "C" int updater_ht_chosen_buf_kb(void) { return g_ht_chosen_buf_kb; }
extern "C" int updater_ht_chosen_parts(void) { return g_ht_chosen_parts; }
/* Simulate the Old 3DS hardware bench c4 failure (2026-12-30): every connection at index >= n
 * fails exactly like the hardware's extra TLS sessions did - CURLE_OUT_OF_MEMORY on send ("Failed
 * sending HTTP request"), zero bytes - without touching the network. n<0 fails all of them, n=0
 * (default) disables the hook. */
static volatile int g_ht_multi_oom_above_parts = 0;
extern "C" void updater_ht_set_multi_oom_above_parts(int n) { g_ht_multi_oom_above_parts = n; }
#endif
constexpr int    DL_MAX_PARTS = 4;               /* cfg clamps connections to this */
constexpr int    DL_MIN_MULTI = 1024 * 1024;     /* never split smaller than 1 MiB */
/* Parts start on this boundary, so every SD write is aligned (3dsDL: "Pieces are split on this
 * boundary so SD card writes stay aligned"; it uses 64 KiB, the largest pool buffer here covers it).
 * Unaligned parts: AM refused the finished CIA with 0xD8E0806A (hash check) on 2026-12-30. */
constexpr u64    DL_SPLIT_ALIGN = 256 * 1024;
static_assert(DL_SPLIT_ALIGN % DL_BUF_MAX == 0 && (u64)DL_MIN_MULTI >= DL_SPLIT_ALIGN * DL_MAX_PARTS,
              "every part must be non-empty and start on a buffer boundary");

/* A connection that gets no byte this many times in a row is closed; the waits between are 1, 2, 4 s. */
constexpr int    DL_MAX_STRIKES = 4;

enum MultiResult { MULTI_NA = 0, MULTI_OK, MULTI_FAILED, MULTI_RANGE_UNSUPPORTED, MULTI_CANCELLED };

struct DlBuf {
    char         *data;
    int           state;      /* 0 free, 2 in use */
};

/* The temp file, written only by the worker thread that receives (3dsDL's shape: no second thread). */
struct WriterCtx {
    DlBuf     bufs[DL_MAX_PARTS];      /* one buffer per part - see the pool budget below */
    int       nbufs = 0;
    size_t    buf_size = 0;              /* the size every allocated buffer actually has (ladder) */
    Handle    h = 0;
    bool      have_h = false;
    u32      *crc = nullptr;             /* CRC-32 of each buf_size block as received; null = unchecked */
    int       nblocks = 0;
    size_t    crc_block = 0;             /* buf_size, kept after the pool is freed */
    u64       total_size = 0;
    bool      write_error = false;
    bool      close_error = false;       /* FSFILE_Close failed: the bytes may not be on the card */
    u64  written_done = 0;               /* bytes on the SD, only after a good write */
    u64  write_ms = 0;
    int  calls = 0;
    u64  prealloc_ms = 0;
    u64  close_ms = 0;
};

enum PartState { PART_IDLE = 0, PART_RUNNING, PART_WAITING, PART_CLOSED };

struct DlRange { u64 start, len; };

/* One connection and the range it is fetching. */
struct DlPart {
    WriterCtx *w = nullptr;
    PartState state = PART_IDLE;
    int   strikes = 0;               /* failures in a row without a byte */
    u64   retry_at = 0;              /* PART_WAITING: when to ask again (now_ms) */
    u64   from = 0;                  /* `got` when the running request was made: it asked for the rest */
    const volatile bool *cancel = nullptr;
    const volatile bool *exit_flag = nullptr;
    CURL   *easy = nullptr;
    struct curl_slist *headers = nullptr;
    char    errbuf[CURL_ERROR_SIZE];
    u64   start = 0, len = 0, got = 0, enqueued = 0;
    u64   total = 0;                 /* artifact size (Content-Range check) */
    char *buf = nullptr;             /* current pool buffer, borrowed */
    int   buf_idx = -1;
    size_t buf_used = 0;
    CURLcode rc = CURLE_OK;
    long  http = 0;                  /* final response status (after redirects) */
    bool  content_range_ok = false;
    bool  range_bad = false;         /* server ignored or mis-specified the range */
    long long ttfb_ms = -1, conn_ms = -1, tls_ms = -1, dns_ms = -1;
    char  ip[48] = "";
};

Result open_sd_file_handle(const char *path, u32 flags, Handle *out);   /* defined below */

/* One download runs at a time (the worker is serial). The install reads crc from it afterwards. */
WriterCtx g_dl;

/* Open + pre-size the temp file. */
void dl_open(WriterCtx *w)
{
    const u64 t0 = now_ms();
    Result r = open_sd_file_handle(g_host.temp_cia_path, FS_OPEN_WRITE | FS_OPEN_CREATE, &w->h);
    if (R_SUCCEEDED(r)) {
        r = FSFILE_SetSize(w->h, w->total_size);
        if (R_SUCCEEDED(r)) w->have_h = true;
        else FSFILE_Close(w->h);
    }
    w->prealloc_ms = ms_since(t0);
    if (!w->have_h) {
        char b[96];
        snprintf(b, sizeof b, "updater: writer open/setsize failed r=0x%08lX\n", (unsigned long)r);
        updater_host_log(b);
        w->write_error = true;
    }
}

/* Flush what the FS service holds, then close: only then are the bytes on the card. */
void dl_close(WriterCtx *w)
{
    if (!w->have_h) return;
    const u64 ct = now_ms();
    const Result fr = FSFILE_Flush(w->h);
    const Result cr = FSFILE_Close(w->h);
    w->have_h = false;
    w->close_ms = ms_since(ct);
    if (R_FAILED(fr) || R_FAILED(cr)) {
        char b[96];
        snprintf(b, sizeof b, "updater: writer close failed r=0x%08lX\n", (unsigned long)(R_FAILED(fr) ? fr : cr));
        updater_host_log(b);
        w->close_error = true;
    }
}

/* Take a pool buffer for a part. There is one per part and dl_flush gives it straight back. */
bool dl_acquire(WriterCtx *w, DlPart *p)
{
    for (int i = 0; i < w->nbufs; i++)
        if (w->bufs[i].state == 0) {
            w->bufs[i].state = 2;
            p->buf_idx = i; p->buf = w->bufs[i].data; p->buf_used = 0;
            return true;
        }
    return false;
}

/* Write the part's buffer at its place in the file and free it. */
bool dl_flush(WriterCtx *w, DlPart *p)
{
    const u32 len = (u32)p->buf_used;
    const u64 offset = p->start + p->enqueued;
    if (w->crc) w->crc[offset / w->buf_size] = crc32_of(p->buf, len);
    u32 wrote = 0;
    const u64 wt = now_ms();
    const Result wr = FSFILE_Write(w->h, &wrote, offset, p->buf, len, 0);
    w->write_ms += ms_since(wt);
    w->calls++;
    w->bufs[p->buf_idx].state = 0;
    p->enqueued += len;
    p->buf = nullptr; p->buf_idx = -1; p->buf_used = 0;
    /* a short success (R_SUCCEEDED with wrote < len) is a failed write: the file would have a hole */
    if (R_SUCCEEDED(wr) && wrote == len) { w->written_done += len; return true; }
    char msg[128];
    snprintf(msg, sizeof msg, "updater: writer SD write failed r=0x%08lX at %llu/%lu (wrote %lu)\n",
             (unsigned long)wr, (unsigned long long)offset, (unsigned long)len, (unsigned long)wrote);
    updater_host_log(msg);
    w->write_error = true;
    return false;
}

size_t part_write_cb(char *ptr, size_t size, size_t nmemb, void *userp)
{
    DlPart *p = (DlPart *)userp;
    size_t want = size * nmemb;
    if (*p->cancel || *p->exit_flag || p->w->write_error) return 0;
    /* The headers are fully validated before the body starts: a 206 without a strict Content-Range, or
     * more bytes than this part's range, cannot be placed at the agreed offset — refuse it outright. */
    if (!p->content_range_ok || p->got + want > p->len) { p->range_bad = true; return 0; }
    while (want > 0) {
        if (!p->buf && !dl_acquire(p->w, p)) return 0;
        const size_t bsz = p->w->buf_size;   /* adaptive: whatever the pool actually allocated */
        size_t room = bsz - p->buf_used;
        size_t take = want < room ? want : room;
        memcpy(p->buf + p->buf_used, ptr, take);
        ptr += take;                         /* the rest of a chunk that crosses into the next buffer */
        p->buf_used += take;
        p->got += take;
        want -= take;
        if (p->buf_used == bsz && !dl_flush(p->w, p)) return 0;
    }
    return size * nmemb;
}

/* Track the final status line and validate Content-Range on the fly: a 200
 * (Range ignored) or a wrong total aborts BEFORE any body byte arrives, so a
 * part can never be written at the wrong offset. 3xx redirects pass through. */
size_t part_header_cb(char *line, size_t size, size_t nmemb, void *userp)
{
    DlPart *p = (DlPart *)userp;
    size_t n = size * nmemb;
    if (n >= 5 && strncmp(line, "HTTP/", 5) == 0) {
        /* curl does not promise NUL-terminated lines: parse a bounded copy, never the raw buffer. */
        char st[64];
        if (n >= sizeof st) return 0;                 /* an absurd status line gets no body */
        memcpy(st, line, n); st[n] = '\0';
        p->http = 0;
        p->content_range_ok = false;
        const char *sp = strchr(st, ' ');
        if (sp) p->http = strtol(sp + 1, nullptr, 10);
        if (p->http == 206) return n;
        if (p->http >= 300 && p->http < 400) return n;   /* a redirect: the next status line decides */
        if (p->http == 200) p->range_bad = true;
        return 0;                                        /* never receive a body we cannot place */
    }
    if (p->http == 206 && n > 13 && strncasecmp(line, "Content-Range", 13) == 0) {
        /* A header merely STARTING with the token is a different field — "Content-Range-Foo" is an
         * extension, not our header: ignore it (it must not abort a well-formed 206 that carries a
         * real Content-Range too). RFC 7230 allows no whitespace before the colon, so the colon must
         * follow the token exactly. */
        if (line[13] != ':') return n;
        /* Strict: the exact token "Content-Range:" + spaces + "bytes <start>-<end>/<total>",
         * the span EXACTLY what this request asked for and the total the artifact's, and nothing after the total but
         * whitespace. A wrong unit, a suffix range, trailing garbage or an oversized line are
         * refusals — those bytes would land at an offset the server never agreed
         * to. Parse a NUL-terminated bounded copy: the callback line is not terminated and the
         * network owns it; strtoull must never run past the buffer. */
        char hdr[128];
        if (n >= sizeof hdr) { p->range_bad = true; return 0; }   /* oversized: refuse */
        memcpy(hdr, line, n);
        hdr[n] = '\0';
        const char *c = hdr + 13;
        while (*c == ' ' || *c == '\t') c++;
        bool ok = false;
        if (*c == ':') {
            c++;
            while (*c == ' ' || *c == '\t') c++;
            if (strncasecmp(c, "bytes ", 6) == 0) {
                char *ep = nullptr;
                const char *sbegin = c + 6;
                const unsigned long long s0 = strtoull(sbegin, &ep, 10);
                if (ep && ep != sbegin && *ep == '-') {
                    const char *dbegin = ep + 1;
                    const unsigned long long e0 = strtoull(dbegin, &ep, 10);
                    if (ep && ep != dbegin && *ep == '/') {
                        const char *tbegin = ep + 1;
                        const unsigned long long tot = strtoull(tbegin, &ep, 10);
                        if (ep != tbegin) {
                            while (*ep == ' ' || *ep == '\t' || *ep == '\r' || *ep == '\n') ep++;
                            ok = *ep == '\0' && tot == p->total && s0 == p->start + p->from && e0 == p->start + p->len - 1;
                        }
                    }
                }
            }
        }
        if (ok) { p->content_range_ok = true; return n; }
        p->range_bad = true;
        return 0;
    }
    return n;
}

/* Cancel for every part: the updater's flags plus an SD write error (a dead SD
 * write must stop the receiving too, not fill buffers nobody drains). */
int dl_xferinfo(void *up, curl_off_t, curl_off_t, curl_off_t, curl_off_t)
{
    DlPart *p = (DlPart *)up;
    return (*p->cancel || *p->exit_flag || p->w->write_error) ? 1 : 0;
}

/* ---- the updater ------------------------------------------------------- */

class Updater {
    public:
    bool init();
    void shutdown();
    void start_check();
    UpdaterStatus status() const { return status_; }
    void get_result(UpdaterResult *out);
    void start_install();
    void follow_sleep();
    void cancel();
    void relaunch();
    void get_progress(u64 *done, u64 *total);
    int  check_enabled() const { return cfg_.checked; }
    void set_enabled(int on);

    private:
    void thread_loop();
    static void thread_entry(void *self);

    void do_check();
    void do_install();
    bool fetch(const char *url, ManifestBuf *out, int *http_code);
    MultiResult download_multi(const char *url, u64 size, RouteTiming &t,
                               CURLcode *out_rc, long *out_http);
    bool select_update_candidate(UpdaterResult *res);   /* the failover policy */
    void record_installed_artifact(u64 size, u64 mtime);
    bool verify_temp(u64 size, const char *published, bool blocks, u32 *out_crc);
    bool write_ca_bundle();
    bool sd_has_room(u64 bytes);

    bool          initialized = false;
    bool          sleep_held = false;   /* main thread: the lid may not put the console to sleep */
    bool          curl_ready = false;
    bool          soc_ready = false;
    bool          sslc_ready = false;
    bool          am_ready = false;
    u32          *soc_buffer = nullptr;

    UpdaterCfg    cfg_;

    Thread        thread = nullptr;
    LightLock     lock = 0;
    LightLock     cfg_lock = 0;   /* cfg_ writes + cfg_save: main thread (set_enabled) vs worker */
    volatile bool thread_exit = false;
    volatile bool check_requested = false;
    volatile bool install_requested = false;
    volatile bool cancel_requested = false;

    volatile UpdaterStatus status_ = UpdaterStatus::Idle;
    UpdaterResult result_ = {};
    volatile u64  progress_done = 0;
    volatile u64  progress_total = 0;
};

/* ---- worker thread (MusicStream idiom) --------------------------------- */

void Updater::thread_entry(void *self)
{
    /* R1 (AGENTS.md §3): FPSCR is per-thread state and this worker runs float
     * math inside libcurl/mbedtls. Establish Flush-to-Zero (FZ) + Default-NaN
     * (DN) at entry so denormal results cannot stall the VFP11 on this thread,
     * independent of what libctru initialized. See main_3ds.h for the full
     * rationale. This MUST stay the first statement of the worker. */
    updater_host_thread_init();
    static_cast<Updater *>(self)->thread_loop();
}

void Updater::thread_loop()
{
    while (!thread_exit) {
        if (check_requested) {
            check_requested = false;
            cancel_requested = false;
            do_check();
        }
        if (install_requested) {
            install_requested = false;
            cancel_requested = false;
            do_install();
        }
        svcSleepThread((s64)WORKER_POLL_MS * 1000 * 1000);
    }
}

/* ---- lifecycle --------------------------------------------------------- */

bool Updater::init()
{
    if (initialized) return true;

    /* First, before any early return: set_enabled() and get_result() take
     * these even when the updater stays inert. */
    LightLock_Init(&lock);
    LightLock_Init(&cfg_lock);

    cfg_load(&cfg_);
    if (!cfg_.checked) {
        /* Opt-in off: stay fully inert — no curl, no sockets, no thread. */
        initialized = true;
        status_ = UpdaterStatus::Idle;
        return true;
    }

    mkdir(g_host.cfg_dir, 0777);

    if (!write_ca_bundle()) {
        updater_host_log("updater: could not write CA bundle, update checking disabled\n");
        initialized = true;
        return true;   /* inert, not a boot failure */
    }

    if (curl_global_init(CURL_GLOBAL_ALL) != 0) {
        updater_host_log("updater: curl_global_init failed\n");
        initialized = true;
        return true;
    }
    curl_ready = true;
    share_acquire();      /* one DNS + TLS session cache for every handle below */

    soc_buffer = (u32 *)memalign(0x1000, SOC_BUFFER_SIZE);
    if (!soc_buffer || socInit(soc_buffer, SOC_BUFFER_SIZE) != 0) {
        updater_host_log("updater: socInit failed (no wifi?), update checking disabled\n");
        if (soc_buffer) { free(soc_buffer); soc_buffer = nullptr; }
        share_release();
        curl_global_cleanup(); curl_ready = false;
        initialized = true;
        return true;
    }
    soc_ready = true;

    /* devkitPro's mbedTLS draws its random numbers through
     * sslcGenerateRandomData and never checks the result: with no open SSLC
     * session every TLS handshake is keyed from whatever happens to be on the
     * stack (3dsDL's Services::start opens sslcInit(0) for exactly this
     * reason). Non-fatal here: log and carry on — a console without the ssl
     * service still gets a working handshake, weakly keyed, which is what every
     * build before this had. The host test never compiles this (no __3DS__). */
#ifdef __3DS__
    {
        const Result ssr = sslcInit(0);
        if (R_FAILED(ssr)) {
            char b[96];
            snprintf(b, sizeof b, "updater: sslcInit failed r=0x%08lX (TLS random will be weak)\n",
                     (unsigned long)ssr);
            updater_host_log(b);
        } else {
            sslc_ready = true;
        }
    }
#endif

    /* AM serves every install call below (and the title lookups).
     * Without amInit the service handle is invalid and they all fail
     * 0xD8E007F7 (invalid handle) -- measured on hardware 2026-11-30
     * after a full download died at StartCiaInstallOverwrite. */
    {
        Result amr = amInit();
        if (R_FAILED(amr)) {
            char b[96];
            snprintf(b, sizeof(b), "updater: amInit failed r=0x%08lX, install disabled\n", (unsigned long)amr);
            updater_host_log(b);
#ifdef __3DS__
            if (sslc_ready) { sslcExit(); sslc_ready = false; }
#endif
            socExit(); soc_ready = false;
            free(soc_buffer); soc_buffer = nullptr;
            share_release();
            curl_global_cleanup(); curl_ready = false;
            initialized = true;
            return true;   /* inert, not a boot failure */
        }
        am_ready = true;
    }

    thread_exit = false;
    thread = threadCreate(thread_entry, this, WORKER_STACK_SIZE, 0x28, -2, false);
    if (!thread) {
        updater_host_log("updater: threadCreate failed\n");
#ifdef __3DS__
        if (sslc_ready) { sslcExit(); sslc_ready = false; }
#endif
        socExit(); soc_ready = false;
        free(soc_buffer); soc_buffer = nullptr;
        share_release();
        curl_global_cleanup(); curl_ready = false;
        initialized = true;
        return true;
    }

    initialized = true;
    return true;
}

void Updater::shutdown()
{
    if (!initialized) return;

    if (thread) {
        thread_exit = true;
        cancel_requested = true;     /* unblock a running transfer's write cb */
        threadJoin(thread, U64_MAX);
        threadFree(thread);
        thread = nullptr;
    }
    if (sleep_held) { sleep_held = false; aptSetSleepAllowed(true); }
    /* The worker is joined: it was the only user of the shared caches, so the
     * CURLSH goes away here (while curl is still globally initialized). */
    share_release();
    if (am_ready) { amExit(); am_ready = false; }
#ifdef __3DS__
    if (sslc_ready) { sslcExit(); sslc_ready = false; }   /* before socExit, 3dsDL's order */
#endif
    if (soc_ready) { socExit(); soc_ready = false; }
    if (soc_buffer) { free(soc_buffer); soc_buffer = nullptr; }
    if (curl_ready) { curl_global_cleanup(); curl_ready = false; }

    initialized = false;
}

void Updater::start_check()
{
    if (!initialized || !thread) return;
    if (!cfg_.checked) return;
    if (status_ == UpdaterStatus::Checking) return;
    memset(&result_, 0, sizeof(result_));
    status_ = UpdaterStatus::Checking;
    check_requested = true;
}

void Updater::start_install()
{
    if (!initialized || !thread) return;
    if (status_ != UpdaterStatus::UpdateAvailable) return;
    if (!sleep_held && aptIsSleepAllowed()) {   /* a closed lid must not cut the download or AM's writes */
        aptSetSleepAllowed(false);
        sleep_held = true;
    }
    install_requested = true;
}

/* Lets the console sleep again once the install has settled; the host polls the status every frame. */
void Updater::follow_sleep()
{
    if (!sleep_held || install_requested) return;
    const UpdaterStatus st = status_;
    if (st == UpdaterStatus::UpdateAvailable || st == UpdaterStatus::Downloading || st == UpdaterStatus::Installing) return;
    sleep_held = false;
    aptSetSleepAllowed(true);
}

void Updater::cancel()
{
    cancel_requested = true;
    if (status_ == UpdaterStatus::Downloading || status_ == UpdaterStatus::Installing ||
        status_ == UpdaterStatus::Checking) {
        status_ = UpdaterStatus::Cancelled;
    }
}

void Updater::get_result(UpdaterResult *out)
{
    if (!out) return;
    LightLock_Lock(&lock);
    *out = result_;
    out->status = status_;
    LightLock_Unlock(&lock);
}

void Updater::get_progress(u64 *done, u64 *total)
{
    /* The worker publishes progress under this lock (single-stream sink flush, multi drain loop);
     * readers take the same lock so a u64 cannot tear on ARM11. */
    LightLock_Lock(&lock);
    if (done)  *done  = progress_done;
    if (total) *total = progress_total;
    LightLock_Unlock(&lock);
}

void Updater::set_enabled(int on)
{
    LightLock_Lock(&cfg_lock);
    cfg_.checked = on ? 1 : 0;
    cfg_save(&cfg_);
    LightLock_Unlock(&cfg_lock);
}

/* ---- CA bundle --------------------------------------------------------- */

bool Updater::write_ca_bundle()
{
    FILE *f = fopen(cfg_.ca_path, "wb");
    if (!f) return false;
    size_t n = strlen(UPDATER_CA_BUNDLE_PEM);
    size_t w = fwrite(UPDATER_CA_BUNDLE_PEM, 1, n, f);
    /* A full SD card fails at the flush: a truncated bundle must not pass. */
    const bool closed = fclose(f) == 0;
    return w == n && closed;
}

/* ---- free space (best effort) ------------------------------------------ *
 * statvfs on sdmc is unreliable on some firmwares (often reports 0). A 0 return
 * means "unknown" and callers must proceed and let the install API fail rather
 * than block a real update on a missing number. */

u64 sd_free_bytes()
{
    struct statvfs st;
    if (statvfs("sdmc:/", &st) != 0) return 0;        /* unknown */
    return (u64)st.f_bavail * (u64)st.f_frsize;       /* 0 also means unknown */
}

bool Updater::sd_has_room(u64 bytes)
{
    u64 free_bytes = sd_free_bytes();
    if (free_bytes == 0) return true;                 /* unknown -> let install decide */
    return free_bytes > bytes;
}

/* ---- HTTP fetch -------------------------------------------------------- */

bool Updater::fetch(const char *url, ManifestBuf *out, int *http_code)
{
    CURL *curl = curl_easy_init();
    if (!curl) return false;

    out->data = nullptr; out->len = 0; out->cap = MANIFEST_CAP; out->overflow = false;

    struct curl_slist *headers = nullptr;
    headers = curl_slist_append(headers, g_host.user_agent_header);
    headers = curl_slist_append(headers, "Accept: application/json");

    curl_easy_setopt(curl, CURLOPT_URL, (char *)url);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_SOCKOPTFUNCTION, updater_sockopt);
    curl_easy_setopt(curl, CURLOPT_BUFFERSIZE, 64L * 1024L);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, manifest_write);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, out);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, cancel_xferinfo_cb);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, (void *)&cancel_requested);
    char errbuf[CURL_ERROR_SIZE] = "";
    apply_redirect_policy(curl, errbuf);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, (long)cfg_.timeout_sec);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, (long)cfg_.timeout_sec);
    curl_easy_setopt(curl, CURLOPT_PROTOCOLS, (long)CURLPROTO_HTTPS);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);   /* never disabled */
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);
    curl_easy_setopt(curl, CURLOPT_CAINFO, cfg_.ca_path);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    if (g_share) curl_easy_setopt(curl, CURLOPT_SHARE, g_share);

    CURLcode rc = curl_easy_perform(curl);
    long code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
    if (http_code) *http_code = (int)code;
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);

    if (rc != CURLE_OK || out->overflow || out->data == nullptr) {
        /* Redirects are the server's business, not ours (we follow up
         * to 10 hops of any 301/302/307/308, cross-host included). If
         * the stack still refuses, the log must say exactly what it
         * refused, because guessing costs a hardware cycle each. */
        char logbuf[192];
        snprintf(logbuf, sizeof(logbuf), "updater: fetch failed rc=%d http=%ld err=%s\n",
                 (int)rc, code, errbuf[0] ? errbuf : "(none)");
        updater_host_log(logbuf);
        if (out->data) free(out->data);
        out->data = nullptr; out->len = 0;
        return false;
    }
    if (code != 200) { free(out->data); out->data = nullptr; out->len = 0; return false; }
    return true;
}

void Updater::record_installed_artifact(u64 size, u64 mtime)
{
    LightLock_Lock(&cfg_lock);
    cfg_.installed_size = size;
    cfg_.installed_mtime = mtime;
    cfg_save(&cfg_);
    LightLock_Unlock(&cfg_lock);
}

/* ---- the failover policy (single place) -------------------------------- */
/* archive.org is PRIMARY; GitHub is consulted ONLY when archive.org is
 * unreachable or has no usable artifact entry. The accepted source
 * supplies BOTH the version and the download URL — never mixed across sources.
 * Returns true if a newer artifact was found (result_ filled). */
bool Updater::select_update_candidate(UpdaterResult *res)
{
    int local[3];
    local_version(local);
    res->local[0] = local[0]; res->local[1] = local[1]; res->local[2] = local[2];

    /* ---- PRIMARY: archive.org metadata ---- */
    ManifestBuf ab = {};
    int ahttp = 0;
    bool archive_answered = fetch(cfg_.archive_meta, &ab, &ahttp);
    if (archive_answered) {
        const char *b = nullptr, *e = nullptr;
        if (json_named_object(ab.data, g_host.archive_artifact_name, &b, &e)) {
            /* copy the object span so the key search stays local to it */
            size_t span = (size_t)(e - b);
            char *obj = (char *)malloc(span + 1);
            if (obj) {
                memcpy(obj, b, span); obj[span] = '\0';
                char mtime_s[32] = "", size_s[32] = "", crc[16] = "";
                json_string(obj, "mtime", mtime_s, sizeof(mtime_s), nullptr);
                json_string(obj, "size",  size_s,  sizeof(size_s),  nullptr);
                json_string(obj, "crc32", crc,     sizeof(crc),     nullptr);
                free(obj);

                u64 size  = strtoull(size_s, nullptr, 10);
                u64 mtime = strtoull(mtime_s, nullptr, 10);

                char version[32] = "";
                ArchiveFacts facts = {};
                facts.have_version = archive_metadata_version(ab.data, version, sizeof(version)) &&
                                     parse_version(version, facts.remote);
                for (int i = 0; i < 3; i++) facts.local[i] = local[i];
                facts.size = size;
                facts.mtime = mtime;
                facts.base_size = cfg_.installed_size;
                facts.base_mtime = cfg_.installed_mtime;
                const ArchiveVerdict verdict = decide_archive(facts);

                /* Report what archive.org holds even when it is not offered,
                 * so the host can show the published version. */
                res->size = size;
                res->mtime = mtime;
                snprintf(res->crc32, sizeof(res->crc32), "%s", crc);
                for (int i = 0; i < 3; i++)
                    res->remote[i] = facts.have_version ? facts.remote[i] : local[i];
                if (facts.have_version)
                    snprintf(res->version, sizeof(res->version), "%s", version);

                if (verdict == ArchiveVerdict::Bootstrap)
                    record_installed_artifact(size, mtime);

                if (verdict == ArchiveVerdict::Offer) {
                    res->source = UpdaterSource::ArchiveOrg;
                    /* Go straight at the item's own server (the metadata's
                     * d1 + dir): the /download/ endpoint answers with a
                     * redirect to exactly this host, and every redirect
                     * hop is another chance for the handheld stack to
                     * fail (301/302 handling, a second TLS handshake).
                     * No redirect, no hop. The configured URL stays the
                     * fallback when the fields are absent. */
                    if (!archive_direct_url(ab.data, g_host.archive_artifact_name,
                                            res->url, sizeof(res->url)))
                        snprintf(res->url, sizeof(res->url), "%s", cfg_.archive_dl);
                    free(ab.data);
                    return true;
                }
                /* archive.org answered but artifact is not newer: literal rule —
                 * archive.org wins, do NOT consult GitHub. */
                free(ab.data);
                return false;
            }
        }
        free(ab.data);
        /* answered but no usable entry -> fall through to GitHub */
    }

    /* Cancelled during the archive.org fetch: do not start a second
     * source (its blocking name lookup would delay a host's shutdown). */
    if (cancel_requested) {
        return false;
    }

    /* ---- FALLBACK: GitHub releases/latest ---- */
    ManifestBuf gb = {};
    int ghttp = 0;
    if (!fetch(cfg_.github, &gb, &ghttp)) {
        /* both sources failed */
        res->error = archive_answered ? UPDATER_ERR_NO_MANIFEST : UPDATER_ERR_NO_NETWORK;
        snprintf(res->error_text, sizeof(res->error_text), "no release info");
        return false;
    }

    char tag[32] = "";
    json_string(gb.data, "tag_name", tag, sizeof(tag), nullptr);

    /* find the .cia asset object and take its url + size from the SAME source */
    const char *b = nullptr, *e = nullptr;
    bool have_asset = json_object_containing(gb.data, ".cia", &b, &e);
    char url[512] = "", size_s[32] = "";
    if (have_asset) {
        size_t span = (size_t)(e - b);
        char *obj = (char *)malloc(span + 1);
        if (obj) {
            memcpy(obj, b, span); obj[span] = '\0';
            json_string(obj, "browser_download_url", url, sizeof(url), nullptr);
            json_string(obj, "size", size_s, sizeof(size_s), nullptr);
            free(obj);
        }
    }
    free(gb.data);

    int remote[3];
    if (!parse_version(tag, remote) || url[0] == '\0') {
        res->error = UPDATER_ERR_NO_MANIFEST;
        snprintf(res->error_text, sizeof(res->error_text), "bad release manifest");
        return false;
    }

    if (compare_version(remote, local) <= 0)
        return false;   /* up to date */

    res->source = UpdaterSource::Github;
    snprintf(res->version, sizeof(res->version), "%s", tag);
    snprintf(res->url, sizeof(res->url), "%s", url);
    res->size = strtoull(size_s, nullptr, 10);
    res->mtime = 0;
    res->remote[0] = remote[0]; res->remote[1] = remote[1]; res->remote[2] = remote[2];
    return true;
}

/* ---- check pass -------------------------------------------------------- */

void Updater::do_check()
{
    UpdaterResult res = {};
    res.source = UpdaterSource::None;
    res.error = UPDATER_ERR_NONE;

    bool newer = select_update_candidate(&res);

    LightLock_Lock(&lock);
    if (cancel_requested) {
        status_ = UpdaterStatus::Cancelled;
    } else if (res.error != UPDATER_ERR_NONE && !newer) {
        status_ = UpdaterStatus::Failed;     /* degrades silently — no popup */
    } else {
        status_ = newer ? UpdaterStatus::UpdateAvailable : UpdaterStatus::UpToDate;
    }
    result_ = res;
    result_.status = status_;
    LightLock_Unlock(&lock);
}

/* ---- title identity ---------------------------------------------------- */

u64 running_title_id()
{
    s64 tid = 0;
    if (R_SUCCEEDED(svcGetProcessInfo(&tid, 0xFFFF8001 /*current process*/, PROCESSINFO_PROGRAM_ID)))
        return (u64)tid;
    return 0;
}

/* Find which media (SD first, then NAND) holds our title, for in-place
 * overwrite. Defaults to SD (FBI's usual target) if not found. */
FS_MediaType running_title_media(u64 tid)
{
    static u64 ids[2048];
    const FS_MediaType medias[2] = { MEDIATYPE_SD, MEDIATYPE_NAND };
    for (int m = 0; m < 2; m++) {
        u32 count = 0;
        if (R_FAILED(AM_GetTitleCount(medias[m], &count))) continue;
        u32 n = count < 2048 ? count : 2048;
        count = 0;
        if (R_FAILED(AM_GetTitleList(&count, medias[m], n, ids))) continue;
        for (u32 i = 0; i < count; i++)
            if (ids[i] == tid) return medias[m];
    }
    return MEDIATYPE_SD;
}

/* Open an SD file by absolute path and return a raw file Handle (for
 * AM_GetCiaRequiredSpace). Builds a UTF-16 path from the ASCII path. The
 * ARCHIVE_SDMC archive is rooted at the SD card, so the path must be relative
 * to it — strip a leading "sdmc:" from the libc-style path. */
Result open_sd_file_handle(const char *path, u32 flags, Handle *out)
{
    static u16 wpath[600];
    if (strncmp(path, "sdmc:", 5) == 0) path += 5;   /* archive is already SDMC-rooted */
    size_t i = 0;
    for (; path[i] && i < 600 - 1; i++) wpath[i] = (u16)path[i];
    wpath[i] = 0;
    FS_Path empty;
    empty.type = PATH_EMPTY;
    empty.size = 0;
    empty.data = nullptr;
    FS_Path p;
    p.type = PATH_UTF16;
    p.size = (u32)((i + 1) * sizeof(u16));
    p.data = wpath;
    return FSUSER_OpenFileDirectly(out, ARCHIVE_SDMC, empty, p, flags, 0);
}

/* ---- the multi-connection receiver (worker thread) ---------------------- *
 * N range parts on one curl_multi. A part whose request fails keeps what it has: after a drop in the
 * middle of its range it asks at once for the rest, after a failure without a byte it waits 1, 2, 4 s.
 * A part that cannot be opened (DL_MAX_STRIKES in a row, no memory, an HTTP refusal) is closed and the
 * bytes it still owed are split evenly over the open parts, which fetch them when their own range is
 * done. The other parts never stop. Only when no part is left does the download fail.
 * Returns MULTI_NA when resources are unavailable (caller: single stream, same route),
 * MULTI_RANGE_UNSUPPORTED when the server refused to honour ranges (caller: single stream, same
 * route), MULTI_CANCELLED on cancel/exit, MULTI_FAILED for everything else (caller: single stream,
 * then the next route). The file is closed and the pool freed on every return. */
MultiResult Updater::download_multi(const char *url, u64 size, RouteTiming &t,
                                    CURLcode *out_rc, long *out_http)
{
    *out_rc = CURLE_OK; *out_http = 0;
    int nparts = cfg_.connections;
    if (nparts > DL_MAX_PARTS) nparts = DL_MAX_PARTS;
    int pool_buf_kb = 0;   /* the ladder's choice, kept after free_pool() zeroes w.buf_size */

    /* One download runs at a time (the worker is serial), so one static ctx. Every field is reset
     * explicitly — WriterCtx has default member initializers, so no memset.
     * ALL pool slots are nulled on entry, not just the ones this attempt uses: a previous download's
     * freed pointers must never survive here, or a later malloc-failure cleanup frees them twice. */
    WriterCtx &w = g_dl;
    for (int i = 0; i < DL_MAX_PARTS; i++) {
        w.bufs[i].data = nullptr; w.bufs[i].state = 0;
    }
    w.nbufs = 0;
    w.buf_size = 0;
#ifdef TUROK_UPDATER_HOSTTEST
    g_ht_chosen_buf_kb = 0; g_ht_chosen_parts = 0;   /* a failed attempt must not report the last one */
#endif
    w.total_size = 0;
    w.h = 0; w.have_h = false; w.write_error = false; w.close_error = false;
    free(w.crc); w.crc = nullptr; w.nblocks = 0;
    w.written_done = 0; w.write_ms = 0; w.calls = 0;
    w.prealloc_ms = 0; w.close_ms = 0;

    /* Free exactly the slots this attempt allocated, nulling every pointer freed — on EVERY path
     * (open error, multi init fail, normal return). A
     * dangling slot that outlives the attempt is a double free waiting for the next malloc failure. */
    auto free_pool = [&]() {
        for (int i = 0; i < w.nbufs; i++) { free(w.bufs[i].data); w.bufs[i].data = nullptr; w.bufs[i].state = 0; }
        w.nbufs = 0;
        w.buf_size = 0;   /* the next attempt re-derives both: a stale size with nbufs==0 would
                           * let part_write_cb compute room = stale - 0 and overrun a smaller pool */
    };

    /* Buffer pool: ONE buffer per part (nbufs == parts), sized from the FIXED
     * DL_POOL_BUDGET (Old 3DS hardware bench 2026-12-29: the malloc-only ladder
     * gave 3 x 128 KiB at parts=2 and 5 x 64 KiB at parts=4, the heap had nothing
     * left for the TLS sessions and every connection failed; the mallinfo-reserve
     * replacement then rejected those working plans outright - see DL_POOL_BUDGET
     * above). Preference order: the requested part count first - that is what the
     * config asked for - at the largest ladder size that fits the budget and
     * actually allocates; only when no size fits or allocates at this part count
     * is a part shed. One buffer per part, so no part ever waits for one. On allocation failure the partial
     * buffers of that step are freed before the next size is tried, so a failed
     * ladder step can never leak or double free. */
    bool pool_ok = false;
    long long pool_bytes = 0;   /* the chosen shape's budget use (pool + curl bufs), for the log */
    for (int try_parts = nparts; try_parts >= 2 && !pool_ok; try_parts--) {
        for (int si = 0; si < DL_BUF_SIZES_N && !pool_ok; si++) {
            const size_t bs = DL_BUF_SIZES[si];
            const size_t curl_buf = bs < DL_CURL_BUF_MAX ? bs : DL_CURL_BUF_MAX;
            /* the pool plus every connection's curl receive buffer must fit the budget */
            const long long shape = (long long)try_parts * ((long long)bs + (long long)curl_buf);
            if (shape > (long long)DL_POOL_BUDGET) continue;
            w.nbufs = try_parts;
            int got = 0;
            for (; got < w.nbufs; got++) {
                w.bufs[got].data = (char *)malloc(bs);
                w.bufs[got].state = 0;
                if (!w.bufs[got].data) break;
            }
            if (got == w.nbufs) {
                pool_ok = true;
                w.buf_size = bs;
                pool_buf_kb = (int)(bs / 1024);
                nparts = try_parts;
                pool_bytes = shape;
                break;
            }
            for (int j = 0; j < got; j++) { free(w.bufs[j].data); w.bufs[j].data = nullptr; w.bufs[j].state = 0; }
            w.nbufs = 0;
        }
    }
    if (!pool_ok) {
        updater_host_log("updater: multi buffers unavailable, single stream\n");
        return MULTI_NA;
    }
    {   /* One line per multi download: the shape the fixed budget chose and the bytes
         * of it the pool actually took. This is the visible proof the budget worked (the
         * Old 3DS and New 3DS show the same plan - 2 x 256 KiB at connections=2,
         * 4 x 256 KiB at connections=4 - the plan is heap-independent by design), and
         * the runner and host tests parse it. */
        char mb[160];
        snprintf(mb, sizeof mb,
                 "updater: multi buffers %d x %u KiB (parts=%d) pool_bytes=%lld\n",
                 w.nbufs, (unsigned)(w.buf_size / 1024), nparts, pool_bytes);
        updater_host_log(mb);
    }
#ifdef TUROK_UPDATER_HOSTTEST
    g_ht_chosen_buf_kb = (int)(w.buf_size / 1024); g_ht_chosen_parts = nparts;
#endif
    w.total_size = size;
    w.crc_block = w.buf_size;
    w.nblocks = (int)((size + w.buf_size - 1) / w.buf_size);
    w.crc = (u32 *)calloc((size_t)w.nblocks, sizeof(u32));
    dl_open(&w);
    if (w.write_error) {   /* open or FSFILE_SetSize failed */
        free_pool();
        *out_rc = CURLE_WRITE_ERROR;
        return MULTI_FAILED;
    }

    DlPart part[DL_MAX_PARTS];
    CURLM *m = curl_multi_init();
    if (!m) {
        dl_close(&w);
        free_pool();
        *out_rc = CURLE_OUT_OF_MEMORY;
        return MULTI_NA;
    }

    /* Published under the updater lock, monotonic, so get_progress() never goes backwards. */
    auto publish = [&](u64 wd) {
        LightLock_Lock(&lock);
        if (wd > progress_done) progress_done = wd;
        LightLock_Unlock(&lock);
    };

    /* The ranges no part holds yet: first the whole file in nparts ranges of about the same length, later
     * what closed parts still owed. Each starts on a buffer boundary. Three closed parts leave at most
     * 3 + 2 + 1 ranges behind. */
    DlRange todo[DL_MAX_PARTS + 6];
    int ntodo = 0;
    u64 start = 0;
    bool init_ok = true;
    for (int i = 0; i < nparts; i++) {
        u64 end = size;
        if (i + 1 < nparts) { end = size / (u64)nparts * (u64)(i + 1); end -= end % DL_SPLIT_ALIGN; }
        todo[ntodo++] = { start, end - start };
        start = end;
    }
    for (int i = 0; i < nparts && init_ok; i++) {
        DlPart &q = part[i];
        q.w = &w; q.cancel = &cancel_requested; q.exit_flag = &thread_exit;
        q.total = size;
        q.easy = curl_easy_init();
        if (!q.easy) { init_ok = false; break; }
        q.headers = curl_slist_append(nullptr, g_host.user_agent_header);
        curl_easy_setopt(q.easy, CURLOPT_URL, url);
        curl_easy_setopt(q.easy, CURLOPT_HTTPHEADER, q.headers);
        curl_easy_setopt(q.easy, CURLOPT_SOCKOPTFUNCTION, updater_sockopt);
        /* Per-easy receive buffer: curl reads the socket into this before handing chunks to
         * part_write_cb, so in multi every connection holds one on the main heap ON TOP of the
         * pool — the fixed budget above counts exactly min(DL_CURL_BUF_MAX, buf_size) per part,
         * so this setopt must stay equal to that value or the budget lies. The cap is 128 KiB
         * (3dsDL's measured curl buffer size): the socket keeps its own 48 KiB SO_RCVBUF
         * (updater_sockopt), so this is curl's copy-out buffer, and every KiB here is a KiB
         * taken from the heap the TLS sessions live in — the budget counts it precisely so the
         * shape stays affordable. The single-stream path keeps its 64 KiB unchanged. */
        curl_easy_setopt(q.easy, CURLOPT_BUFFERSIZE,
                         (long)(w.buf_size < DL_CURL_BUF_MAX ? w.buf_size : DL_CURL_BUF_MAX));
        curl_easy_setopt(q.easy, CURLOPT_WRITEFUNCTION, part_write_cb);
        curl_easy_setopt(q.easy, CURLOPT_WRITEDATA, &q);
        curl_easy_setopt(q.easy, CURLOPT_HEADERFUNCTION, part_header_cb);
        curl_easy_setopt(q.easy, CURLOPT_HEADERDATA, &q);
        curl_easy_setopt(q.easy, CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(q.easy, CURLOPT_XFERINFOFUNCTION, dl_xferinfo);
        curl_easy_setopt(q.easy, CURLOPT_XFERINFODATA, &q);
        apply_redirect_policy(q.easy, q.errbuf);
        curl_easy_setopt(q.easy, CURLOPT_CONNECTTIMEOUT, (long)cfg_.timeout_sec);
        curl_easy_setopt(q.easy, CURLOPT_LOW_SPEED_LIMIT, 1L);
        curl_easy_setopt(q.easy, CURLOPT_LOW_SPEED_TIME, 30L);
        curl_easy_setopt(q.easy, CURLOPT_PROTOCOLS, (long)CURLPROTO_HTTPS);
        curl_easy_setopt(q.easy, CURLOPT_SSL_VERIFYPEER, 1L);
        curl_easy_setopt(q.easy, CURLOPT_SSL_VERIFYHOST, 2L);
        curl_easy_setopt(q.easy, CURLOPT_CAINFO, cfg_.ca_path);
        curl_easy_setopt(q.easy, CURLOPT_NOSIGNAL, 1L);
        curl_easy_setopt(q.easy, CURLOPT_PRIVATE, (void *)&q);
        if (g_share) curl_easy_setopt(q.easy, CURLOPT_SHARE, g_share);
    }

    /* The request ended with bytes missing: ask again, or close the part and share out its range. */
    auto failed = [&](DlPart &q) {
        char b[256];
        snprintf(b, sizeof b, "updater: multi part %d rc=%d http=%ld got=%llu/%llu err=%s\n",
                 (int)(&q - part), (int)q.rc, q.http, (unsigned long long)q.got, (unsigned long long)q.len,
                 q.errbuf[0] ? q.errbuf : "(none)");
        updater_host_log(b);
        *out_rc = q.rc; *out_http = q.http;
        t.retries++;
        if (q.got > q.from) q.strikes = 0;
        else if ((q.http != 0 && q.http != 206) || q.rc == CURLE_OUT_OF_MEMORY || q.rc == CURLE_FAILED_INIT ||
                 q.rc == CURLE_SSL_CACERT_BADFILE || q.rc == CURLE_PEER_FAILED_VERIFICATION)
            q.strikes = DL_MAX_STRIKES;      /* asking again at once gets the same answer */
        else q.strikes++;
        if (q.strikes < DL_MAX_STRIKES) {
            q.state = PART_WAITING;
            q.retry_at = now_ms() + (q.strikes ? 500u << q.strikes : 0u);
            return;
        }
        q.state = PART_CLOSED;
        if (q.buf) { w.bufs[q.buf_idx].state = 0; q.buf = nullptr; q.buf_idx = -1; q.buf_used = 0; }
        int open = 0;
        for (int i = 0; i < nparts; i++) if (part[i].state != PART_CLOSED) open++;
        snprintf(b, sizeof b, "updater: multi part %d closed, %d left\n", (int)(&q - part), open);
        updater_host_log(b);
        if (!open) return;
        u64 at = q.start + q.enqueued, left = q.len - q.enqueued;   /* what is not on the card */
        u64 share = left / (u64)open + DL_SPLIT_ALIGN - 1;
        share -= share % DL_SPLIT_ALIGN;
        if (share == 0) share = DL_SPLIT_ALIGN;
        while (left > 0) {
            const u64 len = left < share || ntodo + 1 == (int)(sizeof todo / sizeof todo[0]) ? left : share;
            todo[ntodo++] = { at, len };
            at += len; left -= len;
        }
    };

    /* Ask for the bytes the part's range still misses. */
    auto request = [&](DlPart &q) {
        q.state = PART_RUNNING;
        q.from = q.got;
        q.content_range_ok = false;
        q.http = 0;
        q.errbuf[0] = '\0';
        char range[64];
        snprintf(range, sizeof range, "%llu-%llu",
                 (unsigned long long)(q.start + q.from), (unsigned long long)(q.start + q.len - 1));
        curl_easy_setopt(q.easy, CURLOPT_RANGE, range);
#ifdef TUROK_UPDATER_HOSTTEST
        if (g_ht_multi_oom_above_parts != 0 && &q - part >= g_ht_multi_oom_above_parts) {
            q.rc = CURLE_OUT_OF_MEMORY;
            snprintf(q.errbuf, sizeof q.errbuf, "Failed sending HTTP request");
            failed(q);
            return;
        }
#endif
        curl_multi_add_handle(m, q.easy);
    };

    bool aborted = false;
    const u64 wall_t0 = now_ms();
    if (!init_ok) {
        aborted = true;   /* cleanup below; the result comes out via all_ok=false */
    } else {
        for (;;) {
            const u64 now = now_ms();
            int open = 0, busy = 0;
            for (int i = 0; i < nparts; i++) {
                DlPart &q = part[i];
                if (q.state == PART_IDLE && ntodo > 0) {
                    q.start = todo[0].start; q.len = todo[0].len;
                    memmove(todo, todo + 1, (size_t)--ntodo * sizeof todo[0]);
                    q.got = q.enqueued = 0;
                    q.strikes = 0;
                    request(q);
                } else if (q.state == PART_WAITING && now >= q.retry_at) request(q);
                if (q.state != PART_CLOSED) open++;
                if (q.state == PART_RUNNING || q.state == PART_WAITING) busy++;
            }
            if (open == 0 || (busy == 0 && ntodo == 0)) break;

            int running = 0, ended = 0;
            curl_multi_perform(m, &running);
            struct CURLMsg *msg = nullptr;
            int mq = 0;
            while ((msg = curl_multi_info_read(m, &mq)) != nullptr) {
                if (msg->msg != CURLMSG_DONE) continue;
                char *priv = nullptr;
                curl_easy_getinfo(msg->easy_handle, CURLINFO_PRIVATE, &priv);
                DlPart *q = (DlPart *)priv;
                if (!q) continue;
                ended++;
                q->rc = msg->data.result;
                long code = 0;
                curl_easy_getinfo(q->easy, CURLINFO_RESPONSE_CODE, &code);
                q->http = code;
                curl_off_t v = -1;
                if (curl_easy_getinfo(q->easy, CURLINFO_STARTTRANSFER_TIME_T, &v) == CURLE_OK && v >= 0) q->ttfb_ms = (long long)(v / 1000);
                v = -1;
                if (curl_easy_getinfo(q->easy, CURLINFO_CONNECT_TIME_T, &v) == CURLE_OK && v >= 0) q->conn_ms = (long long)(v / 1000);
                v = -1;
                if (curl_easy_getinfo(q->easy, CURLINFO_APPCONNECT_TIME_T, &v) == CURLE_OK && v >= 0) q->tls_ms = (long long)(v / 1000);
                v = -1;
                if (curl_easy_getinfo(q->easy, CURLINFO_NAMELOOKUP_TIME_T, &v) == CURLE_OK && v >= 0) q->dns_ms = (long long)(v / 1000);
                char *ip = nullptr;
                if (curl_easy_getinfo(q->easy, CURLINFO_PRIMARY_IP, &ip) == CURLE_OK && ip && ip[0])
                    snprintf(q->ip, sizeof(q->ip), "%s", ip);
                curl_multi_remove_handle(m, q->easy);   /* msg is gone after this */
                q->state = PART_IDLE;
                if (cancel_requested || thread_exit || w.write_error || q->range_bad) continue;   /* aborts below */
                if (q->content_range_ok && q->got == q->len) {
                    if (q->buf) dl_flush(&w, q);        /* only the end of the file leaves part of a buffer */
                } else failed(*q);
            }
            publish(w.written_done);
            if (cancel_requested || thread_exit || w.write_error) { aborted = true; break; }
            for (int i = 0; i < nparts; i++)
                if (part[i].range_bad) { aborted = true; break; }
            if (aborted) break;
            if (ended) continue;                        /* an idle part may have a range to take */
            if (running) curl_multi_wait(m, nullptr, 0, 100, nullptr);
            else svcSleepThread(50ll * 1000 * 1000);    /* every part is waiting to ask again */
        }
    }

    bool all_ok = !aborted && init_ok && w.written_done == size;
    bool range_unsupported = false;
    for (int i = 0; i < nparts; i++) if (part[i].range_bad) range_unsupported = true;
    if (!init_ok) *out_rc = CURLE_OUT_OF_MEMORY;
    if (w.write_error) { *out_rc = CURLE_WRITE_ERROR; *out_http = 206; }

    for (int i = 0; i < nparts; i++)
        if (part[i].easy) curl_multi_remove_handle(m, part[i].easy);
    curl_multi_cleanup(m);
    for (int i = 0; i < nparts; i++) {
        if (part[i].easy) curl_easy_cleanup(part[i].easy);
        if (part[i].headers) curl_slist_free_all(part[i].headers);
    }

    /* Honour a failed close: bytes the card never committed are not a completed download. */
    dl_close(&w);
    free_pool();
    if (w.close_error) {
        all_ok = false;
        *out_rc = CURLE_WRITE_ERROR; *out_http = 206;
    }

    /* Aggregated timing for the route line: worst phase across parts, first ip. */
    t.parts = init_ok ? nparts : 0;
    t.buf_kb = init_ok ? pool_buf_kb : 0;
    t.open_ms = w.prealloc_ms;
    t.close_ms = w.close_ms;
    t.write_ms = w.write_ms;
    t.w_calls = w.calls;
    for (int i = 0; i < nparts; i++) {
        if (part[i].dns_ms  > t.dns_ms)  t.dns_ms  = part[i].dns_ms;
        if (part[i].ttfb_ms > t.ttfb_ms) t.ttfb_ms = part[i].ttfb_ms;
        if (part[i].conn_ms > t.conn_ms) t.conn_ms = part[i].conn_ms;
        if (part[i].tls_ms  > t.tls_ms)  t.tls_ms  = part[i].tls_ms;
        if (t.ip[0] == '\0' && part[i].ip[0]) snprintf(t.ip, sizeof t.ip, "%s", part[i].ip);
    }
    t.wall_ms = ms_since(wall_t0);

    if (cancel_requested || thread_exit) return MULTI_CANCELLED;
    if (range_unsupported)               return MULTI_RANGE_UNSUPPORTED;
    if (!all_ok)                         return MULTI_FAILED;
    *out_rc = CURLE_OK; *out_http = 206;
    return MULTI_OK;
}

/* ---- install pass ------------------------------------------------------ */

/* Read the finished temp file back before AM sees any of it: its length, each block against what was
 * received (blocks: a multi download), and the whole against the CRC-32 archive.org publishes. The log
 * line tells a wrong download from an install AM refuses for another reason; on a mismatch the block
 * CRCs follow, to be compared with the published file's. */
bool Updater::verify_temp(u64 size, const char *published, bool blocks, u32 *out_crc)
{
    u8 *chunk = (u8 *)malloc(INSTALL_CHUNK);
    FILE *f = fopen(g_host.temp_cia_path, "rb");
    const u64 t0 = now_ms();
    u64 at = 0;
    u32 crc = crc32_begin();
    int bad_blocks = 0;
    char b[192];
    while (chunk && f && !cancel_requested) {
        const size_t n = fread(chunk, 1, INSTALL_CHUNK, f);
        if (n == 0) break;
        crc = crc32_update(crc, chunk, n);
        for (size_t o = 0; blocks && g_dl.crc && o < n; o += g_dl.crc_block) {
            const size_t bn = n - o < g_dl.crc_block ? n - o : g_dl.crc_block;
            const u64 i = (at + o) / g_dl.crc_block;
            if (i < (u64)g_dl.nblocks && crc32_of(chunk + o, bn) == g_dl.crc[i]) continue;
            snprintf(b, sizeof b, "updater: SD block at %llu (%lu bytes) is not what was received\n",
                     (unsigned long long)(at + o), (unsigned long)bn);
            if (bad_blocks++ < 8) updater_host_log(b);
        }
        at += n;
    }
    if (f) fclose(f);
    free(chunk);
    if (cancel_requested) return false;
    crc = crc32_finish(crc);
    *out_crc = crc;
    u32 want = 0;
    const bool have = parse_hex32(published, &want);   /* only archive.org publishes one */
    const bool ok = f && chunk && at == size && bad_blocks == 0 && (!have || crc == want);
    snprintf(b, sizeof b, "updater: verify %s bytes=%llu/%llu crc32=%08lx published=%s bad_blocks=%d ms=%llu\n",
             ok ? "ok" : "FAILED", (unsigned long long)at, (unsigned long long)size, (unsigned long)crc,
             have ? published : "none", bad_blocks, (unsigned long long)ms_since(t0));
    updater_host_log(b);
    if (ok || !blocks || !g_dl.crc) return ok;
    snprintf(b, sizeof b, "updater: CRC-32 of each %lu byte block as received:\n", (unsigned long)g_dl.crc_block);
    updater_host_log(b);
    for (int i = 0; i < g_dl.nblocks; i += 16) {
        int n = snprintf(b, sizeof b, "updater: %4d", i);
        for (int j = i; j < i + 16 && j < g_dl.nblocks; j++)
            n += snprintf(b + n, sizeof b - (size_t)n, " %08lx", (unsigned long)g_dl.crc[j]);
        updater_host_log(b);
    }
    return false;
}

void Updater::do_install()
{
    UpdaterResult res = {};
    LightLock_Lock(&lock);
    res = result_;
    LightLock_Unlock(&lock);

    LightLock_Lock(&lock);
    progress_total = res.size;
    progress_done = 0;
    LightLock_Unlock(&lock);
    status_ = UpdaterStatus::Downloading;

    /* Free-space precheck against the known size (best effort). */
    if (res.size != 0 && !sd_has_room(res.size + (64u * 1024u * 1024u))) {
        LightLock_Lock(&lock);
        result_.error = UPDATER_ERR_NO_SPACE;
        snprintf(result_.error_text, sizeof(result_.error_text), "not enough free space");
        status_ = UpdaterStatus::Failed;
        LightLock_Unlock(&lock);
        return;
    }

    /* 1. Stream the CIA to the SD card (atomic: the title is untouched until
     *    the whole file is down). Redirects are the server's business --
     *    archive.org moves downloads between mirrors whenever it likes --
     *    so the mechanism accounts for them automatically: curl follows
     *    up to 10 hops of any 3xx, and if a route still dies (a mirror
     *    refusing, a TLS path the stack dislikes) the other known route
     *    is tried. Every refusal is logged with curl's own error text. */
    const char *routes[2] = { res.url, cfg_.archive_dl };
    bool downloaded = false;
    CURLcode last_rc = CURLE_FAILED_INIT;
    long last_code = 0;
    u64 written = 0;
    RouteTiming ok_t;   /* timings of the route that won, for the run summary */
    for (int attempt = 0; attempt < 2 && !downloaded; attempt++) {
        const char *url = routes[attempt];
        if (!url || !url[0]) continue;
        if (attempt > 0 && strcmp(url, routes[0]) == 0) break;
        remove(g_host.temp_cia_path);
        /* progress_done is NOT reset per route: during a download the percent only moves forward. */
        /* 11.2/11.3: with a known, big-enough artifact and connections>=2, try
         * the multi-connection range download on this route first. MULTI_NA
         * (not eligible / resources unavailable) and MULTI_RANGE_UNSUPPORTED
         * both fall through to the legacy single-stream path on this SAME
         * route; MULTI_FAILED moves to the next route like any dead route. */
        if (cfg_.connections >= 2 && res.size >= DL_MIN_MULTI) {
            RouteTiming mt;
            CURLcode mrc = CURLE_OK;
            long mhttp = 0;
            const MultiResult mr = download_multi(url, res.size, mt, &mrc, &mhttp);
            if (mr == MULTI_OK) {
                downloaded = true; written = res.size; ok_t = mt;
                last_rc = CURLE_OK; last_code = 206;
                char logbuf[320];
                snprintf(logbuf, sizeof logbuf,
                         "updater: route %d rc=0 http=206 bytes=%llu ms=%llu kbps=%llu wms=%llu open=%llu close=%llu dns=%lld conn=%lld tls=%lld ttfb=%lld ip=%s parts=%d wcalls=%d buf=%d retries=%d\n",
                         attempt, (unsigned long long)written, (unsigned long long)mt.wall_ms,
                         (unsigned long long)kbps_of(written, mt.wall_ms),
                         (unsigned long long)mt.write_ms, (unsigned long long)mt.open_ms,
                         (unsigned long long)mt.close_ms,
                         mt.dns_ms, mt.conn_ms, mt.tls_ms, mt.ttfb_ms, mt.ip[0] ? mt.ip : "-",
                         mt.parts, mt.w_calls, mt.buf_kb, mt.retries);
                updater_host_log(logbuf);
                break;
            }
            if (mr == MULTI_CANCELLED) break;   /* settled by the cancel check below the loop */
            if (cancel_requested || thread_exit) break;   /* a cancel never falls back */
            if (mr == MULTI_FAILED) {
                /* The route is not necessarily dead — only the multi attempt failed (a server that
                 * 500s or mis-slices one range can still serve the whole file). Fall back to the
                 * SAME route's single stream, carrying the real curl code/http so a final failure
                 * reports what actually happened. */
                last_rc = mrc; last_code = mhttp;
                {   char mb[96];
                    snprintf(mb, sizeof mb, "updater: multi failed rc=%d http=%ld, single stream on the same route\n",
                             (int)mrc, mhttp);
                    updater_host_log(mb);
                }
            } else if (mr == MULTI_RANGE_UNSUPPORTED) {
                updater_host_log("updater: route ignores ranges, single stream\n");
            }
            /* MULTI_NA (not eligible / resources unavailable — logged at the cause) falls through
             * too. Either way the temp file may hold partial range data: remove it. Progress is NOT
             * reset: the single stream publishes max(old, its own bytes), so the percent keeps
             * climbing from wherever the multi attempt got to. */
            remove(g_host.temp_cia_path);
        }
        char errbuf[CURL_ERROR_SIZE] = "";
        CURLcode rc = CURLE_FAILED_INIT;
        long code = 0;
        u64 got = 0;
        RouteTiming t;
        const u64 open_t0 = now_ms();
        FILE *tmp = fopen(g_host.temp_cia_path, "wb");
        t.open_ms = ms_since(open_t0);
        if (!tmp) {
            /* A multi attempt may have pre-sized the temp file with FSFILE_SetSize; a failed fopen
             * must not leave that hole on the card. */
            remove(g_host.temp_cia_path);
            LightLock_Lock(&lock);
            result_.error = UPDATER_ERR_INSTALL;
            snprintf(result_.error_text, sizeof(result_.error_text), "cannot open temp file");
            status_ = UpdaterStatus::Failed;
            LightLock_Unlock(&lock);
            return;
        }
        /* FileSink stages 64 KiB itself and fwrites whole buffers; stdio's own
         * buffering would copy those bytes a second time AND split them into
         * its small default chunks on the way to the FS service. Unbuffered:
         * every fwrite is one whole staged SD write. */
        setvbuf(tmp, nullptr, _IONBF, 0);
        CURL *curl = curl_easy_init();
        if (curl) {
            FileSink sink = { tmp, 0, &cancel_requested, &progress_done, &lock };
            struct curl_slist *headers = curl_slist_append(nullptr, g_host.user_agent_header);
            curl_easy_setopt(curl, CURLOPT_URL, url);
            curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
            curl_easy_setopt(curl, CURLOPT_SOCKOPTFUNCTION, updater_sockopt);
            curl_easy_setopt(curl, CURLOPT_BUFFERSIZE, 64L * 1024L);
            curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, file_write_cb);
            curl_easy_setopt(curl, CURLOPT_WRITEDATA, &sink);
            curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
            curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, cancel_xferinfo_cb);
            curl_easy_setopt(curl, CURLOPT_XFERINFODATA, (void *)&cancel_requested);
            apply_redirect_policy(curl, errbuf);
            curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, (long)cfg_.timeout_sec);
            curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1L);
            curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 30L);
            curl_easy_setopt(curl, CURLOPT_PROTOCOLS, (long)CURLPROTO_HTTPS);
            curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
            curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);
            curl_easy_setopt(curl, CURLOPT_CAINFO, cfg_.ca_path);
            curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
            if (g_share) curl_easy_setopt(curl, CURLOPT_SHARE, g_share);
            const u64 perf_t0 = now_ms();
            rc = curl_easy_perform(curl);
            if (rc == CURLE_OK && !sink.flush()) rc = CURLE_WRITE_ERROR;
            curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
            t.wall_ms  = ms_since(perf_t0);   /* includes the final sink flush */
            t.write_ms = sink.write_ms;
            collect_route_timing(curl, t);
            curl_slist_free_all(headers);
            curl_easy_cleanup(curl);
            got = sink.written;
        }
        const u64 close_t0 = now_ms();
        const int frc = fclose(tmp);   /* the buffered tail is only on the card once this succeeds */
        t.close_ms = ms_since(close_t0);
        if (frc != 0 && rc == CURLE_OK) {
            rc = CURLE_WRITE_ERROR;
            snprintf(errbuf, sizeof errbuf, "temp close failed");
        }
        last_rc = rc; last_code = code; written = got;
        /* 11.1 measurement: one line per route attempt, won or failed. wall ms
         * minus wms is receive + decrypt (the cipher runs inside curl) plus
         * curl/stdio overhead; dns/conn/tls/ttfb are curl's own phase marks. */
        {
            char logbuf[224];
            snprintf(logbuf, sizeof(logbuf),
                     "updater: route %d rc=%d http=%ld bytes=%llu ms=%llu kbps=%llu wms=%llu open=%llu close=%llu dns=%lld conn=%lld tls=%lld ttfb=%lld ip=%s\n",
                     attempt, (int)rc, code,
                     (unsigned long long)got, (unsigned long long)t.wall_ms,
                     (unsigned long long)kbps_of(got, t.wall_ms),
                     (unsigned long long)t.write_ms, (unsigned long long)t.open_ms,
                     (unsigned long long)t.close_ms,
                     t.dns_ms, t.conn_ms, t.tls_ms, t.ttfb_ms, t.ip[0] ? t.ip : "-");
            updater_host_log(logbuf);
        }
        if (rc == CURLE_OK && code == 200) { downloaded = true; ok_t = t; break; }
        {
            char logbuf[224];
            snprintf(logbuf, sizeof(logbuf),
                     "updater: download route %d failed rc=%d http=%ld err=%s\n",
                     attempt, (int)rc, code, errbuf[0] ? errbuf : "(none)");
            updater_host_log(logbuf);
        }
        if (cancel_requested) break;
    }

    if (cancel_requested) { remove(g_host.temp_cia_path); status_ = UpdaterStatus::Cancelled; return; }
    if (!downloaded) {
        remove(g_host.temp_cia_path);
        LightLock_Lock(&lock);
        /* Classify by the REAL curl failure, not by what is missing from the http code: a route that
         * 500s is HTTP, a refused connection is not a certificate problem, and a transfer that died
         * mid-body is an incomplete download. last_rc carries the multi attempt's real code too
         * (download_multi reports the first bad part), so a failed multi+fallback pair is honest. */
        UpdaterError err;
        if (last_code != 0 && last_code != 200)                err = UPDATER_ERR_HTTP;
        else switch (last_rc) {
            case CURLE_SSL_CONNECT_ERROR: case CURLE_SSL_CERTPROBLEM:
            case CURLE_SSL_CIPHER: case CURLE_SSL_CACERT_BADFILE:
            case CURLE_SSL_CACERT: case CURLE_USE_SSL_FAILED:
            case CURLE_SSL_ISSUER_ERROR:                       err = UPDATER_ERR_TLS; break;
            case CURLE_COULDNT_RESOLVE_PROXY:
            case CURLE_COULDNT_RESOLVE_HOST:                   err = UPDATER_ERR_DNS; break;
            case CURLE_COULDNT_CONNECT: case CURLE_FAILED_INIT: err = UPDATER_ERR_NO_NETWORK; break;
            case CURLE_OPERATION_TIMEDOUT: case CURLE_RECV_ERROR:
            case CURLE_PARTIAL_FILE:                           err = UPDATER_ERR_SHORT_READ; break;
            /* a refused write callback is the SD refusing (full card / FS fault), not a certificate;
             * ABORTED_BY_CALLBACK is only reachable here through the write-error abort (a player
             * cancel is settled above); curl init/memory failures are space/network, never TLS. */
            case CURLE_WRITE_ERROR: case CURLE_ABORTED_BY_CALLBACK:
            case CURLE_OUT_OF_MEMORY:                          err = UPDATER_ERR_NO_SPACE; break;
            default:                                           err = UPDATER_ERR_TLS; break;
        }
        result_.error = err;
        snprintf(result_.error_text, sizeof(result_.error_text), "download failed");
        status_ = UpdaterStatus::Failed;
        LightLock_Unlock(&lock);
        return;
    }
    if (res.size != 0 && written != res.size) {
        remove(g_host.temp_cia_path);
        LightLock_Lock(&lock);
        result_.error = UPDATER_ERR_SHORT_READ;
        snprintf(result_.error_text, sizeof(result_.error_text), "incomplete download");
        status_ = UpdaterStatus::Failed;
        LightLock_Unlock(&lock);
        return;
    }

    u32 file_crc = 0;
    if (!verify_temp(written, res.crc32, ok_t.parts >= 2, &file_crc)) {
        remove(g_host.temp_cia_path);
        if (cancel_requested) { status_ = UpdaterStatus::Cancelled; return; }
        LightLock_Lock(&lock);
        result_.error = UPDATER_ERR_SHORT_READ;
        snprintf(result_.error_text, sizeof(result_.error_text), "download is damaged");
        status_ = UpdaterStatus::Failed;
        LightLock_Unlock(&lock);
        return;
    }

    /* Which title are we, and where does it live? Needed both for the required-
     * space query and for the in-place overwrite target. */
    u64 tid = running_title_id();
    FS_MediaType media = running_title_media(tid);

    /* 2. Required-space check on the downloaded CIA (named API). Gate only when
     * both the requirement and the free space are known; otherwise proceed and
     * let AM_FinishCiaInstall fail (it reports its own error) rather than block
     * a real update on statvfs being unable to report free space. */
    Handle ciaFile = 0;
    if (R_SUCCEEDED(open_sd_file_handle(g_host.temp_cia_path, FS_OPEN_READ, &ciaFile))) {
        u64 required = 0;
        if (R_SUCCEEDED(AM_GetCiaRequiredSpace(&required, media, ciaFile))) {
            u64 free_bytes = sd_free_bytes();
            {
                char logbuf[128];
                snprintf(logbuf, sizeof(logbuf),
                         "updater: CIA requires %llu bytes on media %d (%llu free)\n",
                         (unsigned long long)required, (int)media,
                         (unsigned long long)free_bytes);
                updater_host_log(logbuf);
            }
            if (required != 0 && free_bytes != 0 && free_bytes < required) {
                FSFILE_Close(ciaFile);
                remove(g_host.temp_cia_path);
                LightLock_Lock(&lock);
                result_.error = UPDATER_ERR_NO_SPACE;
                snprintf(result_.error_text, sizeof(result_.error_text), "not enough free space");
                status_ = UpdaterStatus::Failed;
                LightLock_Unlock(&lock);
                return;
            }
        }
        FSFILE_Close(ciaFile);
    }

    /* 3. Install IN PLACE over the running title. FBI's recipe (3dsDL
     * installer.cpp, proven): never remove the installed copy first,
     * plain AM_StartCiaInstall (not the Overwrite variant, which is
     * the system updater's and refused here), and create the SD title
     * database first if AM says there is none. */
    {
        bool dbAvailable = true;
        if (media == MEDIATYPE_SD &&
            R_SUCCEEDED(AM_QueryAvailableExternalTitleDatabase(&dbAvailable)) && !dbAvailable) {
            AM_InitializeExternalTitleDatabase(false);
        }
    }
    status_ = UpdaterStatus::Installing;
    Handle installHandle = 0;
    Result r = AM_StartCiaInstall(media, &installHandle);
    if (R_FAILED(r)) {
        { char b[96]; snprintf(b, sizeof(b), "updater: StartCiaInstall failed r=0x%08lX media=%d\n", (unsigned long)r, (int)media); updater_host_log(b); }
        remove(g_host.temp_cia_path);
        LightLock_Lock(&lock);
        result_.error = UPDATER_ERR_INSTALL;
        snprintf(result_.error_text, sizeof(result_.error_text), "overwrite install failed");
        status_ = UpdaterStatus::Failed;
        LightLock_Unlock(&lock);
        return;
    }

    FILE *tmp = fopen(g_host.temp_cia_path, "rb");
    if (!tmp) {
        AM_CancelCIAInstall(installHandle);
        remove(g_host.temp_cia_path);
        LightLock_Lock(&lock);
        result_.error = UPDATER_ERR_INSTALL; status_ = UpdaterStatus::Failed;
        LightLock_Unlock(&lock);
        return;
    }

    u8 *chunk = (u8 *)malloc(INSTALL_CHUNK);
    u64 offset = 0;
    bool io_ok = chunk != nullptr;
    bool already_installed = false;
    /* 11.1 measurement: split the install into reading the temp file back
     * (SD read) and FSFILE_Write into AM. Integer ms, cold path. */
    const u64 inst_t0 = now_ms();
    u64 read_ms = 0, am_ms = 0;
    size_t n = 0;
    u32 crc = crc32_begin();
    while (io_ok) {
        const u64 rt = now_ms();
        n = fread(chunk, 1, INSTALL_CHUNK, tmp);
        read_ms += ms_since(rt);
        if (n == 0) break;
        if (cancel_requested) { io_ok = false; break; }
        crc = crc32_update(crc, chunk, n);
        /* AM must not get the last chunk of anything but the verified file. */
        if (offset + n > written || (offset + n == written && crc32_finish(crc) != file_crc)) {
            updater_host_log("updater: the card read back differently for the install, refused\n");
            io_ok = false; break;
        }
        u32 taken = 0;
        const u64 wt = now_ms();
        Result wr = FSFILE_Write(installHandle, &taken, offset, chunk, (u32)n, 0);
        am_ms += ms_since(wt);
        if (R_FAILED(wr) || taken != n) {
            char b[128];
            already_installed = (wr == AM_ALREADY_EXISTS);
            if (already_installed) {
                snprintf(b, sizeof(b), "updater: install already exists at %llu/%llu\n",
                         (unsigned long long)offset, (unsigned long long)n);
            } else {
                snprintf(b, sizeof(b), "updater: install write failed r=0x%08lX at %llu/%llu\n",
                         (unsigned long)wr, (unsigned long long)offset, (unsigned long long)n);
            }
            updater_host_log(b);
            io_ok = false; break;
        }
        offset += n;
        LightLock_Lock(&lock); progress_done = offset; LightLock_Unlock(&lock);
    }
    free(chunk);
    if (io_ok && offset != written) {   /* a read error ends the loop like the end of the file does */
        updater_host_log("updater: the card stopped reading before the end of the file, refused\n");
        io_ok = false;
    }
    if (fclose(tmp) != 0) {
        /* read-side close: every byte was already handed to AM, so this must not override the
         * install result — but it is not silent either; the temp is removed by every path below. */
        updater_host_log("updater: install read-close failed (bytes already with AM)\n");
    }
    const u64 install_ms = ms_since(inst_t0);
    {
        char b[160];
        snprintf(b, sizeof(b), "updater: install bytes=%llu ms=%llu read_ms=%llu am_ms=%llu\n",
                 (unsigned long long)offset, (unsigned long long)install_ms,
                 (unsigned long long)read_ms, (unsigned long long)am_ms);
        updater_host_log(b);
    }
    /* 11.1 per-run summary: the winning route's download numbers plus the
     * install. write_ms is the download's SD fwrite share; am_ms is the
     * install's AM write. */
    {
        char b[320];
        snprintf(b, sizeof(b),
                 "updater: stats bytes=%llu ms=%llu kbps=%llu write_ms=%llu conn=%lld tls=%lld ttfb=%lld ip=%s http=%ld install_ms=%llu read_ms=%llu am_ms=%llu parts=%d buf=%d\n",
                 (unsigned long long)written, (unsigned long long)ok_t.wall_ms,
                 (unsigned long long)kbps_of(written, ok_t.wall_ms),
                 (unsigned long long)ok_t.write_ms, ok_t.conn_ms, ok_t.tls_ms, ok_t.ttfb_ms,
                 ok_t.ip[0] ? ok_t.ip : "-", last_code,
                 (unsigned long long)install_ms, (unsigned long long)read_ms, (unsigned long long)am_ms,
                 ok_t.parts, ok_t.buf_kb);
        updater_host_log(b);
    }

    if (cancel_requested || !io_ok) {
        AM_CancelCIAInstall(installHandle);   /* atomic: no pending title left */
        remove(g_host.temp_cia_path);
        if (cancel_requested) {
            status_ = UpdaterStatus::Cancelled;
        } else if (already_installed) {
            record_installed_artifact(res.size, res.mtime);
            LightLock_Lock(&lock);
            result_.error = UPDATER_ERR_NONE;
            result_.error_text[0] = '\0';
            status_ = UpdaterStatus::UpToDate;
            LightLock_Unlock(&lock);
        } else {
            LightLock_Lock(&lock);
            result_.error = UPDATER_ERR_INSTALL;
            snprintf(result_.error_text, sizeof(result_.error_text), "install write failed");
            status_ = UpdaterStatus::Failed;
            LightLock_Unlock(&lock);
        }
        return;
    }

    r = AM_FinishCiaInstall(installHandle);   /* commits the overwrite */
    if (R_FAILED(r)) { char b[96]; snprintf(b, sizeof(b), "updater: FinishCiaInstall failed r=0x%08lX\n", (unsigned long)r); updater_host_log(b); }
    remove(g_host.temp_cia_path);

    if (R_FAILED(r)) {
        LightLock_Lock(&lock);
        result_.error = UPDATER_ERR_INSTALL;
        snprintf(result_.error_text, sizeof(result_.error_text), "commit failed");
        status_ = UpdaterStatus::Failed;
        LightLock_Unlock(&lock);
        return;
    }

    /* Record the installed artifact identity so future archive.org checks have
     * a baseline (see updater_policy::decide_archive). */
    record_installed_artifact(res.size, res.mtime);

    status_ = UpdaterStatus::ReadyToRelaunch;
}

/* ---- relaunch (UNVERIFIED on hardware) --------------------------------- */

void Updater::relaunch()
{
    /* The proven self-update exit (3dsDL software_update.cpp, FBI's
     * case): set APT's chainloader to this title, then let the game
     * quit NORMALLY -- closing starts the version just put in place.
     * (The previous NS_RebootToTitle/LaunchTitle+Terminate approach
     * was never proven on hardware.) The caller must quit the game
     * after this returns; see updater.h. */
    aptSetChainloaderToSelf();
}

Updater g_updater;

} // namespace

#ifdef __3DS__
/* ---- poll() stepped OUTSIDE the soc service (3dsDL's socket_wait.cpp) -------
 * libctru's poll blocks INSIDE the soc service: while curl waits there, the soc
 * worker is parked with it. curl_multi_wait lands in that wait once per poll.
 * This wrap moves the sleeping to the CALLING thread: poll(0) asks the service,
 * svcSleepThread sleeps here — 1 ms for the first 5 ms of a wait, 5 ms until
 * 50 ms, 20 ms after (3dsDL's measured ladder: quick while a transfer starts,
 * cheap once it settles). A timed wait with no fds sleeps here outright: libctru
 * answers those with EINVAL and curl then spins. It only becomes active when
 * the host links -Wl,--wrap=poll (Turok's Makefile.3ds does whenever the
 * updater is compiled in; the flag is also what resolves __real_poll, so a host
 * compiling this library MUST pass it — see the submodule README). No recursion:
 * the wrap calls __real_poll, never poll. Integer ms only — this runs on the
 * worker, so it stays R4/R11-clean by construction (no float, no runtime divide). */
extern "C" int __real_poll(struct pollfd *fds, nfds_t nfds, int timeout_ms);
extern "C" int __wrap_poll(struct pollfd *fds, nfds_t nfds, int timeout_ms)
{
    if (nfds == 0 && timeout_ms > 0) {          /* curl's no-socket sleep */
        svcSleepThread((s64)timeout_ms * 1000 * 1000);
        return 0;
    }
    if (nfds == 0 || timeout_ms == 0) return __real_poll(fds, nfds, timeout_ms);
    const u64 start = osGetTime();
    for (;;) {
        const int ready = __real_poll(fds, nfds, 0);
        if (ready != 0) return ready;          /* >0 ready, <0 error: hand it straight back */
        u64 now = osGetTime();
        const u64 waited = now > start ? now - start : 0;
        if (timeout_ms > 0 && waited >= (u64)timeout_ms) return 0;
        u64 step = waited < 5 ? 1 : (waited < 50 ? 5 : 20);
        if (timeout_ms > 0 && step > (u64)timeout_ms - waited) step = (u64)timeout_ms - waited;
        if (step == 0) return 0;
        svcSleepThread((s64)step * 1000 * 1000);
    }
}
#endif /* __3DS__ */

/* ---- public API (updater.h) -------------------------------------------- */

bool updater_init(const UpdaterHostInfo *host)
{
    /* No host identity means no paths and no endpoints, so there is nothing
     * sensible to do — refuse instead of guessing another title's layout. */
    if (!host || !host->cfg_dir || !host->cfg_path || !host->ca_path ||
        !host->temp_cia_path || !host->archive_meta_url || !host->archive_dl_url ||
        !host->archive_artifact_name || !host->github_url || !host->user_agent_header) {
        updater_host_log("updater: init without a complete UpdaterHostInfo — disabled\n");
        return false;
    }
    g_host = *host;
    return g_updater.init();
}
void updater_shutdown(void) { g_updater.shutdown(); }
void updater_start_check(void) { g_updater.start_check(); }
UpdaterStatus updater_status(void) { g_updater.follow_sleep(); return g_updater.status(); }
void updater_get_result(UpdaterResult *out) { g_updater.get_result(out); }
void updater_start_install(void) { g_updater.start_install(); }
void updater_cancel(void) { g_updater.cancel(); }
void updater_relaunch(void) { g_updater.relaunch(); }
void updater_get_progress(u64 *done, u64 *total) { g_updater.get_progress(done, total); }
int  updater_check_enabled(void) { return g_updater.check_enabled(); }
void updater_set_enabled(int enabled) { g_updater.set_enabled(enabled); }

#endif /* THREEDS_UPDATER */
