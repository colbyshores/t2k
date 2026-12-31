/* updater_download_policy.h -- the pure half of the parallel downloader: how a
 * byte span is split, how a Content-Range header is read, and how the integrity
 * digests are computed and compared.
 *
 * Nothing here touches the 3DS, curl, mbedtls or the file system, so
 * tests/test_download_policy.cpp runs all of it on the host (the CRC32 against
 * the standard check value, the range planner against exhaustive coverage
 * checks, the parsers against the shapes real servers send).
 * src/updater_download.h is its only other user, and src/updater_3ds.cpp
 * reaches it through that.
 *
 * No templates, no exceptions, no std:: (the host game's language contract).
 * Everything that can be decided at compile time is decided at compile time, so
 * there is no static-initialization order to get wrong in a header that several
 * translation units include. */

#ifndef UPDATER_DOWNLOAD_POLICY_H
#define UPDATER_DOWNLOAD_POLICY_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace updater_dl_policy {

/* ---- how many parallel streams ----------------------------------------- */

/* Four is what the download is designed around: four TLS connections through
 * the one socInit arena is enough to fill the link on the consoles this is
 * measured on, and it is few enough that the SD writes of the four parts do
 * not fight each other. A host can lower it to 1 (plain single-stream, no
 * range probe at all) through its config, which is what makes a
 * single-stream-versus-four comparison a config edit instead of a rebuild. */
constexpr int UPDATER_MAX_DOWNLOAD_THREADS     = 4;
constexpr int UPDATER_MIN_DOWNLOAD_THREADS     = 1;
constexpr int UPDATER_DEFAULT_DOWNLOAD_THREADS = 4;

/* Clamp a host-supplied stream count into the supported range. A config line
 * that says 0, -3 or 4000 is a typo, not a reason to refuse an update, so this
 * clamps instead of failing. */
inline int clamp_download_threads(int n)
{
    if (n < UPDATER_MIN_DOWNLOAD_THREADS) return UPDATER_MIN_DOWNLOAD_THREADS;
    if (n > UPDATER_MAX_DOWNLOAD_THREADS) return UPDATER_MAX_DOWNLOAD_THREADS;
    return n;
}

/* ---- splitting a file into byte ranges --------------------------------- */

/* One HTTP byte range. `end` is the LAST byte of the range (HTTP ranges are
 * inclusive at both ends, which is what a Range: header and a Content-Range:
 * response both speak), so a range holds end-start+1 bytes. */
struct ByteRange {
    uint64_t start;
    uint64_t end;
};

inline uint64_t range_count(const ByteRange &r) { return r.end - r.start + 1; }

/* Split [0, total_bytes-1] into 1..workers contiguous, non-overlapping ranges
 * that together cover the file exactly, and return how many were written into
 * out (0 for an empty file -- there is nothing to ask a server for).
 *
 * The split is the balanced one: with total = q*workers + r, the first r ranges
 * hold q+1 bytes and the rest hold q, so no two ranges differ by more than a
 * byte and no rounding can leave a hole or an overlap. (Balanced rather than
 * "chunk of ceil, last one takes the remainder" because that version can leave
 * the last stream with a third of the work of the others, and the slowest
 * stream is what a parallel download ends up taking.)
 *
 * Fewer ranges than workers come back when the file is smaller than one byte per
 * worker (a 2-byte file with 4 workers is two 1-byte ranges): a zero-length
 * range is not a download, it is a 416 from the server.
 *
 * No overflow: every length is bounded by the bytes still left, so start and end
 * stay inside the file even for a total near UINT64_MAX. */
inline int plan_ranges(uint64_t total_bytes, int workers,
                       ByteRange out[UPDATER_MAX_DOWNLOAD_THREADS])
{
    if (total_bytes == 0 || out == nullptr) return 0;
    const int n = clamp_download_threads(workers);
    const uint64_t base = total_bytes / (uint64_t)n;
    const uint64_t extra = total_bytes % (uint64_t)n;
    int count = 0;
    uint64_t pos = 0;
    for (int i = 0; i < n; i++) {
        const uint64_t left = total_bytes - pos;
        const uint64_t want = base + ((uint64_t)i < extra ? 1u : 0u);
        const uint64_t len = want < left ? want : left;   /* never past the end */
        if (len == 0) break;                            /* nothing left to hand out */
        out[count].start = pos;
        out[count].end   = pos + len - 1;
        pos += len;
        count++;
    }
    return count;
}

