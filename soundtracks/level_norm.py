#!/usr/bin/env python3
"""level_norm.py — deterministic loudness normalization for the DSP pool.

Added for issue #3: the Space Giraffe tracks shipped 7-8 LU hotter than the
rest of the pool (the loudest at +2.8 dBTP true peak with ~19k clipped samples
in the source), and console playback crackled. Every shipped .dsp is now cut
through the SAME EBU R128 normalization:

    downmix  ffmpeg -i SRC -ac 1 -ar 32000 RAW.wav
    norm     ffmpeg -i RAW.wav -af "loudnorm=I=-14:TP=-1.5:LRA=11:print_format=json,
                                    loudnorm=...,loudnorm=...:print_format=json"
                                    OUT.wav

The downmix happens FIRST so the filter acts on exactly the mono 32 kHz signal
that is handed to the DSP encoder.

Why three chained loudnorm stages: a single loudnorm pass leaves tracks with a
very wide input LRA (e.g. 32_wanderinghalls, LRA 18-20 LU) several LU below
the target, because its dynamic mode refuses to crush the recording's own
dynamics all the way to -14 LUFS. Each subsequent stage sees the previous
stage's already-narrower output and pulls it the rest of the way, so the chain
converges to a consistent -14 LUFS target while still respecting the -1.5 dBTP
ceiling; the ceiling carries 0.5 dB of margin so the 32 kHz resample's true
peak stays at or below -1.0 dBTP. The last stage's `output_i` / `output_tp` are
the delivered levels; the first stage's `input_i` / `input_tp` are the measured
source levels for the build log.

Determinism: every stage is a pure function of (ffmpeg build, source bytes),
so build.py, build_map.py --re-pin and convert_dsp.py produce byte-identical
.dsp files from the same source. LC_ALL/LANG are pinned to "C" for ffmpeg and
the per-stage JSON blocks are parsed from stderr.

Silence: a track with no gated loudness content reports input_i = -inf; the
filter chain leaves it untouched and the info records mode "silent".

MOD tracks are NOT normalized: they stream natively through the module
replayer (t2k_core/src/audio), never through this encode path, and a MOD's
level is authored in the file itself.
"""
import json
import math
import os
import re
import subprocess

RATE = 32000
TARGET_LUFS = -14.0
TRUE_PEAK_CEILING_DB = -1.5
TARGET_LRA = 11.0
STAGES = 3

_JSON_OBJECT = re.compile(r"\{[^{}]*\}", re.DOTALL)


def _ffmpeg_env():
    """ffmpeg's environment with the numeric locale pinned to C."""
    env = dict(os.environ)
    env["LC_ALL"] = "C"
    env["LANG"] = "C"
    return env


def _num(value, what, path):
    try:
        out = float(str(value).replace(",", "."))
    except ValueError as exc:
        raise RuntimeError(f"loudnorm {what} is not numeric for {path}: "
                           f"{value!r}") from exc
    if math.isnan(out):
        raise RuntimeError(f"loudnorm {what} is NaN for {path}")
    return out


def _loudnorm_blocks(stderr, path):
    """Every loudnorm JSON block in `stderr`, in filter-chain order."""
    blocks = []
    for match in _JSON_OBJECT.findall(stderr or ""):
        try:
            obj = json.loads(match)
        except json.JSONDecodeError:
            continue
        if "input_i" in obj and "output_i" in obj:
            blocks.append(obj)
    if not blocks:
        tail = (stderr or "").strip().splitlines()[-3:]
        raise RuntimeError(f"loudnorm produced no JSON block for {path}: "
                           f"{' | '.join(tail)}")
    return blocks


def _loudnorm_stage():
    return (f"loudnorm=I={TARGET_LUFS}:TP={TRUE_PEAK_CEILING_DB}:"
            f"LRA={TARGET_LRA}:print_format=json")


def normalized_wav(src, out_wav, rate=RATE):
    """Downmix `src` to mono `rate` Hz, run the loudnorm chain, write `out_wav`.

    Returns an info dict for logging: measured source I/TP, delivered
    output I/TP, and the last stage's mode (or "silent" when the source has no
    gated loudness content).
    """
    raw = out_wav + ".dm.wav"
    try:
        subprocess.run(
            ["ffmpeg", "-nostdin", "-v", "error", "-y", "-i", src,
             "-ac", "1", "-ar", str(rate), raw],
            stdin=subprocess.DEVNULL, check=True, env=_ffmpeg_env())

        af = ",".join(_loudnorm_stage() for _ in range(STAGES))
        proc = subprocess.run(
            ["ffmpeg", "-hide_banner", "-nostdin", "-v", "info", "-y",
             "-i", raw, "-ac", "1", "-ar", str(rate), "-af", af, out_wav],
            stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
            stderr=subprocess.PIPE, env=_ffmpeg_env(), text=True)
        if proc.returncode != 0:
            tail = (proc.stderr or "").strip().splitlines()
            raise RuntimeError(f"loudnorm chain failed for {raw} "
                               f"(exit {proc.returncode}): "
                               f"{tail[-1] if tail else 'no output'}")

        blocks = _loudnorm_blocks(proc.stderr, raw)
        first, last = blocks[0], blocks[-1]
        in_i = _num(first.get("input_i"), "input_i", raw)
        in_tp = _num(first.get("input_tp"), "input_tp", raw)
        out_i = _num(last.get("output_i"), "output_i", raw)
        out_tp = _num(last.get("output_tp"), "output_tp", raw)
        if not math.isfinite(in_i):
            return {"integrated": in_i, "true_peak": in_tp,
                    "mode": "silent", "stages": len(blocks)}
        return {
            "integrated": in_i,
            "true_peak": in_tp,
            "mode": last.get("normalization_type", "unknown"),
            "output_integrated": out_i,
            "output_true_peak": out_tp,
            "stages": len(blocks),
        }
    finally:
        if os.path.exists(raw):
            os.remove(raw)


def describe(info):
    """One-line summary of a normalized_wav() result, for build logs."""
    i = info.get("integrated")
    tp = info.get("true_peak")
    if info.get("mode") == "silent" or i is None or not math.isfinite(i):
        return "norm: silent (I=-inf), untouched"
    return (f"norm: I={i:+.1f} LUFS TP={tp:+.1f} dBTP -> loudnorm "
            f"{info.get('mode', '?')} "
            f"({info.get('stages', STAGES)} stage(s)) "
            f"I={info.get('output_integrated', float('nan')):+.1f} "
            f"TP={info.get('output_true_peak', float('nan')):+.1f}")
