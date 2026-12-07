#!/usr/bin/env bash
#
# soakcheck.sh BUILD_DIR: a 1-hour miniature of the 48 h soak, on the Pi with
# live sensors. Run it through `make soakcheck [SOAK_SECS=3600]`.
#
# Runs bouquetd with logd, logicd, scaled and pird for SOAK_SECS, kill -9s
# scaled at 1/3 and pird at 2/3, samples RSS and fd counts every 60 s, stops
# bouquetd with SIGTERM, then checks the log for detection, restart and recovery
# (Design.md rows 9 and 1, evaluation #9). Evidence goes to BUILD_DIR/soak/<time>/:
#
#   bouquetd.log  every daemon's stderr, wall-clock stamped
#   faults.txt    what was killed, when, and the log line count at that moment
#   samples.tsv   per-process RSS, fd count, logd bytes written, zombies
#   data/         logd's segment files (the soak's own log, not production's)
#   summary.txt   PASS/FAIL per check, with the log lines that prove it
#
# Exit: 0 all checks pass, 1 a check failed, 2 could not run.

set -u

B=${1:?usage: soakcheck.sh BUILD_DIR}
SOAK_SECS=${SOAK_SECS:-3600}
SOAK_NAME=soakcheck
SAMPLE_SECS=60
READY_SECS=60 # hard constraint: heartbeat within 60 s of start
ROOT=$(cd "$B/.." && pwd)

# shellcheck source=tools/soaklib.sh
. "$ROOT/tools/soaklib.sh"

die() {
    echo "soakcheck: $*" >&2
    exit 2
}

# ---- preflight -------------------------------------------------------------

[ "$(uname -s)" = Linux ] || die "needs Linux (the Pi)"
((BASH_VERSINFO[0] >= 5)) || die "needs bash 5 or newer"
[[ $SOAK_SECS =~ ^[0-9]+$ ]] && ((SOAK_SECS >= 180)) || die "SOAK_SECS must be a number >= 180"
for n in bouquetd logd logicd scaled pird; do
    [ -x "$B/$n" ] || die "$B/$n is missing; run make"
done

STATE_DIR=$(conf_str SCALED_STATE_DIR sensor_config.h)
GPIOCHIP=$(conf_str PINS_GPIOCHIP pins.h)
[ -n "$STATE_DIR" ] && [ -n "$GPIOCHIP" ] || die "cannot read SCALED_STATE_DIR / PINS_GPIOCHIP from config/"

if command -v systemctl >/dev/null && systemctl is-active --quiet bouquetd; then
    die "the bouquetd service is running and holds the GPIO lines: sudo systemctl stop bouquetd"
fi
pgrep -x bouquetd >/dev/null && die "a bouquetd is already running; stop it first"
[ -f "$STATE_DIR/calibration.bin" ] || die "$STATE_DIR/calibration.bin missing: run scaled --calibrate first"
[ -w "$STATE_DIR" ] || die "$STATE_DIR is not writable (scaled saves its baseline there): try sudo make soakcheck"
[ -r "$GPIOCHIP" ] && [ -w "$GPIOCHIP" ] || die "no access to $GPIOCHIP: join the gpio group or use sudo make soakcheck"

# ---- layout ----------------------------------------------------------------

OUT="$B/soak/$(date +%Y%m%d-%H%M%S)"
LOG="$OUT/bouquetd.log"
SUM="$OUT/summary.txt"
SAMPLES="$OUT/samples.tsv"
FAULTS="$OUT/faults.txt"
mkdir -p "$OUT/data" || die "mkdir $OUT/data failed"
# Sockets go in a short path: sun_path holds 108 bytes.
RUN=$(mktemp -d /tmp/bqsoak.XXXXXX) || die "mktemp failed"

