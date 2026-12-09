#!/usr/bin/env bash
#
# pollbench.sh BUILD_DIR: evaluation #4, interrupt-driven vs polling pird.
# Run it through `make pollbench`, which starts it as root under systemd-run.
# Follow it with: journalctl -u bouquet-pollbench -f
#
# Wiring first: unplug the PIR's plug and jumper pin 13 (GPIO27) to pin 15
# (GPIO22); see config/pins.h. pirbench checks the jumper before each run.
#
# The box is stopped for the bench (pird owns the PIR line) and put back into
# service at the end, however the bench ends. For each mode in BENCH_MODES:
#   idle     pird alone for BENCH_IDLE_SECS: CPU %, wakeups/s, mean idle time
#   latency  BENCH_PULSES pulses with the CPU idle, then with every core busy
#
# Evidence in BENCH_OUT (default <project>/pollbench/, never overwritten):
#   meta.txt                      commit, binaries, kernel, CPU, pins, modes
#   idle.tsv                      one row per mode
#   latency-<mode>-<cpu>.tsv      pirbench's rows, one per pulse
#   REPORT.md                     method, data, results vs DESIGN.md #4, conclusion
#   plots/                        bench-latency.svg, bench-idle.svg
#
# Environment: BENCH_MODES ("irq poll=1 poll=10 poll=50"), BENCH_PULSES (200),
# BENCH_IDLE_SECS (300), BENCH_OUT, BENCH_USER (owner of the output).
# Exit: 0 every run completed, 1 a run failed, 2 could not start.

set -u

B=${1:?usage: pollbench.sh BUILD_DIR}
ROOT=$(cd "$B/.." && pwd)
OUT=${BENCH_OUT:-$ROOT/pollbench}
MODES=${BENCH_MODES:-irq poll=1 poll=10 poll=50}
PULSES=${BENCH_PULSES:-200}
IDLE_SECS=${BENCH_IDLE_SECS:-300}
BENCH_USER=${BENCH_USER:-}
WARMUP_SECS=10
HIGH_MS=200
LOW_MS=800
SOAK_NAME=pollbench
DEBOUNCE_MS=$(sed -n "s/^#define PIR_DEBOUNCE_MS \([0-9]*\).*/\1/p" "$ROOT/config/sensor_config.h")
CTL="$B/bouquetctl"

# shellcheck source=tools/soaklib.sh
. "$ROOT/tools/soaklib.sh" # load_start / load_stop

die() {
    echo "pollbench: $*" >&2
    exit 2
}

# ---- preflight ---------------------------------------------------------------

[ "$(uname -s)" = Linux ] || die "needs Linux (the Pi)"
((BASH_VERSINFO[0] >= 5)) || die "needs bash 5 or newer"
[ "$(id -u)" -eq 0 ] || die "needs root: run it with make pollbench"
for n in pird pirbench bouquetctl; do
    [ -x "$B/$n" ] || die "$B/$n is missing: make && make pirbench"
done
[[ $PULSES =~ ^[0-9]+$ ]] && ((PULSES > 0)) || die "BENCH_PULSES must be a positive number"
[[ $IDLE_SECS =~ ^[0-9]+$ ]] && ((IDLE_SECS >= 10)) || die "BENCH_IDLE_SECS must be >= 10"
for m in $MODES; do
    [[ $m =~ ^(irq|poll=[0-9]+)$ ]] || die "bad mode '$m' (irq or poll=MS)"
done
[ -e "$OUT" ] && die "$OUT already exists; evidence is never overwritten (move it, or set BENCH_OUT)"
mkdir -p "$OUT" || die "mkdir $OUT failed"

HZ=$(getconf CLK_TCK)
LOAD_PIDS=()
BOX_STOPPED=0

cleanup() {
    load_stop
    if ((BOX_STOPPED)); then
        echo "pollbench: putting the box back into service"
        "$CTL" start core || echo "pollbench: bouquetctl start core FAILED: start it by hand" >&2
    fi
    [ -n "$BENCH_USER" ] && chown -R "$BENCH_USER:$(id -gn "$BENCH_USER")" "$OUT"
}
trap cleanup EXIT
trap 'echo "pollbench: interrupted" >&2; exit 1' INT TERM

{
    echo "started   $(date '+%F %T %z')"
    echo "host      $(uname -a)"
    echo "cpu       $(nproc) cores, $(awk -F': ' '/^(model name|Model)/ { print $2; exit }' /proc/cpuinfo)"
    echo "commit    $(git -c safe.directory="$ROOT" -C "$ROOT" rev-parse HEAD 2>/dev/null)"
    echo "binaries  $(cd "$B" && sha256sum pird pirbench | tr '\n' ' ')"
    echo "modes     $MODES"
    echo "pulses    $PULSES per run, ${HIGH_MS} ms active then ${LOW_MS} ms inactive"
    echo "idle      ${IDLE_SECS} s per mode after ${WARMUP_SECS} s warmup"
    echo "wiring    GPIO27 (pin 13) -> GPIO22 (pin 15), PIR unplugged (config/pins.h)"
} >"$OUT/meta.txt"

