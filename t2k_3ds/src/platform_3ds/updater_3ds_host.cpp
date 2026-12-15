// ============================================================================
// updater_3ds_host.cpp -- see updater_3ds_host.h.
//
// The host seam the vendored library asks for (UpdaterHostInfo + the three
// hooks), T2K's release endpoints, and the thin wrapper the 3DS front end
// calls. Everything but the hooks is behind THREEDS_UPDATER, exactly as the
// library itself is: without the portlibs the game links this file and gets
// an inert updater.
// ============================================================================

#include "updater_3ds_host.h"

#include <cstdio>
#include <cstring>

#include "t2k_version.h"

#ifdef THREEDS_UPDATER
#include "3ds_updater/updater.h"
#endif

// VFPU setup (R1): FPSCR is per-thread, so the updater's worker needs its own
// FZ|DN. The worker runs float maths inside libcurl/mbedtls, and a denormal
// there traps to support code on the VFP11. Infallible by construction
// (OR-ing the bits in) and independent of what libctru already did for the
// thread it created.
static inline void vfp_thread_fz_dn() {
    unsigned fpscr;
    __asm__ volatile ("vmrs %0, fpscr" : "=r"(fpscr));
    fpscr |= (1u << 24) | (1u << 25);  // FZ | DN
    __asm__ volatile ("vmsr fpscr, %0" :: "r"(fpscr));
}

// ---- the library's host hooks ---------------------------------------------

void updater_host_thread_init(void) {
    // AGENTS.md R1: the worker touches floats (curl/mbedtls); its FPSCR is
    // its own, established here as the FIRST line of that thread.
    vfp_thread_fz_dn();
}

void updater_host_log(const char* msg) {
    if (!msg) return;
    std::printf("[updater] %s\n", msg);
    // The hardware log: the updater's failure reasons are short and the
    // screen only ever shows "UPDATE FAILED", so the detail has to survive
    // the reboot that follows it.
    FILE* f = std::fopen("sdmc:/3ds/t2k/updater.log", "a");
    if (!f) return;
    std::fprintf(f, "%s", msg);
    if (msg[0] == '\0' || msg[std::strlen(msg) - 1] != '\n') std::fprintf(f, "\n");
    std::fclose(f);
}

void updater_host_local_version(int out[3]) {
    // The version triple moves with t2k_3ds/cia/VERSION, which is also what
    // makerom stamps into the CIA's title version (the generated header). The
    // two must agree: AM refuses an install whose title version is not newer
    // than the installed one, and the GitHub fallback compares this triple
    // against the release tag.
    out[0] = T2K_VERSION_MAJOR;
    out[1] = T2K_VERSION_MINOR;
    out[2] = T2K_VERSION_MICRO;
}

