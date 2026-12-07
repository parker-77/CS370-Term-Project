#!/usr/bin/env bash
#
# soak48.sh BUILD_DIR: the 48 h soak, recorded as evidence. Run it through
# `make soak48`, which starts it as root under systemd-run so it outlives the
# SSH session. Follow it with: journalctl -u bouquet-soak48 -f
#
# Runs the INSTALLED box (bouquetd.service, watchdog and all) for SOAK_SECS,
# kill -9s scaled at 1/3 and pird at 2/3, samples RSS and fd counts every 60 s,
# stops the core so logd writes its SHUTDOWN record, then saves the raw log
# untouched next to readable copies and checks it (Design.md rows 1 and 9,
# evaluation #9). The box is put back into service at the end.
#
# Evidence in SOAK_OUT (default <project>/soak48/, never overwritten):
#
#   raw/            logd's seg-*.log and boot.state, byte-for-byte, + SHA256SUMS
#   journal.log     the daemons' text log, as journald recorded it
#   events.txt      every record in raw/, in plain English (bouquetctl events)
#   events.json     every record with every field (bouquetctl events --json)
#   log-health.json damaged records, gaps, recoveries in raw/
#   faults.txt      what was killed and when     samples.tsv  RSS, fds, bytes written
#   meta.txt        commit, binaries' sha256, host, where the old log was moved
#   heartbeats.txt  the startup line and every heartbeat line, from journal.log
#   phases.txt      CPU load phases: start end idle|loaded cpu_busy_pct
#   latency.txt     every "latency:" line from journal.log, with its epoch time
#   latency.tsv     one latency sample per row: epoch phase metric type ms
#   footprint.tsv   CPU % and RSS per sample, tagged with phase and steady state
#   plots/          rss.svg, cpu.svg, latency.svg (tools/plot_soak.py)
#   trials.txt      every decision record aligned with the staged trials: correct, misclassified, missed or extra
#   faults-report.md  per injected kill: what, when, what the system did, log excerpt
#   summary.txt     PASS/FAIL per check, with the lines that prove it
#
# Environment: SOAK_SECS (default 172800), SOAK_OUT, SOAK_USER (owner of the
# output), BINDIR (where make install put the binaries, default /usr/local/bin),
# SOAK_HB_SECS (the heartbeat log interval the binaries were built with, 3600),
# SOAK_LOAD_SECS (length of each CPU phase, 3600: idle, loaded, idle, ...).
# Exit: 0 all checks pass, 1 a check failed, 2 could not run.

set -u

B=${1:?usage: soak48.sh BUILD_DIR}
ROOT=$(cd "$B/.." && pwd)
SOAK_SECS=${SOAK_SECS:-172800}
OUT=${SOAK_OUT:-$ROOT/soak48}
SOAK_USER=${SOAK_USER:-}
BINDIR=${BINDIR:-/usr/local/bin}
SOAK_HB_SECS=${SOAK_HB_SECS:-3600}
SOAK_LOAD_SECS=${SOAK_LOAD_SECS:-3600}
SOAK_TRIALS=${SOAK_TRIALS:-PAID UNPAID PAID}
SOAK_NAME=soak48
UNIT=bouquetd.service
SAMPLE_SECS=60
READY_SECS=60 # hard constraint: heartbeat within 60 s of start
CTL="$B/bouquetctl"
MAX_RECORDS=10000000 # bouquetctl's upper limit; 48 h is ~1,100 records

# shellcheck source=tools/soaklib.sh
. "$ROOT/tools/soaklib.sh"

die() {
    echo "soak48: $*" >&2
    exit 2
}

main_pid() {
    systemctl show -p MainPID --value "$UNIT"
}

# Epoch seconds of a journal.log line (short-iso-precise: the first field).
line_epoch() {
    date -d "${1%% *}" +%s 2>/dev/null
}