/* ---- Content-Range ----------------------------------------------------- */

/* Read one unsigned decimal, refusing an empty run and anything that would
 * wrap. Sets *after just past the digits. */
inline bool parse_uint64_digits(const char *s, const char **after, uint64_t *out)
{
    uint64_t acc = 0;
    int digits = 0;
    while (*s >= '0' && *s <= '9') {
        const uint64_t d = (uint64_t)(*s - '0');
        if (acc > (UINT64_MAX - d) / 10u) return false;   /* would overflow */
        acc = acc * 10u + d;
        digits++;
        s++;
    }
    if (digits == 0) return false;
    if (out) *out = acc;
    if (after) *after = s;
    return true;
}

inline char ascii_lower(char c)
{
    return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
}

/* Strict HTTP Content-Range value parser: "bytes START-END/TOTAL".
 *
 * Leading and trailing whitespace (including the CR a header line carries) is
 * trimmed; nothing else is. The unit must be "bytes", matched
 * case-insensitively because HTTP compares tokens case-insensitively. A '*'
 * anywhere is refused: the form with a star in place of the span is a server
 * saying "I could not satisfy that range" and carries nothing to act on, and
 * the form with a star in place of the total promises a range with no file size
 * to check it against. Overflow, end < start, an end
 * at or past the total, and any text after the total are refused too, so a
 * caller can never act on a range it did not read completely.
 *
 * Returns true only for a fully valid value and fills whatever outputs are
 * non-null. */
inline bool parse_content_range(const char *value, uint64_t *start, uint64_t *end, uint64_t *total)
{
    if (!value) return false;
    const char *p = value;
    while (*p == ' ' || *p == '\t') p++;

    const char *unit = "bytes";
    for (const char *u = unit; *u; u++) {
        if (ascii_lower(*p) != *u) return false;
        p++;
    }
    while (*p == ' ' || *p == '\t') p++;

    uint64_t s = 0, e = 0, t = 0;
    const char *after = nullptr;
    if (!parse_uint64_digits(p, &after, &s)) return false;
    p = after;
    if (*p != '-') return false;
    p++;
    if (!parse_uint64_digits(p, &after, &e)) return false;
    p = after;
    if (*p != '/') return false;
    p++;
    if (*p == '*') return false;
    if (!parse_uint64_digits(p, &after, &t)) return false;
    p = after;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if (*p != '\0') return false;          /* trailing junk: not a value we read */
    if (e < s) return false;
    if (e >= t) return false;              /* the last byte must be inside the file */
    if (start) *start = s;
    if (end)   *end   = e;
    if (total) *total = t;
    return true;
}

/* ---- CRC32 (archive.org's artifact checksum) --------------------------- *
 * The standard reflected CRC-32: polynomial 0xEDB88320, init 0xFFFFFFFF,
 * final XOR 0xFFFFFFFF -- the checksum zlib computes and the one archive.org
 * publishes for every file it hosts, so verifying against it needs no zlib and
 * no new dependency. Table-driven, and the table is built by a constexpr
 * function, so there is no init call to forget and no init order to get wrong.
 *
 * crc32_update() is incremental by construction: feeding a buffer in any
 * sequence of pieces gives the same value as one call over the whole buffer,
 * which is what lets the downloader digest a reassembled file in 64 KiB
 * chunks. */

constexpr uint32_t CRC32_POLY = 0xEDB88320u;
constexpr uint32_t CRC32_INIT = 0xFFFFFFFFu;

struct Crc32Table {
    uint32_t entry[256];
};

inline constexpr Crc32Table crc32_build_table()
{
    Crc32Table t = {};
    for (uint32_t i = 0; i < 256u; i++) {
        uint32_t c = i;
        for (int k = 0; k < 8; k++)
            c = (c & 1u) ? (CRC32_POLY ^ (c >> 1)) : (c >> 1);
        t.entry[i] = c;
    }
    return t;
}

constexpr Crc32Table CRC32_TABLE = crc32_build_table();

inline uint32_t crc32_begin(void)  { return CRC32_INIT; }
inline uint32_t crc32_finish(uint32_t crc) { return crc ^ CRC32_INIT; }

inline uint32_t crc32_update(uint32_t crc, const void *data, size_t len)
{
    const uint8_t *p = (const uint8_t *)data;
    for (size_t i = 0; i < len; i++)
        crc = CRC32_TABLE.entry[(crc ^ p[i]) & 0xFFu] ^ (crc >> 8);
    return crc;
}

