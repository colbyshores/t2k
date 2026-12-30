#!/usr/bin/env bash
# bench_capture.sh -- the netload_stub autonomous loop for T2K perf captures.
#
# Modelled directly on the Perfect Dark port's tools/hwloop.sh, which already
# solved this. THE KEY FACT, and the one I wasted an afternoon not knowing:
# NETLOAD_STUB LISTENS FOR THE NETLOAD PUSH *AND* SERVES THE SD CARD OVER
# HTTP :8080. There is no ftpd in this loop at all.
#
#   push t2k.3dsx via 3dslink  ->  it runs, writes sdmc:/3ds/t2k/perf.log,
#   self-quits at T2K_BENCH_SECS  ->  hb:ldr chain-loads back to the stub
#   ->  pull perf.log over http://<ip>:8080/3ds/t2k/perf.log
#
# The arm is BAKED INTO THE BUILD (make T2K_BENCH_LEVEL=20 T2K_BENCH_SECS=600),
# because during a netload run the SD is served read-only and there is no
# writable channel for t2k_config.json. That also makes every capture
# attributable to one artifact. See the profiling block in t2k_3ds/Makefile for
# the whole flag set (T2K_FORCE_SLIDER / _AA / _WIDE sweep the other axes).
#
# WHY NOT `3dslink -s` + link3dsConnectToHost for the telemetry: that socket
# only exists while 3dslink launched us, so it dies at the chain-load that ENDS
# every autonomous loop, and it is a blocking TCP write on the calling thread.
# See PD's port/src/net3ds_log.h and the vault runbook it cites.
#
#   tools/bench_capture.sh <out.log> [level] [secs] [ip] [3dsx]
#
# Exit: 0 = fresh log pulled · 5 = pulled but byte-identical to pre-run (the run
# produced nothing) · other = hard failure. A chained caller can trust $?.
set -u
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
OUT="${1:?usage: bench_capture.sh <out.log> [level] [secs] [ip] [3dsx]}"
LEVEL="${2:-20}"
SECS="${3:-600}"
IP="${4:-${T2K_3DS_IP:-192.168.4.167}}"
DSX="${5:-$ROOT/t2k_3ds/t2k.3dsx}"
PORT="${T2K_3DS_HTTP_PORT:-8080}"
URL="http://${IP}:${PORT}/3ds/t2k/perf.log"
# The ATM appliance this console is enrolled as (port-docs
# 10-projects/netload_stub). ATM is what answers on :8080 here, and it has a
# documented habit of accepting a TCP connection and then sending nothing --
# see wake() below and the pattern note it cites.
ATMCTL="${T2K_ATMCTL:-/mnt/nas/Development/netload_stub/tools/atmctl.py}"
DEVICE_ID="${T2K_3DS_DEVICE_ID:-old3ds-lan167}"

say(){ printf '\033[36m[bench]\033[0m %s\n' "$*" >&2; }
die(){ printf '\033[31m[bench] ERROR:\033[0m %s\n' "$*" >&2; exit 1; }

# WAKE THE HTTP SERVER BEFORE EVERY READ. port-docs
# 30-architecture/patterns/atm-http-drops-wake-with-directed-discover.md: ATM
# accepts the TCP connection and then drops it -- ping answers, :8080 connects,
# 0 bytes come back -- and the cure is ONE DIRECTED discovery probe to the
# console's own address, sent before every HTTP read. It is best-effort and
# BOUNDED: the HTTP read that follows is the verdict, not this probe, so a
# missing atmctl.py or a failed discover must never end a run. Never broadcast:
# the directed form is what makes it cheap.
wake(){
  [ -f "$ATMCTL" ] || return 0
  timeout 8 python3 "$ATMCTL" --ip "$IP" --device-id "$DEVICE_ID" discover >/dev/null 2>&1 || true
}

# One bounded read of perf.log on stdout. The timeouts are generous ON PURPOSE:
# the same note measures this server at ~28 KB/s with up to ~40 s before the
# first byte, and a curl that times out mid-body is exactly the truncated read
# that note warns produces a plausible-looking short log. A fresh-but-still-
# growing file is caught by the settle check, not by a tight timeout.
fetch(){ curl -s -f -m "${READ_TIMEOUT:-60}" "$URL" 2>/dev/null || true; }