echo "pollbench: stopping the core (pird owns the PIR line)"
"$CTL" stop core || die "bouquetctl stop core failed"
BOX_STOPPED=1

# ---- measurements ------------------------------------------------------------

# pird alone with the line held inactive (pirbench --idle-secs), one row to idle.tsv.
measure_idle() {
    local mode=$1 args=() f="$OUT/.idle-$1.tsv"
    [ "$mode" = irq ] || args=(--poll "${mode#poll=}")
    "$B/pirbench" --pird "$B/pird" "${args[@]}" --idle-secs "$IDLE_SECS" --out "$f" || return $?
    awk -F'\t' -v m="$mode" -v hz="$HZ" 'NR == 2 {
        dt = $1; wake = $3
        printf "%s\t%.1f\t%.4f\t%.2f\t%s\t%d\t%.1f\n", m, dt, 100 * $2 / (dt * hz), wake / dt,
            (wake > 0 ? sprintf("%.1f", 1000 * dt / wake) : "-"), $4, ($6 > 0 ? 100 - 100 * $5 / $6 : 0)
    }' "$f" >>"$OUT/idle.tsv"
    rm -f "$f"
}

run_pulses() {
    local mode=$1 cpu=$2 args=()
    [ "$mode" = irq ] || args=(--poll "${mode#poll=}")
    "$B/pirbench" --pird "$B/pird" "${args[@]}" --pulses "$PULSES" --high-ms "$HIGH_MS" \
        --low-ms "$LOW_MS" --out "$OUT/latency-$mode-$cpu.tsv"
}

FAILED=0
printf 'mode\tsecs\tcpu_pct\twakeups_per_s\tmean_idle_ms\tinvol_switches\tsys_idle_pct\n' >"$OUT/idle.tsv"
for mode in $MODES; do
    echo "pollbench: $mode: idle ${IDLE_SECS} s"
    measure_idle "$mode"
    rc=$?
    ((rc == 3)) && exit 1 # wiring: nothing else can work
    ((rc == 0)) || { echo "pollbench: $mode idle run failed" >&2; FAILED=1; }
    echo "pollbench: $mode: $PULSES pulses, CPU idle"
    run_pulses "$mode" idle
    rc=$?
    ((rc == 3)) && exit 1 # wiring: nothing else can work
    ((rc == 0)) || FAILED=1
    echo "pollbench: $mode: $PULSES pulses, every core busy"
    load_start
    run_pulses "$mode" loaded || FAILED=1
    load_stop
done

# ---- report ------------------------------------------------------------------

# n missed double min p50 p90 p99 max (detect_ms), p50 max (stamp_ms) for one file.
lat_stats() {
    local f=$1 det stamp
    det=$(awk -F'\t' 'NR > 1 && $6 != "missed" { print $4 }' "$f" | sort -g)
    stamp=$(awk -F'\t' 'NR > 1 && $5 != "-" { print $5 }' "$f" | sort -g)
    awk -F'\t' -v det="$det" -v stamp="$stamp" '
        function rank(n, p,   r) { r = p * n; return (r > int(r)) ? int(r) + 1 : (r < 1 ? 1 : int(r)) }
        NR > 1 { n++; if ($6 == "missed") mi++; if ($6 == "double") db++ }
        END {
            k = split(det, d, "\n"); s = split(stamp, t, "\n")
            if (det == "") k = 0
            if (stamp == "") s = 0
            p99 = k >= 100 ? sprintf("%.2f", d[rank(k, 0.99)]) : "n/a"
            if (k) printf "%d | %d | %d | %.2f | %.2f | %.2f | %s | %.2f | %s | %s", n, mi, db,
                d[1], d[rank(k, 0.5)], d[rank(k, 0.9)], p99, d[k], s ? t[rank(s, 0.5)] : "-", s ? t[s] : "-"
            else printf "%d | %d | %d | - | - | - | - | - | - | -", n, mi, db
        }' "$f"
}

idle_col() { awk -F'\t' -v m="$1" -v c="$2" '$1 == m { print $c }' "$OUT/idle.tsv"; }
p50_of() { lat_stats "$1" | awk -F' [|] ' '{ print $5 }'; }