BQ=""
STAMP=""
cleanup() {
    if [ -n "$BQ" ] && kill -0 "$BQ" 2>/dev/null; then
        kill -TERM "$BQ"
        wait "$BQ"
    fi
    [ -n "$STAMP" ] && wait "$STAMP" 2>/dev/null
    rm -rf "$RUN"
}
trap cleanup EXIT
trap 'echo "soakcheck: interrupted" >&2; exit 2' INT TERM

# ---- run -------------------------------------------------------------------

mkfifo "$RUN/log.fifo" || die "mkfifo failed"
stamp <"$RUN/log.fifo" >"$LOG" &
STAMP=$!
"$B/bouquetd" --bindir "$B" --rundir "$RUN" --datadir "$OUT/data" \
    --only logd,logicd,scaled,pird >"$RUN/log.fifo" 2>&1 &
BQ=$!
START=$EPOCHSECONDS
echo "soakcheck: bouquetd pid $BQ, ${SOAK_SECS} s, evidence in $OUT"

sample_header
declare -A KILL_PID KILL_LINE

# Wait for READY (logd and logicd heartbeating).
READY_AFTER=-1
while ((EPOCHSECONDS - START <= READY_SECS)) && kill -0 "$BQ" 2>/dev/null; do
    if grep -q 'supervisor: ready$' "$LOG"; then
        READY_AFTER=$((EPOCHSECONDS - START))
        break
    fi
    sleep 1
done

KILL1=$((SOAK_SECS / 3))
KILL2=$((2 * SOAK_SECS / 3))
done1=0 done2=0 died=0
next_sample=$EPOCHSECONDS
while ((EPOCHSECONDS - START < SOAK_SECS)); do
    if ! kill -0 "$BQ" 2>/dev/null; then
        died=1
        break
    fi
    elapsed=$((EPOCHSECONDS - START))
    if ((!done1 && elapsed >= KILL1)); then
        inject scaled
        done1=1
    fi
    if ((!done2 && elapsed >= KILL2)); then
        inject pird
        done2=1
    fi
    if ((EPOCHSECONDS >= next_sample)); then
        sample
        next_sample=$((next_sample + SAMPLE_SECS))
    fi
    sleep 1
done

STOP_LINE=0
BQ_RC=-1
if ((!died)); then
    sample
    STOP_LINE=$(wc -l <"$LOG")
    echo "soakcheck: stopping bouquetd"
    kill -TERM "$BQ"
fi
wait "$BQ"
BQ_RC=$?
BQ=""
wait "$STAMP" # the log is complete once every writer has closed the fifo
STAMP=""

# ---- checks ----------------------------------------------------------------

FAILS=0
: >"$SUM"

if ((READY_AFTER >= 0)); then
    pass "ready ${READY_AFTER} s after start (limit ${READY_SECS} s)"
    evidence "$(in_order 0 'supervisor: ready$')"
else
    fail "no 'supervisor: ready' within ${READY_SECS} s"
fi

if ((died)); then
    fail "bouquetd exited on its own after $((EPOCHSECONDS - START)) s (code $BQ_RC)"
else
    pass "bouquetd ran the full ${SOAK_SECS} s"
fi

check_faults
check_no_loss

if ((died)); then
    fail "no clean shutdown: bouquetd was already gone"
else
    if ((BQ_RC == 0)); then pass "bouquetd exited 0 on SIGTERM"; else fail "bouquetd exited $BQ_RC on SIGTERM"; fi
    check_stop_order "$STOP_LINE"
fi
segs=$(find "$OUT/data" -name 'seg-*.log' -size +0 | wc -l)
if ((segs > 0)); then pass "logd wrote $segs non-empty segment(s) to data/"; else fail "no logd segments in data/"; fi

check_stability

{
    echo
    printf '%s\n' "$TABLE"
    echo
    echo "faults injected:"
    sed 's/^/  /' "$FAULTS"
    echo
    echo "$FAILS check(s) failed; ${SOAK_SECS} s soak, evidence in $OUT"
} | tee -a "$SUM"

((FAILS == 0))
