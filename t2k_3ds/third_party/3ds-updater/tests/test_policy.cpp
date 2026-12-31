/* test_policy.cpp -- host tests for updater_policy.h.
 *
 *   make -C tests        (or: c++ -std=gnu++17 -I../src test_policy.cpp && ./a.out fixtures)
 *
 * The fixture is a real archive.org /metadata/forsaken3ds response captured
 * 2026-12-16 (uploader address replaced). Its shape is what broke the first
 * version guard: "alternate_locations" comes first, and the item torrent's
 * "source":"metadata" sits in "files" before the top-level "metadata". */

#include "updater_policy.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

using namespace updater_policy;

static int failures = 0;

#define CHECK(cond, what) \
    do { if (cond) printf("  ok   %s\n", what); \
         else { printf("  FAIL %s (%s:%d)\n", what, __FILE__, __LINE__); failures++; } } while (0)

static char *slurp(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) return nullptr;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    rewind(f);
    char *b = (char *)malloc((size_t)n + 1);
    if (b && fread(b, 1, (size_t)n, f) != (size_t)n) { free(b); b = nullptr; }
    if (b) b[n] = '\0';
    fclose(f);
    return b;
}

static ArchiveFacts facts(bool have, int r0, int r1, int r2, int l0, int l1, int l2,
                          unsigned long long size, unsigned long long mtime,
                          unsigned long long bsize, unsigned long long bmtime)
{
    ArchiveFacts f = {};
    f.have_version = have;
    f.remote[0] = r0; f.remote[1] = r1; f.remote[2] = r2;
    f.local[0] = l0; f.local[1] = l1; f.local[2] = l2;
    f.size = size; f.mtime = mtime; f.base_size = bsize; f.base_mtime = bmtime;
    return f;
}

static void test_real_response(const char *dir)
{
    printf("real archive.org response\n");
    char path[512];
    snprintf(path, sizeof(path), "%s/archive_forsaken3ds_2026-12-16.json", dir);
    char *json = slurp(path);
    CHECK(json != nullptr, "fixture loads");
    if (!json) return;

    char v[32] = "";
    CHECK(archive_metadata_version(json, v, sizeof(v)), "item version found");
    CHECK(strcmp(v, "1.21.5") == 0, "item version is 1.21.5 (not a file entry's field)");

    const char *b = nullptr, *e = nullptr;
    CHECK(json_named_object(json, "forsaken3ds.cia", &b, &e), "artifact entry found");
    char url[512] = "";
    CHECK(archive_direct_url(json, "forsaken3ds.cia", url, sizeof(url)), "direct URL built");
    CHECK(strcmp(url, "https://ia600605.us.archive.org/10/items/forsaken3ds/forsaken3ds.cia") == 0,
          "direct URL uses the item's own d1 + dir, not alternate_locations' dir");

    /* every truncation of the response (a dropped connection): no read past
     * the end (run under ASan), and a version only from a cut that kept the
     * item version's whole member, and then the right one */
    size_t n = strlen(json);
    const char *meta_end = strstr(json, "\"version\":\"1.21.5\"");
    size_t whole = meta_end ? (size_t)(meta_end - json) + strlen("\"version\":\"1.21.5\"") : n;
    int found = 0, wrong = 0;
    for (size_t cut = 0; cut < n; cut++) {
        char *part = (char *)malloc(cut + 1);
        memcpy(part, json, cut);
        part[cut] = '\0';
        char pv[32], pu[512];
        if (archive_metadata_version(part, pv, sizeof(pv))) {
            found++;
            if (cut < whole || strcmp(pv, "1.21.5") != 0) wrong++;
        }
        archive_direct_url(part, "forsaken3ds.cia", pu, sizeof(pu));
        free(part);
    }
    CHECK(wrong == 0 && found == (int)(n - whole),
          "every truncation parsed; a version only once its member is whole");
    free(json);
}

static void test_json_shapes(void)
{
    printf("JSON shapes\n");
    char v[32];
    CHECK(!archive_metadata_version("{\"files\":[{\"source\":\"metadata\"},{\"name\":\"x\",\"version\":\"9.9.9\"}]}", v, sizeof(v)),
          "no top-level metadata: nothing found (a file's fields are never used)");
    CHECK(archive_metadata_version("{\"files\":[{\"source\":\"metadata\"}],\"metadata\":{\"title\":\"a } { \\\"version\\\": \\\"0.0.1\\\"\",\"version\":\"1.2.3\"}}", v, sizeof(v)) &&
          strcmp(v, "1.2.3") == 0, "braces and escaped quotes inside strings are skipped");
    CHECK(archive_metadata_version("{\"metadata\":{\"nested\":{\"version\":\"7.7.7\"},\"version\":\"1.0.0\"}}", v, sizeof(v)) &&
          strcmp(v, "1.0.0") == 0, "a nested object's version is not the item's");
    CHECK(!archive_metadata_version("{\"metadata\":{\"version\":[\"1.21.5\",\"1.21.4\"]}}", v, sizeof(v)),
          "a repeated (list) version is not used");
    CHECK(!archive_metadata_version("{\"metadata\":{\"version\":\"1.2.", v, sizeof(v)),
          "truncated response: nothing found");
    CHECK(!archive_metadata_version("", v, sizeof(v)), "empty response: nothing found");
    char small[4];
    CHECK(!archive_metadata_version("{\"metadata\":{\"version\":\"1.21.5\"}}", small, sizeof(small)),
          "a version that does not fit is refused, never cut");
    char url[64];
    CHECK(!archive_direct_url("{\"d1\":\"h\"}", "x.cia", url, sizeof(url)), "no dir: no direct URL");
    CHECK(!archive_direct_url("{\"d1\":\"averyveryveryveryverylonghostname.example\",\"dir\":\"/10/items/somewhat-long-identifier\"}",
                              "x.cia", url, sizeof(url)), "a URL that does not fit is refused");
}

