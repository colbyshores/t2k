/* updater_policy.h -- the updater's pure decisions: version parsing, the
 * minimal JSON field extraction, and the archive.org offer policy.
 *
 * Nothing here touches the 3DS, curl or the file system, so
 * tests/test_policy.cpp runs it on the host against a captured archive.org
 * response (tests/fixtures/). updater_3ds.cpp is its only other user.
 *
 * No templates, no exceptions, no std:: (the host game's language contract).
 * The JSON helpers are deliberately small: they understand strings (with
 * escapes) and nesting well enough to find a member of an object, and nothing
 * more. They are not a general JSON parser. */

#ifndef UPDATER_POLICY_H
#define UPDATER_POLICY_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

namespace updater_policy {

/* ---- versions ---------------------------------------------------------- */

/* A version field larger than this is clamped: the digits keep the value at
 * the ceiling instead of overflowing an int (undefined behaviour). */
constexpr int VERSION_FIELD_MAX = 99999;

/* Parse "v1.18.3" / "1.18.3" into a triple. Missing fields are 0. Returns
 * false only if nothing numeric was found. */
inline bool parse_version(const char *s, int out[3])
{
    out[0] = out[1] = out[2] = 0;
    while (*s == 'v' || *s == 'V' || *s == ' ' || *s == '\t') s++;
    int field = 0;
    while (*s && field < 3) {
        if (*s >= '0' && *s <= '9') {
            int acc = 0;
            while (*s >= '0' && *s <= '9') {
                if (acc < VERSION_FIELD_MAX) {
                    acc = acc * 10 + (*s - '0');
                    if (acc > VERSION_FIELD_MAX) acc = VERSION_FIELD_MAX;
                }
                s++;
            }
            out[field++] = acc;
            if (*s == '.') s++;
        } else {
            s++;
        }
    }
    return (out[0] != 0 || out[1] != 0 || out[2] != 0);
}

/* >0 if a>b, 0 if equal, <0 if a<b (component-wise). Fields are clamped to
 * [0, VERSION_FIELD_MAX], so the difference cannot overflow. */
inline int compare_version(const int a[3], const int b[3])
{
    for (int i = 0; i < 3; i++)
        if (a[i] != b[i]) return a[i] - b[i];
    return 0;
}

/* ---- minimal JSON ------------------------------------------------------ */

inline const char *json_skip_ws(const char *p)
{
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
    return p;
}

/* p points at an opening '"'. Returns the character after the closing '"',
 * or nullptr if the string is unterminated. */
inline const char *json_skip_string(const char *p)
{
    p++;
    while (*p) {
        if (*p == '\\') {
            if (!p[1]) return nullptr;
            p += 2;
            continue;
        }
        if (*p == '"') return p + 1;
        p++;
    }
    return nullptr;
}

/* p points at the first character of a value. Returns the character after
 * the value (strings, objects and arrays skipped with nesting and escapes
 * respected; scalars run to the next ',', '}' or ']'), or nullptr if the
 * value is malformed or unterminated. */
inline const char *json_skip_value(const char *p)
{
    if (*p == '"') return json_skip_string(p);
    if (*p == '{' || *p == '[') {
        int depth = 0;
        while (*p) {
            if (*p == '"') {
                p = json_skip_string(p);
                if (!p) return nullptr;
                continue;
            }
            if (*p == '{' || *p == '[') depth++;
            else if (*p == '}' || *p == ']') {
                depth--;
                if (depth == 0) return p + 1;
            }
            p++;
        }
        return nullptr;
    }
    while (*p && *p != ',' && *p != '}' && *p != ']') p++;
    return p;
}

/* True if the JSON string starting at p (an opening '"') is exactly `key`
 * (raw comparison: keys we look up contain no escapes). */
inline bool json_string_equals(const char *p, const char *key)
{
    size_t n = strlen(key);
    return p[0] == '"' && strncmp(p + 1, key, n) == 0 && p[1 + n] == '"';
}

/* Find the member `key` of the object that starts at `obj` (its '{'),
 * looking ONLY at that object's own members, never inside nested values or
 * inside strings. On success *value points at the member's value. */
inline bool json_object_member(const char *obj, const char *key, const char **value)
{
    const char *p = json_skip_ws(obj);
    if (*p != '{') return false;
    p = json_skip_ws(p + 1);
    while (*p == '"') {
        const char *k = p;
        p = json_skip_string(p);
        if (!p) return false;
        p = json_skip_ws(p);
        if (*p != ':') return false;
        p = json_skip_ws(p + 1);
        if (json_string_equals(k, key)) {
            *value = p;
            return true;
        }
        p = json_skip_value(p);
        if (!p) return false;
        p = json_skip_ws(p);
        if (*p != ',') return false;
        p = json_skip_ws(p + 1);
    }
    return false;
}

/* Copy the string value at p (an opening '"') into out, dropping the
 * backslash of each escape. Returns false if p is not a complete string or
 * the value does not fit (a cut value is never returned as if whole). */
inline bool json_copy_string(const char *p, char *out, size_t outlen)
{
    if (*p != '"' || outlen == 0) return false;
    p++;
    size_t i = 0;
    bool fits = true;
    while (*p && *p != '"') {
        if (*p == '\\') {
            if (!p[1]) return false;
            p++;
        }
        if (i + 1 < outlen) out[i++] = *p;
        else fits = false;
        p++;
    }
    out[i] = '\0';
    return fits && *p == '"';
}

/* Find the value of "key" as a string. Returns true and fills out on the first
 * match after `from`. A substring search: use it only inside a span already
 * known to be one flat object. */
inline bool json_string(const char *json, const char *key, char *out, size_t outlen, const char **after)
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
inline bool json_object_containing(const char *json, const char *needle, const char **begin, const char **end)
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

/* Locate, in a JSON list of flat objects (archive.org's "files":
 * [ {"name":"x", ...}, ... ]), the object whose "name" is exactly
 * `name`. Scans the value of each "name": key and brackets the enclosing
 * object. */
inline bool json_named_object(const char *json, const char *name, const char **begin, const char **end)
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

/* The item's own "version": the "version" member of the top-level
 * "metadata" object of an archive.org /metadata/<item> response. Only
 * those two levels are searched. A substring search for "metadata" is wrong:
 * archive.org's derived files carry "source":"metadata" (the item torrent
 * always does), and those come first, inside "files". A version that is not
 * a single string (archive.org stores a repeated field as a list) is not
 * used. */
inline bool archive_metadata_version(const char *json, char *out, size_t outlen)
{
    const char *meta = nullptr, *ver = nullptr;
    if (!json_object_member(json, "metadata", &meta)) return false;
    if (*meta != '{') return false;
    if (!json_object_member(meta, "version", &ver)) return false;
    return json_copy_string(ver, out, outlen);
}

/* The item server's direct URL for `name`: "https://" + the top-level "d1"
 * + the top-level "dir" + "/" + name. Both members are read from the top
 * level only: archive.org can list "alternate_locations" first, whose
 * entries carry a "dir" of another data centre (seen 2026-12-16:
 * "/0/items/..." beside the item's own "/10/items/..."), and that pairing
 * costs a redirect. False when either member is missing or the URL does not
 * fit. */
inline bool archive_direct_url(const char *json, const char *name, char *out, size_t outlen)
{
    const char *d1 = nullptr, *dir = nullptr;
    char server[96], path[128];
    if (!json_object_member(json, "d1", &d1) || !json_copy_string(d1, server, sizeof(server)))
        return false;
    if (!json_object_member(json, "dir", &dir) || !json_copy_string(dir, path, sizeof(path)))
        return false;
    if (!server[0] || !path[0]) return false;
    int n = snprintf(out, outlen, "https://%s%s/%s", server, path, name);
    return n > 0 && (size_t)n < outlen;
}

/* ---- the archive.org offer policy -------------------------------------- *
 * THE policy point for the primary source. Inputs are the hosted artifact's
 * identity (size, mtime), the item's version when it has a usable one, the
 * running build's version, and the recorded baseline: the identity of an
 * artifact known NOT to be newer than this install.
 *
 * With a version (the normal case):
 *  - not newer than this build: no offer, and the baseline is left alone.
 *    Recording the hosted artifact here would be a guess: while a release is
 *    being published the new bytes can be live before the version metadata
 *    names them, and a baseline taken from them would hide that release once
 *    the version catches up.
 *  - newer: offer, unless the hosted artifact IS the recorded baseline (it
 *    was installed, or AM already refused it). This is what lets the version
 *    move before the bytes do without re-offering the old artifact.
 * The baseline is therefore only ever written from facts: a finished install
 * of that artifact, or AM refusing it as already installed (updater_3ds.cpp).
 *
 * Without a usable version the identity test is the only evidence: offer when
 * the hosted artifact differs from the baseline (size, then a newer mtime).
 * With no baseline at all, record the hosted artifact as the baseline and stay
 * quiet: without a version there is no way to tell a newer build from a fresh
 * install of the current one, and the owner chose never to offer a blind
 * 284 MB re-download. */

enum class ArchiveVerdict : int8_t {
    NotNewer,    /* no offer */
    Offer,        /* offer the hosted artifact */
    Bootstrap,    /* no offer; record the hosted artifact as the baseline */
};

struct ArchiveFacts {
    bool               have_version;    /* the item's version parsed */
    int                remote[3];        /* the item's version (if have_version) */
    int                local[3];        /* this build's version */
    unsigned long long size;            /* hosted artifact identity */
    unsigned long long mtime;
    unsigned long long base_size;        /* recorded baseline (0 = none) */
    unsigned long long base_mtime;
};

inline ArchiveVerdict decide_archive(const ArchiveFacts &f)
{
    const bool is_baseline = f.base_size != 0 && f.size == f.base_size && f.mtime == f.base_mtime;
    if (f.have_version) {
        if (compare_version(f.remote, f.local) <= 0) return ArchiveVerdict::NotNewer;
        return is_baseline ? ArchiveVerdict::NotNewer : ArchiveVerdict::Offer;
    }
    if (f.base_size == 0) return f.size != 0 ? ArchiveVerdict::Bootstrap : ArchiveVerdict::NotNewer;
    if (f.size != f.base_size) return ArchiveVerdict::Offer;
    if (f.mtime != 0 && f.mtime > f.base_mtime) return ArchiveVerdict::Offer;
    return ArchiveVerdict::NotNewer;
}

} // namespace updater_policy

#endif /* UPDATER_POLICY_H */
