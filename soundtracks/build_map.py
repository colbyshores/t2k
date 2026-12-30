#!/usr/bin/env python3
"""build_map.py — derive the pinned soundtrack map from the shipped pool.

The current `soundtracks/dsp/` pool is THE source of truth: 59 DSP-ADPCM tracks
with fixed names, and `dsp/albums.json` fixing which album each belongs to and in
what order. This script proves, byte-for-byte, which source FLAC reproduces each
shipped `.dsp`, and writes that as `track_map.json` so the whole audio artifact
is reproducible from a clone without the pool ever being committed.

Method (no guessing):

    for each shipped dsp:  sha256 + sample count  (from the file itself)
    for each source flac:  ffmpeg -> normalized 32k mono PCM16 -> dspadpcm -> sha256
    match on sha256.

A duration prefilter skips sources that cannot match, so the full sweep over the
~200 source tracks takes minutes rather than hours.

The encode goes through `level_norm` (three-stage EBU R128 loudness normalization, issue
#3), the same recipe `build.py` uses, so a sweep and a pool rebuild agree
byte-for-byte.

MOD tracks are copied verbatim into the deployable pool by convert_dsp.py, so
they are mapped by their own sha256 with no encode step.

Run it after re-cutting the pool; `build.py` reads the map it produces.

    python3 build_map.py            # sweep + write track_map.json
    python3 build_map.py --verify   # re-check the existing map, no rewrite
    python3 build_map.py --re-pin   # re-encode the EXISTING mapped sources with
                                    # the current recipe and re-pin the .dsp
                                    # hashes (asserts every source pin first)

`--re-pin` is how the map moves to a new encode recipe without the byte-exact
sweep: the sweep matches against the OLD pool, which by definition cannot
reproduce a NEW recipe. It re-encodes only what the map already maps, refuses
to proceed if any source is missing or no longer matches its `source.sha256`
pin (provenance is never re-derived as a side effect), and rewrites only the
.dsp-side fields (sha256/bytes/samples/duration). Albums, bonus rounds, mods
and every source pin are carried through untouched.

Deps: ffmpeg on PATH, tools/bin/dspadpcm (tools/build_dspadpcm.sh).
"""
import argparse
import hashlib
import json
import os
import shutil
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor

HERE = os.path.dirname(os.path.abspath(__file__))
if HERE not in sys.path:
    sys.path.insert(0, HERE)
import level_norm  # noqa: E402  (shared normalization recipe, same directory)

ROOT = os.path.dirname(HERE)
DSP_DIR = os.path.join(HERE, "dsp")
MAP_PATH = os.path.join(HERE, "track_map.json")
ENCODER = os.path.join(ROOT, "tools", "bin", "dspadpcm")
RATE = 32000
# Album membership/order and the bonus-round reservation originate in the
# embedded manifest, NOT in dsp/albums.json: that file is a build output and a
# stale copy of it (the Tempest 4000 section carried duplicated tracks) would
# otherwise be laundered back into the pinned map on every regeneration.
EMBEDDED_MANIFEST = os.path.join(ROOT, "t2k_core", "data", "albums_manifest.json")

# Source album folder -> KHInsider slug, for provenance recorded in the map.
SOURCE_SLUGS = {
    "tempest2000_soundtrack": "tempest-2000-the-soundtrack-1995",
    "tempest3000_soundtrack": "tempest-3000-nuon-gamerip-2000",
    "tempest4000_soundtrack": "tempest-4000-gamerip",
    "TxK": "txk-ps-vita-gamerip-2014",
    "Space_Giraffe": "space-giraffe-windows-gamerip-2009",
}