# The timestamped startup line, then heartbeat log lines at least every
# SOAK_HB_SECS (+60 s slack) from startup to the stop: bouquetd's liveness and
# RSS per process, logicd's cumulative counts (Design.md row 19). Sets HB_TABLE.
check_startup_and_heartbeats() {
    local limit=$((SOAK_HB_SECS + 60)) line t prev worst n beats who label bad
    local hb="$OUT/heartbeats.txt"
    local startup_epoch=$START

    grep -E 'supervisor: (startup|heartbeat): |logicd: heartbeat: ' "$LOG" >"$hb"
    line=$(grep -m1 'supervisor: startup: ready ' "$LOG")
    if [ -n "$line" ]; then
        pass "timestamped startup at ${line%% *}"
        evidence "$line"
        startup_epoch=$(line_epoch "$line")
        startup_epoch=${startup_epoch:-$START}
    else
        fail "no 'supervisor: startup:' line"
    fi

    beats=0
    for who in 'supervisor: heartbeat: bouquetd pid ' 'logicd: heartbeat: '; do
        label=${who%%:*}
        [ "$label" = supervisor ] && label=bouquetd
        prev=$startup_epoch worst=0 n=0
        while IFS= read -r line; do
            t=$(line_epoch "$line")
            [ -n "$t" ] || continue
            ((t - prev > worst)) && worst=$((t - prev))
            prev=$t
            n=$((n + 1))
        done < <(grep -F "$who" "$hb")
        ((STOP_EPOCH - prev > worst)) && worst=$((STOP_EPOCH - prev))
        [ "$label" = bouquetd ] && beats=$n
        if ((n > 0 && worst <= limit)); then
            pass "$label heartbeat: $n lines, longest gap ${worst} s (limit ${limit} s) from startup to stop"
        else
            fail "$label heartbeat: $n lines, longest gap ${worst} s (limit ${limit} s)"
        fi
    done

    # Every bouquetd beat covers every child, with an RSS; never OFFLINE.
    bad=""
    for who in logd logicd scaled pird; do
        n=$(grep -c "supervisor: heartbeat: $who " "$hb")
        ((n == beats)) || bad="$bad $who:$n/$beats-lines"
    done
    if grep -qE 'supervisor: heartbeat: [a-z]+ (OFFLINE|pid [0-9]+ up for .*rss [?])' "$hb"; then
        bad="$bad OFFLINE-or-unread-RSS"
    fi
    if [ -z "$bad" ]; then
        pass "every heartbeat reports every process alive with its RSS"
    else
        fail "heartbeats incomplete:$bad"
        evidence "$(grep -E 'OFFLINE|rss [?]' "$hb")"
    fi
    n=$(grep -cE 'supervisor: heartbeat: [a-z]+ (pid [0-9]+ starting|restarting)' "$hb")
    ((n > 0)) && echo "note  $n heartbeat line(s) caught a child starting or restarting (startup, the injected kills)" | tee -a "$SUM"

    HB_TABLE=$(awk '
        match($0, /supervisor: heartbeat: [a-z]+ pid [0-9]+ .*rss [0-9]+ kB/) {
            split(substr($0, RSTART), w, " ")
            name = w[3]
            match($0, /rss [0-9]+ kB/)
            kb = substr($0, RSTART + 4, RLENGTH - 7) + 0
            if (!(name in first)) { first[name] = kb; order[++n] = name }
            last[name] = kb
        }
        END {
            printf "%-9s %12s %12s\n", "process", "rss_kb@first", "rss_kb@last"
            for (i = 1; i <= n; i++) printf "%-9s %12d %12d\n", order[i], first[order[i]], last[order[i]]
        }' "$hb")
    HB_LAST=$(grep -F 'logicd: heartbeat: ' "$hb" | tail -n1 | sed 's/.*logicd: heartbeat: //')
}

# ---- preflight: nothing is changed until all of this passes -----------------

[ "$(uname -s)" = Linux ] || die "needs Linux (the Pi)"
((BASH_VERSINFO[0] >= 5)) || die "needs bash 5 or newer"
[ "$(id -u)" -eq 0 ] || die "needs root: run it with make soak48"
[[ $SOAK_SECS =~ ^[0-9]+$ ]] && ((SOAK_SECS >= 180)) || die "SOAK_SECS must be a number >= 180"
[[ $SOAK_TRIALS =~ ^(PAID|UNPAID|UNKNOWN|DONATION)( (PAID|UNPAID|UNKNOWN|DONATION))*$ ]] ||
    die "SOAK_TRIALS must be decisions separated by spaces, e.g. \"PAID UNPAID PAID\""
[[ $SOAK_LOAD_SECS =~ ^[0-9]+$ ]] && ((SOAK_LOAD_SECS >= 60)) || die "SOAK_LOAD_SECS must be a number >= 60"
command -v systemctl >/dev/null && command -v journalctl >/dev/null || die "needs systemd"
systemctl cat "$UNIT" >/dev/null 2>&1 || die "$UNIT is not installed: sudo make install"
for n in bouquetd logd logicd scaled pird bouquetctl; do
    [ -x "$B/$n" ] || die "$B/$n is missing; run make"
    cmp -s "$B/$n" "$BINDIR/$n" ||
        die "$BINDIR/$n differs from $B/$n: sudo make install install-ui, so the soak tests this commit"
done

DATA=$(conf_str LOG_DEFAULT_DIR log_config.h)
STATE_DIR=$(conf_str SCALED_STATE_DIR sensor_config.h)
[ -n "$DATA" ] && [ -n "$STATE_DIR" ] || die "cannot read LOG_DEFAULT_DIR / SCALED_STATE_DIR from config/"
[ -d "$DATA" ] || die "$DATA does not exist"
[ -f "$STATE_DIR/calibration.bin" ] || die "$STATE_DIR/calibration.bin missing: run scaled --calibrate first"
journalctl -u "$UNIT" -n 1 --no-pager >/dev/null 2>&1 || die "journalctl -u $UNIT does not work"
if ! systemctl is-active --quiet "$UNIT" && pgrep -x bouquetd >/dev/null; then
    die "a hand-started bouquetd is running (make run or soakcheck?); stop it first"
fi
[ -e "$OUT" ] && die "$OUT already exists; evidence is never overwritten (move it, or set SOAK48_OUT)"

# ---- layout ----------------------------------------------------------------

mkdir -p "$OUT/raw" || die "mkdir $OUT/raw failed"
LOG="$OUT/journal.log"
SUM="$OUT/summary.txt"
SAMPLES="$OUT/samples.tsv"
FAULTS="$OUT/faults.txt"
META="$OUT/meta.txt"
RECS="$OUT/.records.tsv" # scratch: wall, type, value per record; removed at exit
PHASES="$OUT/phases.txt"
LATIN="$OUT/latency.txt"
LATTSV="$OUT/latency.tsv"
LOAD_PIDS=()
REPORT_DIR=$OUT # per-kill results for faults-report.md; scratch files removed at exit
CUR_KILL=""

FOLLOW=""
cleanup() {
    rm -f "$OUT"/.report-*
    load_stop # a failed soak never leaves the CPU loaded
    if [ -n "$FOLLOW" ]; then
        kill "$FOLLOW" 2>/dev/null
        wait "$FOLLOW" 2>/dev/null
    fi
    rm -f "$RECS"
    if [ -n "$SOAK_USER" ]; then
        chown -R "$SOAK_USER:$(id -gn "$SOAK_USER")" "$OUT"
    fi
}
trap cleanup EXIT
trap 'echo "soak48: interrupted; the box is left as it is" >&2; exit 2' INT TERM

{
    echo "started   $(date '+%F %T %z')"
    echo "soak_secs $SOAK_SECS"
    echo "load_secs $SOAK_LOAD_SECS (CPU phases: idle, loaded, ...; $(nproc) busy loops when loaded)"
    echo "host      $(uname -a)"
    echo "commit    $(git -c safe.directory="$ROOT" -C "$ROOT" rev-parse HEAD 2>/dev/null)"
    echo "worktree  (git status --short; empty = clean)"
    git -c safe.directory="$ROOT" -C "$ROOT" status --short 2>/dev/null | sed 's/^/  /'
    echo "binaries  (installed in $BINDIR, identical to build/)"
    (cd "$BINDIR" && sha256sum bouquetd logd logicd scaled pird bouquetctl) | sed 's/^/  /'
} >"$META"

# ---- a clean starting log --------------------------------------------------

echo "soak48: stopping the core to start a fresh log"
"$CTL" stop core || die "bouquetctl stop core failed"
shopt -s nullglob
old_segs=("$DATA"/seg-*.log)
shopt -u nullglob
if ((${#old_segs[@]} > 0)); then
    ARCHIVE="$DATA/pre-soak48-$(date +%Y%m%d-%H%M%S)"
    mkdir "$ARCHIVE" && mv -- "${old_segs[@]}" "$ARCHIVE/" ||
        die "could not move the old log to $ARCHIVE; the core is stopped: sudo bouquetctl start"
    echo "old log   ${#old_segs[@]} segment(s) moved to $ARCHIVE (kept, not deleted)" >>"$META"
else
    echo "old log   none" >>"$META"
fi

# ---- run -------------------------------------------------------------------

# Follow from now on, so journald rotation can never lose a line of the soak.
sleep 1 # the stop above stays out of this run's journal (--since has 1 s resolution)
SINCE=$(date '+%F %T')
journalctl -u "$UNIT" -f -o short-iso-precise --no-pager --since "$SINCE" >"$LOG" 2>&1 &
FOLLOW=$!
sleep 1

START=$EPOCHSECONDS
: >"$PHASES"
phase_begin idle
"$CTL" start core || die "bouquetctl start core failed; see $LOG"
BQ=$(main_pid)
BQ_FIRST=$BQ
NRESTARTS0=$(systemctl show -p NRestarts --value "$UNIT")
echo "soak48: bouquetd pid $BQ, ${SOAK_SECS} s, evidence in $OUT"
echo "bouquetd  pid $BQ" >>"$META"

sample_header
declare -A KILL_PID KILL_LINE
BQ_PIDS=$BQ # every MainPID seen; more than one means bouquetd itself was restarted

READY_AFTER=-1
while ((EPOCHSECONDS - START <= READY_SECS)); do
    if grep -q 'supervisor: ready$' "$LOG"; then
        READY_AFTER=$((EPOCHSECONDS - START))
        break
    fi
    sleep 1
done

# One kill -9 at each fifth of the run (Design.md rows 9, 22, 23).
KILL_ORDER=(scaled pird logicd logd)
declare -A KILL_AT
for i in "${!KILL_ORDER[@]}"; do
    KILL_AT[${KILL_ORDER[$i]}]=$(((i + 1) * SOAK_SECS / 5))
done
{
    echo "kills     (avoid staged trials within 3 min of each; a logicd kill loses a take in progress)"
    for n in "${KILL_ORDER[@]}"; do
        printf '  kill -9 %-7s at %s\n' "$n" "$(date -d "@$((START + KILL_AT[$n]))" '+%F %T')"
    done
    echo "trials    expected decisions, in order: $SOAK_TRIALS"
} | tee -a "$META"
declare -A KILL_DONE
next_sample=$EPOCHSECONDS
while ((EPOCHSECONDS - START < SOAK_SECS)); do
    cur=$(main_pid)
    if [ "$cur" != "$BQ" ]; then
        # Keep going: the raw log of a 48 h run is worth having either way.
        echo "soak48: bouquetd MainPID changed $BQ -> $cur" >&2
        BQ=$cur
        BQ_PIDS="$BQ_PIDS $cur"
    fi
    if [ "$BQ" != 0 ]; then
        elapsed=$((EPOCHSECONDS - START))
        for n in "${KILL_ORDER[@]}"; do
            if [ -z "${KILL_DONE[$n]:-}" ] && ((elapsed >= KILL_AT[$n])); then
                inject "$n"
                KILL_DONE[$n]=1
            fi
        done
        if (((elapsed / SOAK_LOAD_SECS) % 2 == 1)); then want=loaded; else want=idle; fi
        [ "$want" = "$PHASE_KIND" ] || phase_begin "$want"
        if ((EPOCHSECONDS >= next_sample)); then
            sample
            next_sample=$((next_sample + SAMPLE_SECS))
        fi
    fi
    sleep 1
done

# ---- stop, save the raw log, back into service -----------------------------

sample
phase_end
NRESTARTS1=$(systemctl show -p NRestarts --value "$UNIT")
STOP_LINE=$(wc -l <"$LOG")
STOP_EPOCH=$EPOCHSECONDS
echo "soak48: stopping the core"
"$CTL" stop core
STOP_RC=$?
RESULT=$(systemctl show -p Result --value "$UNIT")
# Let the follower catch the last stop lines before ending it.
for _ in $(seq 30); do
    in_order "$STOP_LINE" 'supervisor: logd pid [0-9]+ stopped' >/dev/null && break
    sleep 1
done
sleep 1
kill "$FOLLOW" 2>/dev/null
wait "$FOLLOW" 2>/dev/null
FOLLOW=""

cp -p "$DATA"/seg-*.log "$DATA/boot.state" "$OUT/raw/"
COPY_RC=$?
(cd "$DATA" && sha256sum seg-*.log boot.state) >"$OUT/raw/SHA256SUMS"
(cd "$OUT/raw" && sha256sum -c --quiet SHA256SUMS)
HASH_RC=$?

echo "soak48: putting the box back into service"
"$CTL" start core
RESTART_RC=$?
echo "finished  $(date '+%F %T %z')" >>"$META"

# Readable copies, made from the saved bytes in raw/.
"$CTL" events --data-dir "$OUT/raw" -n "$MAX_RECORDS" --max-records "$MAX_RECORDS" >"$OUT/events.txt"
EV_RC=$?
"$CTL" events --data-dir "$OUT/raw" -n "$MAX_RECORDS" --max-records "$MAX_RECORDS" --json >"$OUT/events.json"
EVJ_RC=$?
"$CTL" health --data-dir "$OUT/raw" --max-records "$MAX_RECORDS" --json >"$OUT/log-health.json"
HEALTH_RC=$?

# ---- checks ----------------------------------------------------------------

FAILS=0
: >"$SUM"

if ((READY_AFTER >= 0)); then
    pass "ready ${READY_AFTER} s after start (limit ${READY_SECS} s)"
    evidence "$(in_order 0 'supervisor: ready$')"
else
    fail "no 'supervisor: ready' within ${READY_SECS} s"
fi

if [ "$BQ_PIDS" = "$BQ_FIRST" ] && [ "$NRESTARTS0" = "$NRESTARTS1" ]; then
    pass "bouquetd pid $BQ_FIRST ran the whole ${SOAK_SECS} s; systemd never restarted it (NRestarts $NRESTARTS1)"
else
    fail "bouquetd itself was restarted: pids $BQ_PIDS, NRestarts $NRESTARTS0 -> $NRESTARTS1"
fi

check_faults
check_no_loss
check_startup_and_heartbeats

# Latency samples, tagged with the CPU phase they fell in. Taken from
# journal.log (followed live, so rotation cannot lose them); one date call.
grep -F ' latency: ' "$LOG" >"$OUT/.lat-lines"
cut -d' ' -f1 "$OUT/.lat-lines" | date -f - +%s.%N | paste - "$OUT/.lat-lines" >"$LATIN"
rm -f "$OUT/.lat-lines"
check_phases
check_latency "$LATIN" "$LATTSV"

if ((STOP_RC == 0)) && [ "$RESULT" = success ]; then
    pass "the core stopped cleanly (systemd Result=$RESULT)"
else
    fail "the core did not stop cleanly (bouquetctl rc $STOP_RC, Result=$RESULT)"
fi
check_stop_order "$STOP_LINE"

nsegs=$(find "$OUT/raw" -name 'seg-*.log' | wc -l)
if ((COPY_RC == 0 && HASH_RC == 0 && nsegs > 0)); then
    pass "raw log saved: $nsegs segment(s) + boot.state, sha256 identical to $DATA"
else
    fail "raw log copy failed or differs from $DATA (cp rc $COPY_RC, sha256 rc $HASH_RC)"
fi
if ((EV_RC == 0 && EVJ_RC == 0 && HEALTH_RC == 0)); then
    pass "decoded events.txt, events.json and log-health.json from raw/"
else
    fail "bouquetctl could not decode raw/ (events rc $EV_RC, json rc $EVJ_RC, health rc $HEALTH_RC)"
fi

# The records themselves: each kill shows as SENSOR_FAULT then SENSOR_OK from
# that sensor (logicd, src/logic/logicd.c); the run ends in SHUTDOWN (logd).
awk '/"age_exact":/ { t = ""; v = "" }
     /^ *"type": /   { t = $2; gsub(/[",]/, "", t) }
     /^ *"value": /  { v = $2; gsub(/,/, "", v) }
     /^ *"wall_s": / { w = $2; gsub(/,/, "", w); if (t != "") print w "\t" t "\t" v; t = "" }' \
    "$OUT/events.json" >"$RECS"
nrecs=$(wc -l <"$RECS")
check_records() {
    local name=$1 src=$2 when hit
    when=$(awk -F'\t' -v n="$name" '$3 == n { print $2 }' "$FAULTS")
    if [ -z "$when" ]; then
        fail "$name: no fault time, so no records to check"
        return
    fi
    if hit=$(awk -F'\t' -v k="$when" -v src="$src" '
        !f && $2 == "SENSOR_FAULT" && $1 >= k - 1 && $1 <= k + 60 { f = $0; next }
        f && $2 == "SENSOR_OK" && $3 == src { print f; print; ok = 1; exit }
        END { exit !ok }' "$RECS"); then
        pass "logd records: SENSOR_FAULT after the $name kill, then SENSOR_OK from sensor $src"
        evidence "$hit"
    else
        fail "logd records lack SENSOR_FAULT -> SENSOR_OK (sensor $src) after the $name kill"
    fi
}
CUR_KILL=scaled check_records scaled "$SRC_SCALED"
CUR_KILL=pird check_records pird "$SRC_PIRD"
check_fault_logicd
check_fault_logd
check_trials "$OUT/trials.txt"
last=$(tail -n1 "$RECS" | cut -f2)
if [ "$last" = SHUTDOWN ]; then
    pass "the log's last record is SHUTDOWN ($nrecs records decoded)"
else
    fail "the log's last record is ${last:-missing}, not SHUTDOWN"
fi

damaged=$(sed -n 's/^ *"damaged": \([0-9]*\).*/\1/p' "$OUT/log-health.json" | head -n1)
if [ "${damaged:-x}" = 0 ]; then
    pass "raw log: 0 damaged records"
else
    fail "raw log: ${damaged:-?} damaged records"
fi

# A GAP as the log's very first record is the known startup race: logd's
# recovery scan delays its listen, and logicd drops the sensors' first
# SENSOR_OK events sent before it can connect (logclient_send_event). Any other
# GAP is events lost mid-run, and fails.
startup_gap=$(awk -F'\t' 'NR == 1 && $2 == "GAP" { print $3 }' "$RECS")
gaps=$(awk -F'\t' 'NR > 1 && $2 == "GAP" { n++; lost += $3 } END { print n + 0 " " lost + 0 }' "$RECS")
if [ "${gaps%% *}" = 0 ]; then
    pass "raw log: no gaps after startup"
else
    fail "raw log: ${gaps%% *} gap(s) after startup, ${gaps##* } event(s) lost"
    evidence "$(awk -F'\t' 'NR > 1 && $2 == "GAP"' "$RECS")"
fi
if [ -n "$startup_gap" ]; then
    echo "note  expected startup gap ignored: $startup_gap event(s) sent before logd was listening" | tee -a "$SUM"
fi

check_stability
check_footprint "$OUT/footprint.tsv"

# Plots are a deliverable: no python3, or a plotter error, fails the soak.
if ! command -v python3 >/dev/null; then
    fail "plots: python3 not found (apt install python3; then make plots SOAK=$OUT)"
elif plot_out=$(python3 -I "$ROOT/tools/plot_soak.py" "$OUT" 2>&1); then
    pass "plots written: $OUT/plots/{rss,cpu,latency}.svg"
else
    fail "plots: tools/plot_soak.py failed"
    evidence "$plot_out"
fi

if ((RESTART_RC == 0)); then
    pass "the box is back in service"
else
    fail "bouquetctl start core failed after the soak: start it by hand"
fi

# One section per injected kill: what, when, what the system did (its checks),
# and the journal and record excerpts that prove it.
declare -A DESIGN_ROW=([scaled]=9 [pird]=9 [logicd]=22 [logd]=23)
write_fault_report() {
    local name wall epoch pid line phase end
    echo "# Fault injection report"
    echo
    echo "soak48 run of $(head -n1 "$META" | sed 's/^started *//'), ${SOAK_SECS} s. Every fault is a \`kill -9\` of one"
    echo "child of bouquetd, which runs as the installed \`bouquetd.service\`."
    while IFS=$'\t' read -r wall epoch name pid line; do
        [ "$name" = name ] && continue
        phase=$(awk -F'\t' -v t="$epoch" '$1 <= t && t < $2 { print $3; exit }' "$PHASES")
        end=$(seg_end "$name")
        echo
        echo "## kill -9 $name (Design.md failure row ${DESIGN_ROW[$name]:-?})"
        echo
        echo "**Injected:** \`kill -9 $pid\` ($name) at $wall, $((epoch - START)) s into the soak, CPU phase: ${phase:-none}."
        echo
        echo "**What the system did** (soak48's checks on the evidence below):"
        echo
        echo '```'
        cat "$OUT/.report-$name" 2>/dev/null || echo "(no checks recorded)"
        echo '```'
        echo
        echo "**Journal** (\`journal.log\` from the kill, latency and heartbeat lines left out, first 40):"
        echo
        echo '```'
        sed -n "$((line + 1)),${end}p" "$LOG" | grep -vE ' latency: | heartbeat: ' | head -n 40
        echo '```'
        echo
        echo "**Records** (decoded from \`raw/\`, 5 s before to 120 s after the kill: wall time, type, value):"
        echo
        echo '```'
        awk -F'\t' -v k="$epoch" '$1 >= k - 5 && $1 <= k + 120' "$RECS" |
            while IFS=$'\t' read -r t ty v; do printf '%s  %-13s %s\n' "$(date -d "@$t" '+%F %T')" "$ty" "$v"; done
        echo '```'
    done <"$FAULTS"
}
write_fault_report >"$OUT/faults-report.md"

budget=$(awk -F'\t' '$2 == "logd" && $6 ~ /^[0-9]+$/ {
        if (!t0) { t0 = $1; b0 = $6 } t1 = $1; b1 = $6 }
    END { if (t1 > t0) printf "%.2f MB/day (%d bytes over %.1f h)", (b1 - b0) / 1e6 * 86400 / (t1 - t0), b1 - b0, (t1 - t0) / 3600 }' "$SAMPLES")

{
    echo
    printf '%s\n' "$TABLE"
    echo
    echo "logd write rate: ${budget:-unknown} (budget 33 MB/day, Design.md evaluation #9)"
    echo
    echo "footprint per process (RSS median and CPU at steady state: >= ${SOAK_WARMUP_SECS} s into a pid's life;"
    echo "CPU in % of one core, mean and p95 per phase; RSS min/max over the whole soak):"
    printf '%s\n' "$FOOT_TABLE"
    echo
    echo "RSS trend per lifetime (least-squares fit over steady samples; a leak is > ${SOAK_LEAK_KB} kB"
    echo "over a lifetime of >= $((SOAK_LEAK_MIN_SECS / 3600)) h):"
    printf '%s\n' "$LEAK_TABLE"
    echo
    echo "RSS from the heartbeat log (every ${SOAK_HB_SECS} s):"
    printf '%s\n' "$HB_TABLE"
    echo
    echo "logicd's counts at its last heartbeat: ${HB_LAST:-none}"
    echo
    echo "latency in ms by CPU phase (detect: sensor event -> logicd; store: event -> logd write();"
    echo "durable: logd recv -> fdatasync; detect-pird includes pird's debounce hold,"
    echo "detect-scaled starts after the scale's steady hold):"
    printf '%s\n' "$LAT_TABLE"
    echo
    echo "CPU phases (start end kind busy%):"
    sed 's/^/  /' "$PHASES"
    echo
    echo "verdict accuracy: staged trials ($SOAK_TRIALS) aligned with the logged decisions by order (trials.txt):"
    printf '%s\n' "$TRIALS_TABLE"
    echo
    echo "faults injected (what the system did, with log excerpts: faults-report.md):"
    sed 's/^/  /' "$FAULTS"
    echo
    echo "$FAILS check(s) failed; ${SOAK_SECS} s soak, evidence in $OUT"
} | tee -a "$SUM"

((FAILS == 0))