static void test_versions(void)
{
    printf("versions\n");
    int r[3];
    CHECK(parse_version("1.21.5", r) && r[0] == 1 && r[1] == 21 && r[2] == 5, "1.21.5");
    CHECK(parse_version("v1.21.05", r) && r[2] == 5, "v1.21.05");
    CHECK(parse_version("1.21", r) && r[2] == 0, "1.21 = 1.21.0");
    CHECK(!parse_version("junk", r), "junk refused");
    CHECK(!parse_version("", r), "empty refused");
    CHECK(parse_version("99999999999999999999999999999.1", r) && r[0] == VERSION_FIELD_MAX && r[1] == 1,
          "huge field clamps, no overflow");
    int a[3] = { VERSION_FIELD_MAX, 0, 0 }, b[3] = { 0, 0, 0 };
    CHECK(compare_version(a, b) > 0 && compare_version(b, a) < 0, "compare at the clamp");
}

static void test_policy(void)
{
    printf("offer policy\n");
    const unsigned long long A4 = 289887168ULL, A4m = 1797225934ULL;
    const unsigned long long A5 = 289891264ULL, A5m = 1797438507ULL;
    const unsigned long long A6 = 289900000ULL, A6m = 1797500000ULL;

    /* the 2026-12-16 field incident: FBI install of 1.21.5, cfg baseline left
     * at the 1.21.4 artifact; archive.org hosts 1.21.5 with version 1.21.5 */
    CHECK(decide_archive(facts(true, 1, 21, 5, 1, 21, 5, A5, A5m, A4, A4m)) == ArchiveVerdict::NotNewer,
          "same version, stale baseline: not offered");
    /* same artifact size, newer mtime (the incident's exact identity) */
    CHECK(decide_archive(facts(true, 1, 21, 5, 1, 21, 5, A4, A5m, A4, A4m)) == ArchiveVerdict::NotNewer,
          "same version, same size newer mtime: not offered");
    CHECK(decide_archive(facts(true, 1, 21, 4, 1, 21, 5, A4, A4m, A5, A5m)) == ArchiveVerdict::NotNewer,
          "older version: not offered");

    /* a genuinely newer release */
    CHECK(decide_archive(facts(true, 1, 21, 6, 1, 21, 5, A6, A6m, A5, A5m)) == ArchiveVerdict::Offer,
          "newer version, new artifact: offered");

    /* publish order 1: bytes first, version later. Nothing may be recorded
     * from the window, and the release is offered once the version moves. */
    CHECK(decide_archive(facts(true, 1, 21, 5, 1, 21, 5, A6, A6m, A5, A5m)) == ArchiveVerdict::NotNewer,
          "bytes first: window not offered (and not recorded)");
    CHECK(decide_archive(facts(true, 1, 21, 6, 1, 21, 5, A6, A6m, A5, A5m)) == ArchiveVerdict::Offer,
          "bytes first: offered once the version names it");

    /* publish order 2: version first, bytes later. The old artifact is the
     * baseline (installed by the updater), so it is not re-offered. */
    CHECK(decide_archive(facts(true, 1, 21, 6, 1, 21, 5, A5, A5m, A5, A5m)) == ArchiveVerdict::NotNewer,
          "version first: the installed artifact is not re-offered");
    CHECK(decide_archive(facts(true, 1, 21, 6, 1, 21, 5, A6, A6m, A5, A5m)) == ArchiveVerdict::Offer,
          "version first: offered once the bytes land");

    /* no baseline yet (fresh cfg) */
    CHECK(decide_archive(facts(true, 1, 21, 5, 1, 21, 4, A5, A5m, 0, 0)) == ArchiveVerdict::Offer,
          "fresh cfg behind the published version: offered");
    CHECK(decide_archive(facts(true, 1, 21, 5, 1, 21, 5, A5, A5m, 0, 0)) == ArchiveVerdict::NotNewer,
          "fresh cfg on the published version: not offered");

    /* identity fallback (no usable version) keeps its old behaviour */
    CHECK(decide_archive(facts(false, 0, 0, 0, 1, 21, 5, A5, A5m, 0, 0)) == ArchiveVerdict::Bootstrap,
          "no version, no baseline: bootstrap");
    CHECK(decide_archive(facts(false, 0, 0, 0, 1, 21, 5, A5, A5m, A5, A5m)) == ArchiveVerdict::NotNewer,
          "no version, same artifact: not offered");
    CHECK(decide_archive(facts(false, 0, 0, 0, 1, 21, 5, A6, A6m, A5, A5m)) == ArchiveVerdict::Offer,
          "no version, different size: offered");
    CHECK(decide_archive(facts(false, 0, 0, 0, 1, 21, 5, A5, A5m + 1, A5, A5m)) == ArchiveVerdict::Offer,
          "no version, same size newer mtime: offered");
}

int main(int argc, char **argv)
{
    const char *dir = argc > 1 ? argv[1] : "fixtures";
    test_real_response(dir);
    test_json_shapes();
    test_versions();
    test_policy();
    if (failures) { printf("test_policy: %d FAILED\n", failures); return 1; }
    printf("test_policy: all passed\n");
    return 0;
}