# Written into the map by BOTH paths that produce it (the sweep and --re-pin),
# so the map documents its own recipe no matter which one wrote it last. The
# numbers come from level_norm so this string cannot drift from the code.
MAP_COMMENT = ("PINNED SOUNDTRACK MAP. build.py rebuilds + verifies dsp/ from this. "
               "Derived by byte-exact encode match against the shipped pool; do not "
               "hand-edit — regenerate with soundtracks/build_map.py. Every .dsp is "
               "loudness-normalized by soundtracks/level_norm.py (three-stage EBU R128 "
               f"loudnorm chain to {level_norm.TARGET_LUFS} LUFS integrated, "
               f"{level_norm.TRUE_PEAK_CEILING_DB} dBTP true-peak ceiling, issue #3); "
               "MODs stream natively and are not normalized.")


def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def dsp_info(path):
    """(samples, duration) from a DSP header — big-endian, 96-byte header."""
    with open(path, "rb") as f:
        head = f.read(12)
    samples, _nibbles, rate = (int.from_bytes(head[i:i + 4], "big") for i in (0, 4, 8))
    return samples, samples / rate


def probe_duration(path):
    out = subprocess.run(
        ["ffprobe", "-v", "error", "-show_entries", "format=duration",
         "-of", "default=nw=1:nk=1", path],
        stdout=subprocess.PIPE, check=True).stdout
    return float(out.strip())