{
    echo "# Interrupt-driven vs polling PIR input (DESIGN.md evaluation #4)"
    echo
    echo "## Method"
    echo
    echo "- **Question.** Mechanism 1 is interrupt-driven I/O: \`pird\` blocks in \`poll()\` on the libgpiod edge"
    echo "  fd and the kernel timestamps every edge. The alternative is reading the line on a timer"
    echo "  (\`pird --poll=MS\`, the comparison build). What does each cost when nothing happens, and how"
    echo "  fast does each see a deposit?"
    echo "- **Setup.** $(sed -n 's/^cpu *//p' "$OUT/meta.txt"); $(uname -sr). The PIR is unplugged and GPIO27"
    echo "  (pin 13) drives its input, GPIO22 (pin 15), through a jumper, so every edge has a known time."
    echo "  bouquetd is stopped; \`pird --stdout\` runs alone. Modes: $MODES."
    echo "- **Idle.** pird runs ${IDLE_SECS} s (after ${WARMUP_SECS} s warmup) with the line inactive. From"
    echo "  \`/proc/<pid>/stat\` and \`/proc/<pid>/status\`: CPU % (of one core), wakeups/s (voluntary"
    echo "  context switches: each is one sleep ended by a wakeup), mean idle time (wall time / wakeups);"
    echo "  system idle % from \`/proc/stat\`."
    echo "- **Latency.** \`pirbench\` sends $PULSES pulses (${HIGH_MS} ms active, ${LOW_MS} ms inactive) per run,"
    echo "  once with the CPU idle and once with one busy loop per core (as in the soak's loaded phases)."
    echo "  *detect* = CLOCK_MONOTONIC just before driving the line -> pirbench reads pird's DEPOSIT line"
    echo "  (includes pird's ${DEBOUNCE_MS} ms debounce in every mode). *stamp* = that time -> the event time pird"
    echo "  recorded (ms resolution): how far the logged event time is from the real edge."
    echo
    echo "## Data"
    echo
    echo "### Idle cost"
    echo
    echo "| mode | CPU % | wakeups/s | mean idle (ms) | involuntary switches | system idle % |"
    echo "|---|---|---|---|---|---|"
    awk -F'\t' 'NR > 1 { printf "| %s | %s | %s | %s | %s | %s |\n", $1, $3, $4, $5, $6, $7 }' "$OUT/idle.tsv"
    echo
    echo "### Detection latency (ms)"
    echo
    echo "| mode | CPU | n | missed | double | min | p50 | p90 | p99 | max | stamp p50 | stamp max |"
    echo "|---|---|---|---|---|---|---|---|---|---|---|---|"
    for mode in $MODES; do
        for cpu in idle loaded; do
            f="$OUT/latency-$mode-$cpu.tsv"
            [ -f "$f" ] && echo "| $mode | $cpu | $(lat_stats "$f") |"
        done
    done
    echo
    echo "p99 is shown only with 100 or more detections. Raw rows: \`latency-<mode>-<cpu>.tsv\`."
    echo
    echo "## Results against DESIGN.md evaluation #4"
    echo
    irq_cpu=$(idle_col irq 3) irq_wk=$(idle_col irq 4)
    if [ -n "$irq_cpu" ]; then
        awk -v c="$irq_cpu" 'BEGIN { printf "- irq idle CPU %.4f%% (target: near 0%%, taken as < 0.1%%): %s\n", c, (c < 0.1 ? "**MET**" : "**NOT MET**") }'
    fi
    for mode in $MODES; do
        [ "$mode" = irq ] && continue
        wk=$(idle_col "$mode" 4)
        [ -n "$wk" ] && [ -n "$irq_wk" ] && awk -v m="$mode" -v w="$wk" -v i="$irq_wk" 'BEGIN {
            r = i > 0 ? w / i : 0
            printf "- %s makes %.0fx the wakeups of irq (%.2f vs %.2f /s; target >= 10x): %s\n", m, r, w, i, (r >= 10 ? "**MET**" : "**NOT MET**") }'
        a=$(p50_of "$OUT/latency-irq-idle.tsv" 2>/dev/null) b=$(p50_of "$OUT/latency-$mode-idle.tsv" 2>/dev/null)
        [[ $a =~ ^[0-9.]+$ && $b =~ ^[0-9.]+$ ]] && awk -v m="$mode" -v a="$a" -v b="$b" \
            'BEGIN { printf "- %s detects %+.2f ms later than irq at p50, CPU idle (%.2f vs %.2f ms)\n", m, b - a, b, a }'
    done
    echo
    echo "## Conclusion"
    echo
    echo "_To be written from the data above._"
} >"$OUT/REPORT.md"

if command -v python3 >/dev/null && python3 -I "$ROOT/tools/plot_soak.py" --bench "$OUT"; then
    :
else
    echo "pollbench: plots not drawn (python3 missing or plot_soak.py failed)" >&2
    FAILED=1
fi

echo "pollbench: done, report in $OUT/REPORT.md"
exit $FAILED