[ -f "$DSX" ] || die "no $DSX -- build it first (make T2K_BENCH_LEVEL=$LEVEL)"
say "artifact $DSX ($(stat -c%s "$DSX") B, md5 $(md5sum "$DSX" | cut -c1-12))"

# RETRY THE PREFLIGHT. netload_stub's HTTP server accepts the TCP connection
# and then drops it if it is still finishing the previous one, so a single
# probe can report "no HTTP" on a console that is perfectly healthy -- and
# raw port-probing it just beforehand (bash /dev/tcp) is enough to cause that.
# Observed 2026-09-07: one immediate failure, then three clean 200s in a row.
# NO --fail HERE, unlike every read below: this probe asks "is the server
# answering", and a card that has never run a bench has no perf.log yet -- a 404
# is a perfectly good answer at this point and must not end the loop.
ok=0
for _try in 1 2 3 4 5; do
  wake
  if curl -s -m 15 -o /dev/null "$URL"; then ok=1; break; fi
  say "  preflight ${_try}/5: no HTTP answer yet, retrying"
  sleep 3
done
[ "$ok" = 1 ] || die "no HTTP on ${IP}:${PORT} after 5 tries -- is netload_stub running?"

wake
PRE_MD5=$(fetch | md5sum | cut -d' ' -f1)
say "pre-run perf.log md5 ${PRE_MD5:0:12}"

# NEVER put a short timeout on the push: 3DS wifi moves ~1.8 MB in 60-120 s and
# 3dslink stops printing progress around 50% then finishes silently -- a
# stalled-looking line is NOT a failure. Trust its exit code, not its output.
say "3dslink -> $IP  (60-120 s)"
/opt/devkitpro/tools/bin/3dslink -a "$IP" -r 6 "$DSX" >&2 \
  || die "push failed -- is the console sitting on netload_stub?"

# Poll for a log that is FRESH (md5 moved off pre-run) and SETTLED (size stops
# growing). Announce a stall rather than silently burning the whole budget: a
# run that never started reads exactly like one that finished.
say "waiting up to $((SECS+180))s for the run to finish and chain back"
last=-1; stable=0; fresh=0; el=0; stall=0
while [ "$el" -lt "$((SECS+180))" ]; do
  sleep 10; el=$((el+10))
  wake
  body=$(fetch)
  [ -z "$body" ] && { say "  ${el}s: no perf.log yet (app still running / not serving)"; continue; }
  cur=$(printf '%s' "$body" | md5sum | cut -d' ' -f1); sz=${#body}
  [ "$cur" != "$PRE_MD5" ] && fresh=1
  if [ "$fresh" = 1 ] && [ "$sz" = "$last" ]; then
    stable=$((stable+1)); [ "$stable" -ge 2 ] && { say "  ${el}s: settled (${sz}B)"; break; }
  else stable=0; fi
  if [ "$sz" = "$last" ]; then
    stall=$((stall+1))
    [ "$stall" -ge 18 ] && { say "  ${el}s: $([ "$fresh" = 1 ] && echo STALLED || echo 'NEVER STARTED') at ${sz}B"; break; }
  else stall=0; fi
  say "  ${el}s: fresh=$fresh size=${sz}B"
  last=$sz
done

# The final pull gets its own wake and a longer budget than the polls: this is
# the one read that must be COMPLETE, and a truncated perf.log parses as a short
# run rather than as a failed read.
wake
curl -s -f -m "${PULL_TIMEOUT:-180}" "$URL" -o "$OUT" || die "pull failed"
[ -s "$OUT" ] || die "pulled an empty perf.log"
say "$(head -1 "$OUT")  ($(grep -c '^\[perf' "$OUT") windows) -> $OUT"
[ "$(md5sum "$OUT" | cut -d' ' -f1)" = "$PRE_MD5" ] && { say "NOT FRESH -- identical to pre-run"; exit 5; }
exit 0