def encode(flac_path, out_dsp, tmpdir):
    """FLAC -> loudness-normalized 32 kHz mono PCM16 WAV -> DSP-ADPCM.

    Same recipe as build.py's encode_track (both call level_norm), which is
    what makes a sweep match and a rebuild byte-identical. Returns the level
    info for logging.
    """
    wav = out_dsp + ".norm.wav"
    info = level_norm.normalized_wav(flac_path, wav)
    subprocess.run([ENCODER, wav, out_dsp], check=True,
                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    os.remove(wav)
    return info


def collect_sources():
    sources = []
    for folder in sorted(SOURCE_SLUGS):
        d = os.path.join(HERE, folder)
        if not os.path.isdir(d):
            continue
        for name in sorted(os.listdir(d)):
            if name.lower().endswith((".flac", ".mp3", ".ogg")):
                sources.append((folder, os.path.join(d, name)))
    return sources


def build():
    if not os.path.exists(ENCODER):
        sys.exit(f"missing encoder {ENCODER} — run tools/build_dspadpcm.sh first")
    # The manifest is the source of truth for album membership, order, and the
    # bonus-round reservation. dsp/albums.json is a build output; reading those
    # sections from it lets a stale copy (e.g. duplicated Tempest 4000 tracks)
    # propagate back into the pinned map.
    emb = json.load(open(EMBEDDED_MANIFEST))
    albums = emb["albums"]
    bonus_rounds = emb.get("bonus_rounds", {})

    shipped = {}
    for name in sorted(os.listdir(DSP_DIR)):
        if not name.endswith(".dsp"):
            continue
        path = os.path.join(DSP_DIR, name)
        samples, dur = dsp_info(path)
        shipped[name] = {"sha256": sha256(path), "samples": samples, "duration": dur,
                        "bytes": os.path.getsize(path)}
    print(f"shipped pool: {len(shipped)} .dsp")

    # album -> dsp name, preserving the exact order the game reads
    dsp_to_album = {}
    dsp_order = {}
    for album, names in albums.items():
        for i, n in enumerate(names):
            dsp_to_album.setdefault(n, album)
            dsp_order.setdefault(n, i)

    sources = collect_sources()
    print(f"source audio: {len(sources)} files across {len(SOURCE_SLUGS)} album folders")

    found = {}
    unmatched = dict(shipped)
    with tempfile.TemporaryDirectory() as tmp:
        for idx, (folder, path) in enumerate(sources, 1):
            dur = probe_duration(path)
            # only sources whose length can explain a still-unmatched track are worth encoding
            cands = [n for n, v in unmatched.items() if abs(v["duration"] - dur) <= 0.05]
            if not cands:
                continue
            out = os.path.join(tmp, "probe.dsp")
            try:
                encode(path, out, tmp)
            except subprocess.CalledProcessError as e:
                print(f"  [skip] {folder}/{os.path.basename(path)}: encode failed ({e})")
                continue
            digest = sha256(out)
            hit = next((n for n in cands if shipped[n]["sha256"] == digest), None)
            if hit:
                found[hit] = {"folder": folder, "path": os.path.relpath(path, HERE),
                             "sha256": sha256(path), "slug": SOURCE_SLUGS[folder]}
                del unmatched[hit]
                print(f"  [{idx}/{len(sources)}] {hit}  <-  {folder}/{os.path.basename(path)}")
            if not unmatched:
                break

    # MOD album: convert_dsp copies these into the deployable pool verbatim, and
    # the deployable name is NOT the source name (source `mod/t2k-N.mod` ships
    # under the song's own name, `NN_<title>.mod`), so map them by content hash
    # and record the rename.
    mod_dir = os.path.join(HERE, "mod")
    mod_names = albums.get("Tempest 2000 MOD", [])
    mod_src = sorted(f for f in (os.listdir(mod_dir) if os.path.isdir(mod_dir) else [])
                    if f.lower().endswith(".mod"))
    by_hash = {sha256(os.path.join(mod_dir, f)): f for f in mod_src}
    mods = []
    for i, deploy in enumerate(mod_names):
        src_hash = next((h for h, f in by_hash.items()
                        if os.path.exists(os.path.join(DSP_DIR, deploy))
                        and sha256(os.path.join(DSP_DIR, deploy)) == h), None)
        if src_hash is None:
            print(f"  [unmapped mod] {deploy}: no mod/ source with matching bytes")
            continue
        mods.append({"file": deploy, "album_order": i, "sha256": src_hash,
                    "source": {"path": f"mod/{by_hash[src_hash]}"}})
        print(f"  mod {deploy}  <-  mod/{by_hash[src_hash]}")

    tracks = []
    for name in sorted(shipped):
        if name not in found:
            continue
        tracks.append({
            "dsp": name,
            "album": dsp_to_album.get(name),
            "album_order": dsp_order.get(name),
            "sha256": shipped[name]["sha256"],
            "bytes": shipped[name]["bytes"],
            "samples": shipped[name]["samples"],
            "duration": round(shipped[name]["duration"], 3),
            "source": found[name],
        })

    out = {
        "_comment": MAP_COMMENT,
        "sample_rate": RATE,
        "encoder": "tools/vendor/gc-dspadpcm-encode",
        "tracks": tracks,
        "mods": mods,
        "albums": albums,
        "bonus_rounds": bonus_rounds,
    }
    with open(MAP_PATH, "w") as f:
        json.dump(out, f, indent=2)
    print(f"\nmapped {len(tracks)}/{len(shipped)} shipped .dsp "
          f"+ {len(mods)}/{len(mod_names)} .mod -> {MAP_PATH}")
    if unmatched:
        print(f"UNMAPPED ({len(unmatched)}) — these shipped .dsp have no source that "
              f"reproduces them byte-for-byte:")
        for n in sorted(unmatched):
            print(f"  {n}  album={dsp_to_album.get(n)}  dur={shipped[n]['duration']:.2f}s")
        return 1
    return 0


def recut():
    """Re-encode every mapped source with the current recipe and re-pin the map.

    The sweep in build() matches against the OLD pool, so it can never
    reproduce a NEW encode recipe; --re-pin is the supported way to move the
    map to one (e.g. the issue #3 loudness normalization) without re-deriving
    provenance. Contract:

      * every source must exist and still match its `source.sha256` pin. A
        missing or mismatched source aborts BEFORE anything is written —
        provenance is asserted, never silently re-derived.
      * only the .dsp-side fields (sha256, bytes, samples, duration) change.
        albums, bonus_rounds, mods and every source.path/source.sha256 pin are
        carried through byte-identical.
      * each .dsp is written to a temp file inside dsp/ and moved into place,
        so a mid-run failure cannot leave a half-written pool file behind.
    """
    if not os.path.exists(ENCODER):
        sys.exit(f"missing encoder {ENCODER} — run tools/build_dspadpcm.sh first")
    if not os.path.exists(MAP_PATH):
        sys.exit(f"missing {MAP_PATH}")
    with open(MAP_PATH) as f:
        m = json.load(f)

    problems = []
    for t in m["tracks"]:
        src = os.path.join(HERE, t["source"]["path"])
        if not os.path.exists(src):
            problems.append(f"{t['dsp']}: source missing: {t['source']['path']}")
        elif sha256(src) != t["source"]["sha256"]:
            problems.append(f"{t['dsp']}: source no longer matches its pin: "
                            f"{t['source']['path']}")
    if problems:
        print("re-pin ABORTED -- every source pin must hold before the pool is "
              "re-cut. Restore the sources (verify_sources.py) or re-run the "
              "full sweep. Nothing was written.", file=sys.stderr)
        for p in problems:
            print(f"  {p}", file=sys.stderr)
        return 1

    os.makedirs(DSP_DIR, exist_ok=True)
    tmpdir = tempfile.mkdtemp(prefix=".recut-", dir=DSP_DIR)
    changed = 0
    workers = min(8, os.cpu_count() or 4)
    print(f"re-encoding {len(m['tracks'])} mapped .dsp with {workers} worker(s)...")
    try:
        def _one(t):
            src = os.path.join(HERE, t["source"]["path"])
            probe = os.path.join(tmpdir, t["dsp"])
            return t["dsp"], encode(src, probe, tmpdir)

        results = {}
        with ThreadPoolExecutor(max_workers=workers) as ex:
            for dsp, info in ex.map(_one, m["tracks"]):
                results[dsp] = info
        # Every encode succeeded in the temp dir: move into the pool and re-pin.
        for t in m["tracks"]:
            probe = os.path.join(tmpdir, t["dsp"])
            out = os.path.join(DSP_DIR, t["dsp"])
            os.replace(probe, out)
            samples, dur = dsp_info(out)
            before = t["sha256"]
            t["sha256"] = sha256(out)
            t["bytes"] = os.path.getsize(out)
            t["samples"] = samples
            t["duration"] = round(dur, 3)
            if t["sha256"] != before:
                changed += 1
            info = results[t["dsp"]]
            print(f"  {t['dsp']}  <-  {t['source']['path']}")
            print(f"      {level_norm.describe(info)}")
    finally:
        shutil.rmtree(tmpdir, ignore_errors=True)

    m["_comment"] = MAP_COMMENT
    with open(MAP_PATH, "w") as f:
        json.dump(m, f, indent=2)
    print(f"\nre-pinned {len(m['tracks'])} .dsp ({changed} hash(es) changed) "
          f"-> {MAP_PATH}")
    print("source pins unchanged; mods, albums and bonus_rounds carried through.")
    return 0


def verify():
    m = json.load(open(MAP_PATH))
    bad = []
    for t in m["tracks"]:
        src = os.path.join(HERE, t["source"]["path"])
        if not os.path.exists(src):
            bad.append((t["dsp"], "source missing"))
            continue
        if sha256(src) != t["source"]["sha256"]:
            bad.append((t["dsp"], "source hash differs"))
    for d in m.get("mods", []):
        src = os.path.join(HERE, d["source"]["path"])
        if not os.path.exists(src):
            bad.append((d["file"], "mod source missing"))
        elif sha256(src) != d["sha256"]:
            bad.append((d["file"], "mod source hash differs"))
    print(f"{len(m['tracks'])} dsp + {len(m.get('mods', []))} mod mapped, "
          f"{len(bad)} problems")
    for n, why in bad:
        print(f"  {n}: {why}")
    return 1 if bad else 0


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--verify", action="store_true", help="check the existing map only")
    ap.add_argument("--re-pin", action="store_true",
                    help="re-encode the existing mapped sources with the current "
                         "recipe and re-pin the .dsp hashes; asserts every source "
                         "pin first and rewrites nothing else")
    args = ap.parse_args()
    if args.verify and args.re_pin:
        sys.exit("--verify and --re-pin are separate operations; pick one.")
    if args.re_pin:
        sys.exit(recut())
    sys.exit(verify() if args.verify else build())


if __name__ == "__main__":
    main()
