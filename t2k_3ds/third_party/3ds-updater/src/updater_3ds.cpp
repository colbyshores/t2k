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

#include <stdio.h>
#include <stdlib.h>
#include <malloc.h>
#include <string.h>
#include <stdint.h>
#include <sys/statvfs.h>
#include <sys/stat.h>

#include "3ds_updater/updater.h"
#include "3ds_updater/updater_ca.h"
#include "3ds_updater/updater_host.h"

namespace {

/* ---- configuration / endpoints ---------------------------------------- */

/* Everything host-specific arrives through updater_init()'s UpdaterHostInfo.
 * These are the library's working copies, filled once at init before any use;
 * the library holds no paths, endpoints or artifact names of its own. */
UpdaterHostInfo g_host = {};


/* Worker sizing. The TLS handshake (mbedtls X.509 + record layer) is the stack
 * hog; 128 KiB is a conservative guess that MUST be confirmed on device — a
 * worker stack overflow is silent corruption in the network path. The network
 * context buffer is libctru's documented 1 MiB arena (the socInit example's
 * 0x100000): 4 MiB left the 64 MiB application heap with less than the 128 KiB
 * worker stack, so threadCreate() failed and the updater never came up (seen on
 * device: "updater: threadCreate failed"). One HTTPS connection with 48 KiB
 * SO_RCVBUF/SO_SNDBUF needs far less than 1 MiB. */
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

/* ---- updater config (key=value, tolerant, forwards-compatible) --------- */

struct UpdaterCfg {
    int   checked;                 /* opt-in master switch (default 0) */
    int   timeout_sec;             /* per-source network bound */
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

/* ---- version helpers --------------------------------------------------- */

/* Parse "v1.18.3" / "1.18.3" into a triple. Missing fields are 0. Returns
 * false only if nothing numeric was found. */
bool parse_version(const char *s, int out[3])
{
    out[0] = out[1] = out[2] = 0;
    while (*s == 'v' || *s == 'V' || *s == ' ' || *s == '\t') s++;
    int field = 0;
    while (*s && field < 3) {
        if (*s >= '0' && *s <= '9') {
            int acc = 0;
            while (*s >= '0' && *s <= '9') { acc = acc * 10 + (*s - '0'); s++; }
            out[field++] = acc;
            if (*s == '.') s++;
        } else {
            s++;
        }
    }
    return (out[0] != 0 || out[1] != 0 || out[2] != 0);
}

/* >0 if a>b, 0 if equal, <0 if a<b (component-wise). */
int compare_version(const int a[3], const int b[3])
{
    for (int i = 0; i < 3; i++)
        if (a[i] != b[i]) return a[i] - b[i];
    return 0;
}

void local_version(int out[3])
{
    /* The host owns its version scheme; the library never reads its macros. */
    updater_host_local_version(out);
}

/* ---- minimal hand-rolled JSON field extraction ------------------------- *
 * No templates, no exceptions, no std::function (audit_c_with_classes is
 * zero-tolerance). These are deliberately small and conservative: they find a
 * "key":"value" pair in a flat object, and the brace span of the object that
 * contains a given substring. They are not a general JSON parser. */

/* Find the value of "key" as a string. Returns true and fills out on the first
 * match after `from`. */
bool json_string(const char *json, const char *key, char *out, size_t outlen, const char **after)
{
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(json, pat);
    while (p) {
        p += strlen(pat);
        while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
        if (*p == ':') {
            p++;
            while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
            if (*p == '"') {
                p++;
                size_t i = 0;
                while (*p && *p != '"' && i + 1 < outlen) {
                    if (*p == '\\' && p[1]) p++;   /* skip one escape char */
                    out[i++] = *p++;
                }
                out[i] = '\0';
                if (after) *after = p;
                return true;
            }
            return false;   /* key present but not a string */
        }
        p = strstr(p, pat);
    }
    return false;
}

/* Locate the object (brace span) that contains `needle`. Sets [begin,end) to
 * the span (inclusive of the braces) and returns true. */
bool json_object_containing(const char *json, const char *needle, const char **begin, const char **end)
{
    const char *hit = strstr(json, needle);
    if (!hit) return false;
    /* scan back to the nearest '{' */
    const char *b = hit;
    while (b > json && *b != '{') b--;
    if (*b != '{') return false;
    /* scan forward to the matching '}' */
    int depth = 0;
    const char *p = b;
    while (*p) {
        if (*p == '{') depth++;
        else if (*p == '}') { depth--; if (depth == 0) { *begin = b; *end = p + 1; return true; } }
        p++;
    }
    return false;
}

/* Locate the object that is the VALUE of a key: find "key", then the first '{'
 * after it, then its matching '}'. archive.org's metadata is a dict keyed by
 * filename ("files": { "x.cia": { ...meta... } }), so the per-file object is the
 * one that STARTS after the filename key — scanning back from the key would land
 * on the enclosing "files" object and read the wrong file's fields. */
bool json_object_after_key(const char *json, const char *key, const char **begin, const char **end)
{
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *hit = strstr(json, pat);
    if (!hit) return false;
    const char *b = strchr(hit + strlen(pat), '{');
    if (!b) return false;
    int depth = 0;
    const char *p = b;
    while (*p) {
        if (*p == '{') depth++;
        else if (*p == '}') { depth--; if (depth == 0) { *begin = b; *end = p + 1; return true; } }
        p++;
    }
    return false;
}

/* Locate, in a JSON list of flat objects (archive.org's "files":
 * [ {"name":"x", ...}, ... ]), the object whose "name" is exactly
 * `name`. json_object_after_key cannot do this: it assumes a dict
 * keyed by filename, so against the real format it returns the NEXT
 * file's object — or nothing when the artifact is last, which is the
 * usual case. Scans the value of each "name": key and brackets the
 * enclosing object. */
bool json_named_object(const char *json, const char *name, const char **begin, const char **end)
{
    const char *p = json;
    while (p) {
        char value[128] = "";
        const char *after = nullptr;
        const char *hit = strstr(p, "\"name\"");
        if (!hit) return false;
        if (!json_string(hit, "name", value, sizeof(value), &after)) return false;
        if (strcmp(value, name) == 0) {
            /* the enclosing '{' is the nearest one before the key */
            const char *b = hit;
            while (b > json && *b != '{') b--;
            if (*b != '{') return false;
            int depth = 0;
            const char *q = b;
            while (*q) {
                if (*q == '{') depth++;
                else if (*q == '}') { depth--; if (depth == 0) { *begin = b; *end = q + 1; return true; } }
                q++;
            }
            return false;
        }
        p = after ? after : hit + 6;
    }
    return false;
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

/* Streams straight to the SD temp file. Aborts (returns != requested) if the
 * player cancels, the worker is exiting, or a write fails. */
struct FileSink {
    FILE  *file;
    u64    written;
    volatile bool *abort_flag;
    volatile u64 *progress;   /* mirrors written for get_progress readers */
    /* Staging: curl hands over <=16K chunks; flushing 64K at a time
     * quarters the fwrite calls into the SD layer (FBI PR #4's shape). */
    char   stage[64 * 1024];
    size_t staged = 0;
    bool flush()
    {
        if (staged == 0) return true;
        size_t n = fwrite(stage, 1, staged, file);
        if (n != staged) return false;
        staged = 0;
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
    if (s->progress) *s->progress = s->written;
    return want;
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
    bool select_update_candidate(UpdaterResult *res);   /* the failover policy */
    bool archive_artifact_is_newer(u64 size, u64 mtime);
    bool write_ca_bundle();
    bool sd_has_room(u64 bytes);

    bool          initialized = false;
    bool          curl_ready = false;
    bool          soc_ready = false;
    bool          am_ready = false;
    u32          *soc_buffer = nullptr;

    UpdaterCfg    cfg_;

    Thread        thread = nullptr;
    LightLock     lock = 0;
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

    soc_buffer = (u32 *)memalign(0x1000, SOC_BUFFER_SIZE);
    if (!soc_buffer || socInit(soc_buffer, SOC_BUFFER_SIZE) != 0) {
        updater_host_log("updater: socInit failed (no wifi?), update checking disabled\n");
        if (soc_buffer) { free(soc_buffer); soc_buffer = nullptr; }
        curl_global_cleanup(); curl_ready = false;
        initialized = true;
        return true;
    }
    soc_ready = true;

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
            socExit(); soc_ready = false;
            free(soc_buffer); soc_buffer = nullptr;
            curl_global_cleanup(); curl_ready = false;
            initialized = true;
            return true;   /* inert, not a boot failure */
        }
        am_ready = true;
    }

    LightLock_Init(&lock);
    thread_exit = false;
    thread = threadCreate(thread_entry, this, WORKER_STACK_SIZE, 0x28, -2, false);
    if (!thread) {
        char b[128];
        snprintf(b, sizeof(b),
                 "updater: threadCreate failed (app free %lu KB)\n",
                 (unsigned long)(osGetMemRegionFree(MEMREGION_APPLICATION) / 1024));
        updater_host_log(b);
        if (am_ready) { amExit(); am_ready = false; }
        socExit(); soc_ready = false;
        free(soc_buffer); soc_buffer = nullptr;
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
    if (am_ready) { amExit(); am_ready = false; }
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
    install_requested = true;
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
    if (done)  *done  = progress_done;
    if (total) *total = progress_total;
}

void Updater::set_enabled(int on)
{
    cfg_.checked = on ? 1 : 0;
    cfg_save(&cfg_);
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

/* ---- archive.org artifact newer-than-local policy ---------------------- *
 * This is THE policy point. archive.org has no version tag, so its artifact is
 * compared by identity (size, then mtime) against the artifact this install was
 * built from (recorded in updater.cfg on install). With no recorded baseline we
 * cannot prove "newer", so we do NOT prompt (avoids a prompt on every boot).
 *
 * To flip the whole updater to "newest across sources", change
 * select_update_candidate() below to query both sources and pick the newest —
 * that is the one-line-ish change the owner asked to keep isolated. */
bool Updater::archive_artifact_is_newer(u64 size, u64 mtime)
{
    if (cfg_.installed_size == 0) return false;          /* no baseline -> stay quiet */
    if (size != cfg_.installed_size) return true;        /* different artifact */
    if (mtime != 0 && mtime > cfg_.installed_mtime) return true;
    return false;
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

                /* Baseline bootstrap. archive.org carries no version tag, so
                 * "is it newer" is an identity test against the artifact this
                 * install was built from (recorded on install). With no baseline
                 * yet we cannot prove newer, so we record the artifact we can
                 * see as the baseline and stay quiet — this makes the primary
                 * path self-consistent (a later maintainer upload differs in
                 * size/mtime and then prompts) without ever offering a blind
                 * 284 MB re-download on first boot. Limitation, inherent to
                 * archive.org having no version: a player already behind the
                 * current archive.org build is not prompted until it changes.
                 * To instead offer the artifact on first run, return true here
                 * (the one-line policy change the owner asked to keep isolated). */
                if (cfg_.installed_size == 0 && size != 0) {
                    cfg_.installed_size = size;
                    cfg_.installed_mtime = mtime;
                    cfg_save(&cfg_);
                    free(ab.data);
                    return false;
                }

                if (archive_artifact_is_newer(size, mtime)) {
                    res->source = UpdaterSource::ArchiveOrg;
                    /* Go straight at the item's own server (the metadata's
                     * d1 + dir): the /download/ endpoint answers with a
                     * redirect to exactly this host, and every redirect
                     * hop is another chance for the handheld stack to
                     * fail (301/302 handling, a second TLS handshake).
                     * No redirect, no hop. The configured URL stays the
                     * fallback when the fields are absent. */
                    char server[96] = "", dir[128] = "";
                    json_string(ab.data, "d1", server, sizeof(server), nullptr);
                    json_string(ab.data, "dir", dir, sizeof(dir), nullptr);
                    if (server[0] && dir[0]) {
                        snprintf(res->url, sizeof(res->url), "https://%s%s/%s",
                                 server, dir, g_host.archive_artifact_name);
                    } else {
                        snprintf(res->url, sizeof(res->url), "%s", cfg_.archive_dl);
                    }
                    res->size = size;
                    res->mtime = mtime;
                    snprintf(res->crc32, sizeof(res->crc32), "%s", crc);
                    /* no tag: remote triple mirrors local (comparison was identity) */
                    res->remote[0] = local[0]; res->remote[1] = local[1]; res->remote[2] = local[2];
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

/* ---- install pass ------------------------------------------------------ */

void Updater::do_install()
{
    UpdaterResult res = {};
    LightLock_Lock(&lock);
    res = result_;
    LightLock_Unlock(&lock);

    progress_total = res.size;
    progress_done = 0;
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
    for (int attempt = 0; attempt < 2 && !downloaded; attempt++) {
        const char *url = routes[attempt];
        if (!url || !url[0]) continue;
        if (attempt > 0 && strcmp(url, routes[0]) == 0) break;
        remove(g_host.temp_cia_path);
        progress_done = 0;
        char errbuf[CURL_ERROR_SIZE] = "";
        CURLcode rc = CURLE_FAILED_INIT;
        long code = 0;
        u64 got = 0;
        FILE *tmp = fopen(g_host.temp_cia_path, "wb");
        if (!tmp) {
            LightLock_Lock(&lock);
            result_.error = UPDATER_ERR_INSTALL;
            snprintf(result_.error_text, sizeof(result_.error_text), "cannot open temp file");
            status_ = UpdaterStatus::Failed;
            LightLock_Unlock(&lock);
            return;
        }
        CURL *curl = curl_easy_init();
        if (curl) {
            FileSink sink = { tmp, 0, &cancel_requested, &progress_done };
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
            rc = curl_easy_perform(curl);
            if (rc == CURLE_OK && !sink.flush()) rc = CURLE_WRITE_ERROR;
            curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
            curl_slist_free_all(headers);
            curl_easy_cleanup(curl);
            got = sink.written;
        }
        fclose(tmp);
        last_rc = rc; last_code = code; written = got;
        if (rc == CURLE_OK && code == 200) { downloaded = true; break; }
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
        result_.error = (last_code != 0 && last_code != 200) ? UPDATER_ERR_HTTP : UPDATER_ERR_TLS;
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
    size_t n;
    while (io_ok && (n = fread(chunk, 1, INSTALL_CHUNK, tmp)) > 0) {
        if (cancel_requested) { io_ok = false; break; }
        u32 written = 0;
        Result wr = FSFILE_Write(installHandle, &written, offset, chunk, (u32)n, 0);
        if (R_FAILED(wr) || written != n) {
            char b[128];
            snprintf(b, sizeof(b), "updater: install write failed r=0x%08lX at %llu/%llu\n",
                     (unsigned long)wr, (unsigned long long)offset, (unsigned long long)n);
            updater_host_log(b);
            io_ok = false; break;
        }
        offset += n;
        progress_done = offset;
    }
    free(chunk);
    fclose(tmp);

    if (cancel_requested || !io_ok) {
        AM_CancelCIAInstall(installHandle);   /* atomic: no pending title left */
        remove(g_host.temp_cia_path);
        status_ = cancel_requested ? UpdaterStatus::Cancelled : UpdaterStatus::Failed;
        if (!cancel_requested) {
            LightLock_Lock(&lock);
            result_.error = UPDATER_ERR_INSTALL;
            snprintf(result_.error_text, sizeof(result_.error_text), "install write failed");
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
     * a baseline (see archive_artifact_is_newer). */
    cfg_.installed_size = res.size;
    cfg_.installed_mtime = res.mtime;
    cfg_save(&cfg_);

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
UpdaterStatus updater_status(void) { return g_updater.status(); }
void updater_get_result(UpdaterResult *out) { g_updater.get_result(out); }
void updater_start_install(void) { g_updater.start_install(); }
void updater_cancel(void) { g_updater.cancel(); }
void updater_relaunch(void) { g_updater.relaunch(); }
void updater_get_progress(u64 *done, u64 *total) { g_updater.get_progress(done, total); }
int  updater_check_enabled(void) { return g_updater.check_enabled(); }
void updater_set_enabled(int enabled) { g_updater.set_enabled(enabled); }

#endif /* THREEDS_UPDATER */
