/* test_download_policy.cpp -- host tests for updater_download_policy.h.
 *
 *   make -C tests        (or: c++ -std=gnu++17 -I../src test_download_policy.cpp && ./a.out)
 *
 * These are the parts of the parallel downloader that must be exactly right and
 * cannot be checked on a console between attempts: the range plan (a hole or an
 * overlap in the split is a corrupt CIA nobody notices until install), the
 * Content-Range parser (it decides whether a server that ignores Range is
 * detected instead of half-downloaded), and the checksums (they are the last
 * thing between a broken transfer and an install over the running title).
 *
 * The CRC32 is checked against the standard check value and against zlib's
 * published results for fixed inputs, computed offline with python's zlib. */

#include "updater_download_policy.h"

#include <stdio.h>
#include <string.h>

using namespace updater_dl_policy;

static int failures = 0;

#define CHECK(cond, what) \
    do { if (cond) printf("  ok   %s\n", what); \
         else { printf("  FAIL %s (%s:%d)\n", what, __FILE__, __LINE__); failures++; } } while (0)

static void test_thread_clamp(void)
{
    printf("stream count\n");
    CHECK(clamp_download_threads(4) == 4, "4 stays 4");
    CHECK(clamp_download_threads(1) == 1, "1 stays 1");
    CHECK(clamp_download_threads(0) == 1, "0 clamps up to a single stream");
    CHECK(clamp_download_threads(-7) == 1, "negative clamps up");
    CHECK(clamp_download_threads(99) == UPDATER_MAX_DOWNLOAD_THREADS, "absurd clamps to the maximum");
    CHECK(UPDATER_DEFAULT_DOWNLOAD_THREADS <= UPDATER_MAX_DOWNLOAD_THREADS &&
          UPDATER_DEFAULT_DOWNLOAD_THREADS >= UPDATER_MIN_DOWNLOAD_THREADS,
          "the default is inside the supported range");
}

/* Every property the downloader relies on, for every small size and every
 * worker count: the ranges cover [0,total-1] exactly, in order, without a hole
 * or an overlap, none is empty, and they are as equal as integers allow. */
static void check_plan(uint64_t total, int workers)
{
    ByteRange r[UPDATER_MAX_DOWNLOAD_THREADS] = {};
    const int n = plan_ranges(total, workers, r);
    const int want_workers = clamp_download_threads(workers);
    if (n < 1 || n > want_workers) { printf("  FAIL plan(%llu,%d) returned %d\n",
                                            (unsigned long long)total, workers, n); failures++; return; }
    uint64_t pos = 0, sum = 0;
    uint64_t lo = 0, hi = 0;
    for (int i = 0; i < n; i++) {
        uint64_t c = range_count(r[i]);
        if (c == 0) { printf("  FAIL plan(%llu,%d) produced an empty range %d\n",
                             (unsigned long long)total, workers, i); failures++; return; }
        if (r[i].start != pos) { printf("  FAIL plan(%llu,%d) gap/overlap at %d\n",
                                        (unsigned long long)total, workers, i); failures++; return; }
        if (r[i].end < r[i].start) { printf("  FAIL plan(%llu,%d) inverted range %d\n",
                                            (unsigned long long)total, workers, i); failures++; return; }
        pos = r[i].end + 1;
        sum += c;
        if (i == 0 || c < lo) lo = c;
        if (c > hi) hi = c;
    }
    if (sum != total || pos != total) {
        printf("  FAIL plan(%llu,%d) covers %llu of %llu\n", (unsigned long long)total, workers,
               (unsigned long long)sum, (unsigned long long)total);
        failures++;
        return;
    }
    if (hi - lo > 1) {
        printf("  FAIL plan(%llu,%d) sizes %llu..%llu are not roughly equal\n",
               (unsigned long long)total, workers, (unsigned long long)lo, (unsigned long long)hi);
        failures++;
    }
}

