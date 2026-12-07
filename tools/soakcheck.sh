#!/usr/bin/env bash
#
# soakcheck.sh BUILD_DIR: a 1-hour miniature of the 48 h soak, on the Pi with
# live sensors. Run it through `make soakcheck [SOAK_SECS=3600]`.
#
# Runs bouquetd with logd, logicd, scaled and pird for SOAK_SECS, kill -9s
# scaled at 1/3 and pird at 2/3, samples RSS and fd counts every 60 s, stops
# bouquetd with SIGTERM, then checks the log for detection, restart and recovery
# (DESIGN.md rows 9 and 1, evaluation #9). Evidence goes to BUILD_DIR/soak/<time>/:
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
SAMPLE_SECS=60
READY_SECS=60 # hard constraint: heartbeat within 60 s of start
ROOT=$(cd "$B/.." && pwd)
SRC_PIRD=0   # SM_SRC_PIRD, src/ipc/msg.h
SRC_SCALED=1 # SM_SRC_SCALED

die() {
    echo "soakcheck: $*" >&2
    exit 2
}

# Values the daemons were built with; pins and paths live only in config/.
conf_str() {
    sed -n "s/^#define $1 \"\(.*\)\".*/\1/p" "$ROOT/config/$2"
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

# The daemons don't timestamp their lines; stamp each with the wall clock.
stamp() {
    local line
    while IFS= read -r line; do
        printf '%(%F %T)T %s\n' -1 "$line"
    done
}

# ---- run -------------------------------------------------------------------

mkfifo "$RUN/log.fifo" || die "mkfifo failed"
stamp <"$RUN/log.fifo" >"$LOG" &
STAMP=$!
"$B/bouquetd" --bindir "$B" --rundir "$RUN" --datadir "$OUT/data" \
    --only logd,logicd,scaled,pird >"$RUN/log.fifo" 2>&1 &
BQ=$!
START=$EPOCHSECONDS
echo "soakcheck: bouquetd pid $BQ, ${SOAK_SECS} s, evidence in $OUT"

child_pid() {
    pgrep -P "$BQ" -x "$1" | head -n1
}

printf 'epoch\tname\tpid\trss_kb\tfds\twrite_bytes\tzombies\n' >"$SAMPLES"
printf 'wall\tepoch\tname\tpid\tlog_line\n' >"$FAULTS"

sample() {
    local now=$EPOCHSECONDS zombies name pid rss fds wb
    zombies=$(ps --ppid "$BQ" -o stat= 2>/dev/null | grep -c '^Z')
    for name in bouquetd logd logicd scaled pird; do
        if [ "$name" = bouquetd ]; then pid=$BQ; else pid=$(child_pid "$name"); fi
        rss=- fds=- wb=-
        if [ -n "$pid" ] && [ -d "/proc/$pid" ]; then
            rss=$(awk '/^VmRSS:/ { print $2 }' "/proc/$pid/status" 2>/dev/null)
            fds=$(ls "/proc/$pid/fd" 2>/dev/null | wc -l)
            wb=$(awk '/^write_bytes:/ { print $2 }' "/proc/$pid/io" 2>/dev/null)
        fi
        printf '%s\t%s\t%s\t%s\t%s\t%s\t%s\n' "$now" "$name" "${pid:--}" "${rss:--}" \
            "$fds" "${wb:--}" "$zombies" >>"$SAMPLES"
    done
}

declare -A KILL_PID KILL_LINE
inject() {
    local name=$1 pid line
    pid=$(child_pid "$name")
    if [ -z "$pid" ]; then
        echo "soakcheck: $name is not running at its fault time" >&2
        return
    fi
    line=$(wc -l <"$LOG")
    kill -9 "$pid"
    KILL_PID[$name]=$pid
    KILL_LINE[$name]=$line
    printf '%(%F %T)T\t%s\t%s\t%s\t%s\n' -1 "$EPOCHSECONDS" "$name" "$pid" "$line" >>"$FAULTS"
    echo "soakcheck: kill -9 $name pid $pid"
}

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
pass() { printf 'PASS  %s\n' "$*" | tee -a "$SUM"; }
fail() {
    printf 'FAIL  %s\n' "$*" | tee -a "$SUM"
    FAILS=$((FAILS + 1))
}
evidence() { [ -n "$1" ] && printf '%s\n' "$1" | sed 's/^/        /' >>"$SUM"; }

# Prints "NR: line" for lines after line START that match each ERE in turn.
# Fails unless every pattern matched, in order.
in_order() {
    local start=$1
    shift
    local IFS=$'\034'
    PATS="$*" awk -v start="$start" '
        BEGIN { n = split(ENVIRON["PATS"], p, "\034"); i = 1 }
        NR > start && i <= n && $0 ~ p[i] { print NR ": " $0; i++ }
        END { exit i <= n }' "$LOG"
}

# 1. Ready within 60 s.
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

# 2-5. Each injected fault: detected, restarted, back up, sensor recovered.
check_fault() {
    local name=$1 src=$2 old=${KILL_PID[$1]:-} line=${KILL_LINE[$1]:-} out new
    if [ -z "$old" ]; then
        fail "$name: fault not injected (not running at its fault time)"
        return
    fi
    if out=$(in_order "$line" \
        "supervisor: $name pid $old killed by signal 9" \
        "supervisor: $name: restart [0-9]+/" \
        "supervisor: $name pid [0-9]+ started"); then
        new=$(printf '%s\n' "$out" | tail -n1 | sed -E 's/.* pid ([0-9]+) started.*/\1/')
        local up
        if [ "$new" != "$old" ] && up=$(in_order "$line" "supervisor: $name pid $new up$"); then
            pass "$name pid $old killed -> restarted as pid $new and up"
            evidence "$out"$'\n'"$up"
        else
            fail "$name restarted as pid $new but never reported up"
            evidence "$out"
        fi
    else
        fail "$name pid $old: supervisor restart sequence incomplete"
        evidence "$out"
    fi

    if out=$(in_order "$line" "logicd: sensor $src faulted [(]reason 1[)]" "logicd: sensor $src healthy$"); then
        pass "logicd marked $name (sensor $src) faulted while down, healthy after"
    else
        fail "logicd did not log sensor $src faulted -> healthy after the $name kill"
    fi
    evidence "$out"
}

check_fault scaled "$SRC_SCALED"
if out=$(in_order "${KILL_LINE[scaled]:-0}" \
    'scaled: INFO saved baseline -?[0-9]+ g' \
    'scaled: (INFO no change|WARN [-+][0-9]+ g changed) while scaled was down' \
    'scaled: INFO sensor checked, sending SENSOR_OK'); then
    pass "scaled picked up from its saved baseline after the restart"
else
    fail "scaled did not restore its saved baseline and report SENSOR_OK after the restart"
fi
evidence "$out"

check_fault pird "$SRC_PIRD"
if out=$(in_order "${KILL_LINE[pird]:-0}" 'pird: INFO sensor checked, sending SENSOR_OK'); then
    pass "pird sent SENSOR_OK again after the restart"
else
    fail "pird did not report SENSOR_OK after the restart"
fi
evidence "$out"

# 6. Nothing lost on the way to the log; nobody stormed into OFFLINE.
bad=$(grep -E 'logicd: sensor [0-9]+: seq .* lost|logd: (log write failed|sync on close failed|flush failed)|-> OFFLINE' "$LOG")
if [ -z "$bad" ]; then
    pass "no lost sensor messages, logd write/sync errors or OFFLINE children"
else
    fail "lost messages, logd errors or OFFLINE children"
    evidence "$bad"
fi

# 7. Clean shutdown, in reverse start order, and a log on disk.
if ((died)); then
    fail "no clean shutdown: bouquetd was already gone"
else
    if ((BQ_RC == 0)); then pass "bouquetd exited 0 on SIGTERM"; else fail "bouquetd exited $BQ_RC on SIGTERM"; fi
    if out=$(in_order "$STOP_LINE" \
        'supervisor: pird pid [0-9]+ stopped [(]exited with code 0[)]' \
        'supervisor: scaled pid [0-9]+ stopped [(]exited with code 0[)]' \
        'supervisor: logicd pid [0-9]+ stopped [(]exited with code 0[)]' \
        'supervisor: logd pid [0-9]+ stopped [(]exited with code 0[)]'); then
        pass "children stopped in reverse start order, each with exit 0"
    else
        fail "children did not all stop cleanly in reverse start order"
    fi
    evidence "$out"
fi
segs=$(find "$OUT/data" -name 'seg-*.log' -size +0 | wc -l)
if ((segs > 0)); then pass "logd wrote $segs non-empty segment(s) to data/"; else fail "no logd segments in data/"; fi

# 8. Stability: no zombies; fd counts flat per daemon (RSS reported only).
zmax=$(awk -F'\t' 'NR > 1 && $7 > m { m = $7 } END { print m + 0 }' "$SAMPLES")
if ((zmax == 0)); then pass "no zombie children in any sample"; else fail "up to $zmax zombie children seen"; fi

table=$(awk -F'\t' '
    NR > 1 && $5 != "-" && $5 != "" {
        if (!($2 in f)) { f[$2] = $5; r0[$2] = $4; w0[$2] = $6; order[++n] = $2 }
        l[$2] = $5; r1[$2] = $4; w1[$2] = $6
    }
    END {
        printf "%-9s %9s %9s %11s %11s %12s\n", "process", "fds@start", "fds@end", "rss_kb@start", "rss_kb@end", "bytes_written"
        for (i = 1; i <= n; i++) {
            k = order[i]
            wb = (w0[k] != "-" && w1[k] != "-") ? w1[k] - w0[k] : "-"
            printf "%-9s %9s %9s %11s %11s %12s\n", k, f[k], l[k], r0[k], r1[k], wb
            if (f[k] != l[k]) grew = grew " " k
        }
        if (grew != "") { print "FDS_CHANGED" grew; exit 1 }
    }' "$SAMPLES")
if [ $? -eq 0 ]; then
    pass "fd count flat for every process"
else
    fail "fd count changed:${table##*FDS_CHANGED}"
fi

{
    echo
    printf '%s\n' "$table" | grep -v '^FDS_CHANGED'
    echo
    echo "faults injected:"
    sed 's/^/  /' "$FAULTS"
    echo
    echo "$FAILS check(s) failed; ${SOAK_SECS} s soak, evidence in $OUT"
} | tee -a "$SUM"

((FAILS == 0))