inline uint32_t crc32_of(const void *data, size_t len)
{
    return crc32_finish(crc32_update(crc32_begin(), data, len));
}

/* ---- digests as text --------------------------------------------------- */

inline bool hex_digit_value(char c, unsigned *out)
{
    if (c >= '0' && c <= '9') { *out = (unsigned)(c - '0');      return true; }
    if (c >= 'a' && c <= 'f') { *out = (unsigned)(c - 'a' + 10); return true; }
    if (c >= 'A' && c <= 'F') { *out = (unsigned)(c - 'A' + 10); return true; }
    return false;
}

/* Exactly 8 hex digits, either case, and nothing else: no "0x", no padding,
 * no whitespace, no shorter or longer run. archive.org's crc32 field is
 * exactly this shape, and a value that is not it is refused rather than
 * guessed at -- silently reading 8 digits out of a 6- or 10-digit field would
 * verify against a number nobody published. */
inline bool parse_hex32(const char *hex, uint32_t *out)
{
    if (!hex) return false;
    uint32_t acc = 0;
    for (int i = 0; i < 8; i++) {
        unsigned d = 0;
        if (!hex_digit_value(hex[i], &d)) return false;
        acc = (acc << 4) | d;
    }
    if (hex[8] != '\0') return false;
    if (out) *out = acc;
    return true;
}

inline void crc32_to_hex(uint32_t crc, char out[9])
{
    static const char HEX[] = "0123456789abcdef";
    for (int i = 0; i < 8; i++)
        out[i] = HEX[(crc >> ((7 - i) * 4)) & 0xFu];
    out[8] = '\0';
}

/* Exactly 64 hex digits, normalized to lowercase into out[65]. Normalizing on
 * the way in is what lets the final comparison be a plain memcmp: the one place
 * case can differ is the parse, and it is behind this function.
 *
 * On ANY rejection -- a non-hex digit, the wrong length, a null argument -- out
 * is left empty (out[0] == '\0'), never half-written. The digits are built in a
 * local and copied only once the whole value has been accepted, so a caller that
 * ignores the return value can still never act on a partial digest: an empty
 * string is not a checksum, and sha256_hex_equal refuses it. */
inline bool parse_sha256_hex(const char *hex, char out[65])
{
    if (out) out[0] = '\0';
    if (!hex || !out) return false;
    char tmp[65];
    for (int i = 0; i < 64; i++) {
        unsigned d = 0;
        if (!hex_digit_value(hex[i], &d)) return false;   /* out stays "" */
        tmp[i] = (d < 10u) ? (char)('0' + d) : (char)('a' + (d - 10u));
    }
    if (hex[64] != '\0') return false;                    /* wrong length: out stays "" */
    tmp[64] = '\0';
    memcpy(out, tmp, sizeof(tmp));
    return true;
}

/* A SHA-256 digest as published by a release host: GitHub's asset "digest"
 * field is "sha256:<64 hex>". The prefix is matched case-insensitively and a
 * bare digest is accepted too, so a host can store either form; anything else
 * is refused. Like parse_sha256_hex it leaves out empty on any rejection. */
inline bool parse_sha256_digest(const char *value, char out[65])
{
    if (out) out[0] = '\0';
    if (!value || !out) return false;
    const char *prefix = "sha256:";
    const char *p = value;
    for (const char *u = prefix; *u; u++) {
        if (ascii_lower(*p) != *u) { p = value; break; }   /* not the prefix: try the whole value */
        p++;
    }
    return parse_sha256_hex(p, out);
}

/* Render raw digest bytes (32 for SHA-256) as lowercase hex plus a NUL. */
inline void bytes_to_hex(const uint8_t *in, size_t n, char *out)
{
    static const char HEX[] = "0123456789abcdef";
    for (size_t i = 0; i < n; i++) {
        out[2 * i]     = HEX[in[i] >> 4];
        out[2 * i + 1] = HEX[in[i] & 0xFu];
    }
    out[2 * n] = '\0';
}

/* Compare two digests that came out of the parsers above (both normalized
 * lowercase, both exactly 64 digits). Anything else is a mismatch: a missing
 * expected digest never matches a computed one. */
inline bool sha256_hex_equal(const char *a, const char *b)
{
    if (!a || !b) return false;
    if (strlen(a) != 64 || strlen(b) != 64) return false;
    return memcmp(a, b, 64) == 0;
}

} // namespace updater_dl_policy

#endif /* UPDATER_DOWNLOAD_POLICY_H */