static void test_plan_ranges(void)
{
    printf("range plan\n");
    ByteRange r[UPDATER_MAX_DOWNLOAD_THREADS] = {};
    CHECK(plan_ranges(0, 4, r) == 0, "an empty file has no ranges to ask for");

    CHECK(plan_ranges(10, 4, r) == 4 && r[0].start == 0 && r[0].end == 2 &&
          r[1].start == 3 && r[2].start == 6 && r[3].start == 8 && r[3].end == 9,
          "10 bytes / 4 workers = 3+3+2+2 (the remainder goes to the first ranges)");
    CHECK(plan_ranges(100, 4, r) == 4 && r[0].end == 24 && r[3].start == 75 && r[3].end == 99,
          "100 bytes / 4 workers = four equal 25");
    CHECK(plan_ranges(7, 3, r) == 3 && range_count(r[0]) == 3 && range_count(r[1]) == 2 &&
          range_count(r[2]) == 2, "7 bytes / 3 workers = 3+2+2");
    CHECK(plan_ranges(2, 4, r) == 2, "a file smaller than the worker count gets fewer ranges");
    CHECK(plan_ranges(1, 4, r) == 1 && r[0].start == 0 && r[0].end == 0, "1 byte is one 1-byte range");
    CHECK(plan_ranges(10, 0, r) == 1 && r[0].start == 0 && r[0].end == 9, "workers 0 clamps to one range");
    CHECK(plan_ranges(10, 99, r) == 4, "workers above the maximum clamps to the maximum");

    int checked = 0;
    for (uint64_t total = 1; total <= 2100; total++)
        for (int w = 1; w <= 6; w++) { check_plan(total, w); checked++; }
    printf("  ok   %d exhaustive plans cover their file exactly\n", checked);

    /* the sizes this library actually downloads, plus the arithmetic edges */
    check_plan(289887168ULL, 4);
    check_plan(289887169ULL, 4);
    check_plan(4294967296ULL, 4);
    check_plan(UINT64_MAX, 4);
    check_plan(UINT64_MAX, 3);
    check_plan(UINT64_MAX, 1);
    CHECK(plan_ranges(UINT64_MAX, 4, r) == 4 && r[3].end == UINT64_MAX - 1,
          "a total near UINT64_MAX plans without overflowing");
}

static bool cr(const char *s, uint64_t *a, uint64_t *b, uint64_t *c)
{
    return parse_content_range(s, a, b, c);
}

static void test_content_range(void)
{
    printf("Content-Range parsing\n");
    uint64_t s = 0, e = 0, t = 0;

    CHECK(cr("bytes 0-0/289887168", &s, &e, &t) && s == 0 && e == 0 && t == 289887168ULL,
          "the probe's own value: bytes 0-0/TOTAL");
    CHECK(cr("bytes 0-289887167/289887168", &s, &e, &t) && e == 289887167ULL,
          "a whole-file range");
    CHECK(cr("bytes 7287168-14574335/289887168", &s, &e, &t) && s == 7287168ULL && e == 14574335ULL,
          "a middle range");
    CHECK(cr("  bytes 0-0/10 \t", &s, &e, &t) && t == 10, "surrounding whitespace is trimmed");
    CHECK(cr("bytes 0-9/10\r\n", &s, &e, &t) && e == 9, "the CR/LF of a header line is trimmed");
    CHECK(cr("BYTES 0-0/10", &s, &e, &t) && t == 10, "the unit is matched case-insensitively");
    CHECK(cr("bytes 0-18446744073709551614/18446744073709551615", &s, &e, &t) &&
          e == UINT64_MAX - 1 && t == UINT64_MAX, "the largest legal span parses");

    CHECK(!cr("bytes */1234", &s, &e, &t), "'bytes */TOTAL' (unsatisfied range) is refused");
    CHECK(!cr("bytes 0-0/*", &s, &e, &t), "a total of '*' is refused: nothing to check against");
    CHECK(!cr("bytes 5-4/10", &s, &e, &t), "end before start is refused");
    CHECK(!cr("bytes 0-10/10", &s, &e, &t), "an end at the total is refused (ranges are inclusive)");
    CHECK(!cr("bytes 0-0/0", &s, &e, &t), "a zero-length file cannot hold a 206 range");
    CHECK(!cr("bytes 0-18446744073709551616/20", &s, &e, &t), "a value past UINT64_MAX is refused, not wrapped");
    CHECK(!cr("bytes 0-9/10 extra", &s, &e, &t), "text after the total is refused");
    CHECK(!cr("bytes 0-9/10/2", &s, &e, &t), "a second separator is refused");
    CHECK(!cr("bytes 0-9", &s, &e, &t), "no total is refused");
    CHECK(!cr("bytes 09", &s, &e, &t), "no end is refused");
    CHECK(!cr("bytes -9/10", &s, &e, &t), "no start is refused");
    CHECK(!cr("bytes 0-9/", &s, &e, &t), "an empty total is refused");
    CHECK(!cr("bytes", &s, &e, &t), "the unit alone is refused");
    CHECK(!cr("", &s, &e, &t), "empty is refused");
    CHECK(!cr("octets 0-0/10", &s, &e, &t), "another unit is refused");
    CHECK(!cr("range: bytes 0-0/10", &s, &e, &t), "a value with a prefix is refused");
    CHECK(!cr(nullptr, &s, &e, &t), "null is refused");

    s = e = t = 0;
    CHECK(cr("bytes 00-00/010", &s, &e, &t) && t == 10, "leading zeros are ordinary digits");
}