namespace ts {
namespace updater3ds {

namespace {

#ifdef THREEDS_UPDATER
bool g_up = false;
// Set when the player takes an offered update: the library flips its status
// to Downloading only on its worker's next poll (25 ms), so busy() counts
// the request itself, closing that window for the menu's lock.
bool g_installAsked = false;
char g_versionText[24] = "";

// T2K's release endpoints. archive.org is PRIMARY (the item carries the
// published CIA); GitHub is the FALLBACK, consulted only when archive.org
// cannot answer. One source supplies both the version and the download URL.
const UpdaterHostInfo kHostInfo = {
    "sdmc:/3ds/t2k",                                 // cfg_dir
    "sdmc:/3ds/t2k/updater.cfg",                     // cfg_path
    "sdmc:/3ds/t2k/updater_ca.pem",                  // ca_path
    "sdmc:/3ds/t2k/update_tmp.cia",                  // temp_cia_path
    "https://archive.org/metadata/t2k-3ds",          // archive_meta_url
    "https://archive.org/download/t2k-3ds/t2k.cia",  // archive_dl_url
    "t2k.cia",                                       // archive_artifact_name
    "https://api.github.com/repos/colbyshores/t2k/releases/latest", // github_url
    "User-Agent: T2K-3DS-Updater/1.0 (Nintendo 3DS)",              // user_agent_header
};

// The seeded config, written once before the library reads it: the card
// always has a readable updater.cfg naming the endpoints. An existing file
// is the player's and is never rewritten here.
void seedDefaultConfig() {
    FILE* probe = std::fopen(kHostInfo.cfg_path, "rb");
    if (probe) {
        std::fclose(probe);
        return;
    }
    FILE* cfg = std::fopen(kHostInfo.cfg_path, "wb");
    if (!cfg) return;
    static const char kDefault[] =
        "# T2K updater settings (seeded on first boot; edit by hand)\n"
        "# checked=1 opts in to update checking on boot.\n"
        "checked=1\n"
        "timeout_sec=30\n"
        "# archive.org is primary; GitHub only when it cannot answer.\n"
        "archive_url=https://archive.org/metadata/t2k-3ds\n"
        "archive_download_url=https://archive.org/download/t2k-3ds/t2k.cia\n"
        "github_url=https://api.github.com/repos/colbyshores/t2k/releases/latest\n"
        "ca_path=sdmc:/3ds/t2k/updater_ca.pem\n"
        "# identity of the installed artifact (set on install).\n"
        "installed_size=0\n"
        "installed_mtime=0\n";
    std::fwrite(kDefault, 1, sizeof(kDefault) - 1, cfg);
    std::fclose(cfg);
    updater_host_log("seeded default updater.cfg (endpoints included)");
}
#endif // THREEDS_UPDATER

} // namespace

void initAndCheck() {
#ifdef THREEDS_UPDATER
    if (g_up) return;
    seedDefaultConfig();
    if (!updater_init(&kHostInfo)) {
        updater_host_log("init refused; update checking off");
        return;
    }
    g_up = true;
    updater_start_check();
    updater_host_log("check started (archive.org item t2k-3ds)");
#endif
}

void release(const char* why) {
#ifdef THREEDS_UPDATER
    if (!g_up) return;
    const int32_t was = (int32_t)updater_status();
    updater_shutdown();
    g_up = false;
    g_installAsked = false;
    updater_host_log(why ? why : "released");
    std::printf("[updater] released (%s; was state %d)\n", why ? why : "-", (int)was);
#else
    (void)why;
#endif
}

void shutdownNow() {
#ifdef THREEDS_UPDATER
    if (!g_up) return;
    updater_shutdown();
    g_up = false;
    g_installAsked = false;
#endif
}

bool busy() {
#ifdef THREEDS_UPDATER
    if (!g_up) return false;
    const UpdaterStatus status = updater_status();
    if (status == UpdaterStatus::Downloading || status == UpdaterStatus::Installing ||
        status == UpdaterStatus::ReadyToRelaunch) {
        return true;
    }
    // Taken, not yet picked up by the worker.
    return g_installAsked && status == UpdaterStatus::UpdateAvailable;
#else
    return false;
#endif
}

State state() {
#ifdef THREEDS_UPDATER
    if (!g_up) return State::Unavailable;
    return (State)(int32_t)updater_status();
#else
    return State::Unavailable;
#endif
}

void startInstall() {
#ifdef THREEDS_UPDATER
    if (!g_up) return;
    UpdaterResult result;
    updater_get_result(&result);
    std::snprintf(g_versionText, sizeof(g_versionText), "%s", result.version);
    g_installAsked = true;
    updater_start_install();
#endif
}

void cancel() {
#ifdef THREEDS_UPDATER
    if (g_up) updater_cancel();
#endif
}

void relaunchNow() {
#ifdef THREEDS_UPDATER
    if (g_up) updater_relaunch();
#endif
}

void progress(uint64_t* done, uint64_t* total) {
#ifdef THREEDS_UPDATER
    if (g_up) {
        updater_get_progress(done, total);
        return;
    }
#endif
    if (done) *done = 0;
    if (total) *total = 0;
}

const char* statusText() {
#ifdef THREEDS_UPDATER
    static char line[64] = "";
    if (!g_up) return "";
    switch (updater_status()) {
    case UpdaterStatus::Checking:
        // THE ALIGNMENT LAW: writeAfont centres by CELL width (len - 0.25), so
        // the ink is only symmetric when the first and last glyph fill the
        // 0..2 cell. All letters do; '.' (a point at x=1) and '1' (0..1) do
        // not, and a trailing "..." pulled the line ~3 px left of the menu's
        // centre axis. Keep every status string starting and ending on a
        // letter (and avoid '%', which the font has no glyph for).
        std::snprintf(line, sizeof(line), "CHECKING");
        break;
    case UpdaterStatus::UpdateAvailable:
        std::snprintf(line, sizeof(line), "UPDATE READY - Y");
        break;
    case UpdaterStatus::Downloading: {
        uint64_t done = 0, total = 0;
        updater_get_progress(&done, &total);
        if (total > 0) {
            // No `done * 100 / total`: a 64-bit divide is a runtime helper on
            // the ARM11 (AGENTS.md R11). The CIA is far under 4 GB, so the
            // counts go to 32 bits, which convert to float in hardware, and
            // 100% is only ever shown once the last byte is in.
            const uint32_t got = (uint32_t)done;
            const uint32_t all = (uint32_t)total;
            int percent = 100;
            if (got < all) {
                percent = (int)(100.0f * ((float)got / (float)all));
                if (percent > 99) percent = 99;
            }
            std::snprintf(line, sizeof(line), "DOWNLOADING %d - B", percent);
        } else {
            std::snprintf(line, sizeof(line), "DOWNLOADING");
        }
        break;
    }
    case UpdaterStatus::Installing:
        std::snprintf(line, sizeof(line), "INSTALLING");
        break;
    case UpdaterStatus::ReadyToRelaunch:
        std::snprintf(line, sizeof(line), "RESTART - A");
        break;
    case UpdaterStatus::Failed:
        std::snprintf(line, sizeof(line), "UPDATE FAILED");
        break;
    default:
        line[0] = '\0';
        break;
    }
    return line;
#else
    return "";
#endif
}

const char* errorText() {
#ifdef THREEDS_UPDATER
    static char text[80] = "";
    if (!g_up) return "";
    UpdaterResult result;
    updater_get_result(&result);
    std::snprintf(text, sizeof(text), "%s", result.error_text);
    return text;
#else
    return "";
#endif
}

int32_t errorCode() {
#ifdef THREEDS_UPDATER
    if (!g_up) return 0;
    UpdaterResult result;
    updater_get_result(&result);
    return (int32_t)result.error;
#else
    return 0;
#endif
}

} // namespace updater3ds
} // namespace ts