static void test_crc32(void)
{
    printf("CRC32\n");
    const char *fox = "The quick brown fox jumps over the lazy dog";
    CHECK(crc32_of("123456789", 9) == 0xCBF43926u, "the standard check value is 0xCBF43926");
    CHECK(crc32_of("", 0) == 0u, "the empty buffer is 0");
    CHECK(crc32_finish(crc32_begin()) == 0u, "begin/finish over nothing is 0");
    CHECK(crc32_of(fox, strlen(fox)) == 0x414FA339u, "zlib's value for the fox sentence");

    unsigned char pattern[1024];
    for (int i = 0; i < 1024; i++) pattern[i] = (unsigned char)((i * 7) + 3);
    CHECK(crc32_of(pattern, sizeof(pattern)) == 0x5D3DE8EDu, "zlib's value for a 1 KiB binary pattern");

    /* the property the reassembly depends on: any split digests the same */
    uint32_t one_shot = crc32_of(pattern, sizeof(pattern));
    bool same = true;
    for (size_t split = 0; split <= sizeof(pattern) && same; split++) {
        uint32_t c = crc32_begin();
        c = crc32_update(c, pattern, split);
        c = crc32_update(c, pattern + split, sizeof(pattern) - split);
        if (crc32_finish(c) != one_shot) same = false;
    }
    CHECK(same, "incremental updates equal the one-shot value at every split");
    uint32_t c = crc32_begin();
    for (size_t i = 0; i < sizeof(pattern); i++) c = crc32_update(c, pattern + i, 1);
    CHECK(crc32_finish(c) == one_shot, "byte-at-a-time equals one shot");
    CHECK(crc32_update(crc32_begin(), nullptr, 0) == crc32_begin(), "a null zero-length update is identity");

    char hex[9] = "";
    crc32_to_hex(0xCBF43926u, hex);
    CHECK(strcmp(hex, "cbf43926") == 0, "crc32_to_hex renders 8 lowercase digits");
    uint32_t back = 0;
    CHECK(parse_hex32(hex, &back) && back == 0xCBF43926u, "the hex round-trips");
}

static void test_hex_digests(void)
{
    printf("digest text\n");
    uint32_t v = 0;
    CHECK(parse_hex32("cbf43926", &v) && v == 0xCBF43926u, "8 lowercase digits");
    CHECK(parse_hex32("CBF43926", &v) && v == 0xCBF43926u, "8 uppercase digits");
    CHECK(parse_hex32("00000000", &v) && v == 0u, "all zeros");
    CHECK(parse_hex32("ffffffff", &v) && v == 0xFFFFFFFFu, "all f");
    CHECK(!parse_hex32("", &v), "empty refused");
    CHECK(!parse_hex32("cbf4392", &v), "7 digits refused");
    CHECK(!parse_hex32("cbf439260", &v), "9 digits refused");
    CHECK(!parse_hex32("0xcbf43926", &v), "a 0x prefix is refused");
    CHECK(!parse_hex32("cbf4392g", &v), "a non-hex digit is refused");
    CHECK(!parse_hex32(" cbf43926", &v), "leading space is refused (exact length, no trimming)");
    CHECK(!parse_hex32("cbf43926 ", &v), "trailing space is refused");
    CHECK(!parse_hex32(nullptr, &v), "null refused");

    const char *sha = "d7a8fbb307d7809469ca9abcb0082e4f8d5651e46d3cdb762d02d0bf37c9e592";
    char out[65] = "";
    CHECK(parse_sha256_hex(sha, out) && strcmp(out, sha) == 0, "64 lowercase digits round-trip");
    CHECK(parse_sha256_hex("D7A8FBB307D7809469CA9ABCB0082E4F8D5651E46D3CDB762D02D0BF37C9E592", out) &&
          strcmp(out, sha) == 0, "uppercase normalizes to lowercase");
    CHECK(parse_sha256_digest(sha, out) && strcmp(out, sha) == 0, "a bare digest is accepted");
    CHECK(parse_sha256_digest("sha256:d7a8fbb307d7809469ca9abcb0082e4f8d5651e46d3cdb762d02d0bf37c9e592", out) &&
          strcmp(out, sha) == 0, "GitHub's \"sha256:<hex>\" digest field");
    CHECK(parse_sha256_digest("SHA256:d7a8fbb307d7809469ca9abcb0082e4f8d5651e46d3cdb762d02d0bf37c9e592", out) &&
          strcmp(out, sha) == 0, "the digest prefix is case-insensitive too");
    CHECK(!parse_sha256_digest("md5:d7a8fbb307d7809469ca9abcb0082e4f8d5651e46d3cdb762d02d0bf37c9e592", out),
          "another algorithm's digest is refused");
    CHECK(!parse_sha256_digest("sha256:", out), "a prefix with no digest is refused");
    CHECK(!parse_sha256_hex("d7a8fbb307d7809469ca9abcb0082e4f8d5651e46d3cdb762d02d0bf37c9e59", out),
          "63 digits refused");
    CHECK(!parse_sha256_hex("d7a8fbb307d7809469ca9abcb0082e4f8d5651e46d3cdb762d02d0bf37c9e5921", out),
          "65 digits refused");
    CHECK(!parse_sha256_hex("z7a8fbb307d7809469ca9abcb0082e4f8d5651e46d3cdb762d02d0bf37c9e592", out),
          "a non-hex digit refused");
    CHECK(!parse_sha256_hex(nullptr, out), "null refused");

    CHECK(sha256_hex_equal(sha, sha), "equal digests compare equal");
    char other[65];
    strcpy(other, sha);
    other[63] = (other[63] == '2') ? '3' : '2';
    CHECK(!sha256_hex_equal(sha, other), "one digit off is a mismatch");
    CHECK(!sha256_hex_equal(sha, ""), "an empty digest never matches");
    CHECK(!sha256_hex_equal("", ""), "two missing digests do not match each other");
    CHECK(!sha256_hex_equal(sha, nullptr), "null never matches");

    const uint8_t bytes[4] = { 0x00, 0xFF, 0x0A, 0x9B };
    char hex[9] = "";
    bytes_to_hex(bytes, 4, hex);
    CHECK(strcmp(hex, "00ff0a9b") == 0, "bytes_to_hex pads and lowercases");
}

/* The clearing contract: a rejected digest must leave out empty, never a partial
 * one. The old parser wrote each digit straight into out as it scanned, so a value
 * that was valid hex for a while and then broke left a believable-but-wrong digest
 * sitting in the caller's buffer. These start from a sentinel so an out that is
 * merely "not fully overwritten" still fails the check. */
static void test_sha_parse_clears(void)
{
    printf("digest parse clears out on failure\n");
    char out[65];

    /* 63 valid hex digits then a non-hex character: the scan writes 63 digits
     * before it hits the bad one, so this is the exact shape that used to leak. */
    strcpy(out, "SENTINEL-SENTINEL");
    CHECK(!parse_sha256_hex("d7a8fbb307d7809469ca9abcb0082e4f8d5651e46d3cdb762d02d0bf37c9e59z", out),
          "63 valid hex then a non-hex digit is refused");
    CHECK(out[0] == '\0', "  ...and leaves out empty, not a 63-digit prefix");

    strcpy(out, "SENTINEL-SENTINEL");
    CHECK(!parse_sha256_hex("d7a8fbb307d7809469ca9abcb0082e4f8d5651e46d3cdb762d02d0bf37c9e5921", out),
          "65 digits is refused");
    CHECK(out[0] == '\0', "  ...and leaves out empty, not a 64-digit truncation");

    strcpy(out, "SENTINEL");
    CHECK(!parse_sha256_hex("z7a8fbb307d7809469ca9abcb0082e4f8d5651e46d3cdb762d02d0bf37c9e592", out),
          "a non-hex first digit is refused");
    CHECK(out[0] == '\0', "  ...and leaves out empty");

    strcpy(out, "SENTINEL");
    CHECK(!parse_sha256_hex("d7a8fbb307d7809469ca9abcb0082e4f8d5651e46d3cdb762d02d0bf37c9e59", out),
          "63 digits (too short) is refused");
    CHECK(out[0] == '\0', "  ...and leaves out empty");

    strcpy(out, "SENTINEL");
    CHECK(!parse_sha256_hex(nullptr, out), "null is refused");
    CHECK(out[0] == '\0', "  ...and leaves out empty");

    /* the digest wrapper keeps the same contract, prefix or not */
    strcpy(out, "SENTINEL");
    CHECK(!parse_sha256_digest("sha256:d7a8fbb307d7809469ca9abcb0082e4f8d5651e46d3cdb762d02d0bf37c9e59", out),
          "prefix + 63 digits is refused");
    CHECK(out[0] == '\0', "  ...and leaves out empty");

    strcpy(out, "SENTINEL");
    CHECK(!parse_sha256_digest("SHA256:zz", out), "uppercase prefix + non-hex is refused");
    CHECK(out[0] == '\0', "  ...and leaves out empty");

    strcpy(out, "SENTINEL");
    CHECK(!parse_sha256_digest("md5:d7a8fbb307d7809469ca9abcb0082e4f8d5651e46d3cdb762d02d0bf37c9e592", out),
          "another algorithm's digest is refused");
    CHECK(out[0] == '\0', "  ...and leaves out empty");

    strcpy(out, "SENTINEL");
    CHECK(!parse_sha256_digest(nullptr, out), "null digest value is refused");
    CHECK(out[0] == '\0', "  ...and leaves out empty");

    /* the accepted shapes normalize into out (and clear the sentinel first) */
    const char *sha = "d7a8fbb307d7809469ca9abcb0082e4f8d5651e46d3cdb762d02d0bf37c9e592";
    strcpy(out, "SENTINEL");
    CHECK(parse_sha256_hex(sha, out) && strcmp(out, sha) == 0, "valid lowercase normalizes in");
    strcpy(out, "SENTINEL");
    CHECK(parse_sha256_hex("D7A8FBB307D7809469CA9ABCB0082E4F8D5651E46D3CDB762D02D0BF37C9E592", out) &&
          strcmp(out, sha) == 0, "valid uppercase normalizes to lowercase");
    strcpy(out, "SENTINEL");
    CHECK(parse_sha256_digest("sha256:d7a8fbb307d7809469ca9abcb0082e4f8d5651e46d3cdb762d02d0bf37c9e592", out) &&
          strcmp(out, sha) == 0, "sha256: prefix accepted and normalized");
    strcpy(out, "SENTINEL");
    CHECK(parse_sha256_digest("SHA256:D7A8FBB307D7809469CA9ABCB0082E4F8D5651E46D3CDB762D02D0BF37C9E592", out) &&
          strcmp(out, sha) == 0, "uppercase prefix + uppercase hex accepted");
    strcpy(out, "SENTINEL");
    CHECK(parse_sha256_digest(sha, out) && strcmp(out, sha) == 0, "bare digest accepted");
}

int main(void)
{
    test_thread_clamp();
    test_plan_ranges();
    test_content_range();
    test_crc32();
    test_hex_digests();
    test_sha_parse_clears();
    if (failures) { printf("test_download_policy: %d FAILED\n", failures); return 1; }
    printf("test_download_policy: all passed\n");
    return 0;
}
