# soaklib.sh: helpers shared by soakcheck.sh (1 h, hand-started bouquetd) and
# soak48.sh (48 h, the installed bouquetd.service). Sourced, never run.
#
# The caller sets these globals before using the helpers:
#   LOG      the daemons' text log being checked
#   SUM      summary.txt          SAMPLES  samples.tsv        FAULTS  faults.txt
#   BQ       bouquetd's pid       FAILS    failed-check count (start at 0)
#   SOAK_NAME  prefix for progress messages
# and declares: declare -A KILL_PID KILL_LINE

SRC_PIRD=0   # SM_SRC_PIRD, src/ipc/msg.h
SRC_SCALED=1 # SM_SRC_SCALED

# A string #define from config/FILE (needs ROOT): pins and paths live only there.
conf_str() {
    sed -n "s/^#define $1 \"\(.*\)\".*/\1/p" "$ROOT/config/$2"
}

# The daemons don't timestamp their lines; stamp each with the wall clock.
stamp() {
    local line
    while IFS= read -r line; do
        printf '%(%F %T)T %s\n' -1 "$line"
    done
}

child_pid() {
    pgrep -P "$BQ" -x "$1" | head -n1
}

sample_header() {
    printf 'epoch\tname\tpid\trss_kb\tfds\twrite_bytes\tzombies\n' >"$SAMPLES"
    printf 'wall\tepoch\tname\tpid\tlog_line\n' >"$FAULTS"
}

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

inject() {
    local name=$1 pid line
    pid=$(child_pid "$name")
    if [ -z "$pid" ]; then
        echo "${SOAK_NAME:-soak}: $name is not running at its fault time" >&2
        return
    fi
    line=$(wc -l <"$LOG")
    kill -9 "$pid"
    KILL_PID[$name]=$pid
    KILL_LINE[$name]=$line
    printf '%(%F %T)T\t%s\t%s\t%s\t%s\n' -1 "$EPOCHSECONDS" "$name" "$pid" "$line" >>"$FAULTS"
    echo "${SOAK_NAME:-soak}: kill -9 $name pid $pid"
}

pass() { printf 'PASS  %s\n' "$*" | tee -a "$SUM"; }
fail() {
    printf 'FAIL  %s\n' "$*" | tee -a "$SUM"
    FAILS=$((FAILS + 1))
}
evidence() { [ -n "$1" ] && printf '%s\n' "$1" | sed 's/^/        /' >>"$SUM"; }

# Prints "NR: line" for lines of $LOG after line START that match each ERE in
# turn. Fails unless every pattern matched, in order.
in_order() {
    local start=$1
    shift
    local IFS=$'\034'
    PATS="$*" awk -v start="$start" '
        BEGIN { n = split(ENVIRON["PATS"], p, "\034"); i = 1 }
        NR > start && i <= n && $0 ~ p[i] { print NR ": " $0; i++ }
        END { exit i <= n }' "$LOG"
}

# Each injected fault: detected, restarted under a new pid and up; logicd
# marked the sensor faulted, then healthy.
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

# Both faults, plus each sensor picking up again after its restart.
check_faults() {
    local out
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
}

# Nothing lost on the way to the log; nobody stormed into OFFLINE.
check_no_loss() {
    local bad
    bad=$(grep -E 'logicd: sensor [0-9]+: seq .* lost|logd: (log write failed|sync on close failed|flush failed)|-> OFFLINE' "$LOG")
    if [ -z "$bad" ]; then
        pass "no lost sensor messages, logd write/sync errors or OFFLINE children"
    else
        fail "lost messages, logd errors or OFFLINE children"
        evidence "$bad"
    fi
}

# After line START every child stopped with exit 0: both sensors (either order)
# before logicd, so their last readings reach it; logicd before logd, so its
# unacknowledged decisions are flushed to the log.
check_stop_order() {
    local out
    out=$(awk -v start="$1" '
        NR > start && match($0, /supervisor: (pird|scaled|logicd|logd) pid [0-9]+ stopped .*/) {
            line = substr($0, RSTART)
            split(line, w, " ")
            if (!(w[2] in at)) { at[w[2]] = NR; ok[w[2]] = line ~ /[(]exited with code 0[)]$/; print NR ": " $0 }
        }
        END {
            split("pird scaled logicd logd", names, " ")
            for (i = 1; i <= 4; i++) if (!(names[i] in at) || !ok[names[i]]) bad = 1
            if (!bad && (at["pird"] > at["logicd"] || at["scaled"] > at["logicd"] || at["logicd"] > at["logd"])) bad = 1
            exit bad
        }' "$LOG")
    if [ $? -eq 0 ]; then
        pass "children stopped with exit 0: sensors, then logicd, then logd"
    else
        fail "children did not all stop with exit 0 in the order sensors, logicd, logd"
    fi
    evidence "$out"
}

# No zombies; fd counts flat per daemon. Sets TABLE (RSS is reported only).
check_stability() {
    local zmax
    zmax=$(awk -F'\t' 'NR > 1 && $7 > m { m = $7 } END { print m + 0 }' "$SAMPLES")
    if ((zmax == 0)); then pass "no zombie children in any sample"; else fail "up to $zmax zombie children seen"; fi

    TABLE=$(awk -F'\t' '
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
        fail "fd count changed:${TABLE##*FDS_CHANGED}"
    fi
    TABLE=$(printf '%s\n' "$TABLE" | grep -v '^FDS_CHANGED')
}

# ---- CPU load phases and latency distributions (evaluation: latency) --------
#
# The caller sets PHASES (phases.txt: start_epoch end_epoch idle|loaded
# cpu_busy_pct, one row per phase) and declares LOAD_PIDS=().

# "busy total" jiffies over all CPUs, from /proc/stat (idle + iowait is idle).
cpu_ticks() {
    awk '$1 == "cpu" { t = 0; for (i = 2; i <= NF; i++) t += $i
                       print t - $5 - $6, t; exit }' /proc/stat
}

# One CPU-bound busy loop per core, at the daemons' own (default) priority.
load_start() {
    local i
    for ((i = 0; i < $(nproc); i++)); do
        sh -c 'while :; do :; done' &
        LOAD_PIDS+=($!)
    done
}

load_stop() {
    ((${#LOAD_PIDS[@]} > 0)) || return 0
    kill "${LOAD_PIDS[@]}" 2>/dev/null
    wait "${LOAD_PIDS[@]}" 2>/dev/null
    LOAD_PIDS=()
}

PHASE_KIND="" PHASE_T0=0 PHASE_TICKS0=""
TAB=$'\t'

# Begins phase KIND (idle|loaded) now, closing the current one first.
phase_begin() {
    phase_end
    PHASE_KIND=$1 PHASE_T0=$EPOCHSECONDS PHASE_TICKS0=$(cpu_ticks)
    [ "$PHASE_KIND" = loaded ] && load_start
    echo "${SOAK_NAME:-soak}: $PHASE_KIND phase from $(date '+%F %T')"
}

# Ends the current phase (if any): stops its load, writes its row to PHASES.
phase_end() {
    local t1
    [ -n "$PHASE_KIND" ] || return 0
    t1=$(cpu_ticks)
    load_stop
    awk -v a="$PHASE_TICKS0" -v b="$t1" -v s="$PHASE_T0" -v e="$EPOCHSECONDS" -v k="$PHASE_KIND" '
        BEGIN { split(a, x, " "); split(b, y, " ")
                busy = y[2] > x[2] ? 100 * (y[1] - x[1]) / (y[2] - x[2]) : 0
                printf "%d\t%d\t%s\t%.1f\n", s, e, k, busy }' >>"$PHASES"
    PHASE_KIND=""
}

# Every phase really was what it says: loaded >= 90% CPU busy, idle < 25%.
# Phases under 60 s (the tail of a run) are listed but not judged.
check_phases() {
    local bad
    bad=$(awk -F'\t' '$2 - $1 >= 60 && (($3 == "loaded" && $4 < 90) || ($3 == "idle" && $4 >= 25))' "$PHASES")
    if [ -z "$bad" ]; then
        pass "CPU load phases: $(awk -F'\t' '{ n[$3]++ } END { printf "%d idle, %d loaded", n["idle"], n["loaded"] }' "$PHASES"), each as intended (loaded >= 90% busy, idle < 25%)"
    else
        fail "CPU load phases not as intended (start end kind busy%):"
        evidence "$bad"
    fi
}

# LATIN: "epoch<TAB>journal line" for each "latency:" line. Writes LATTSV
# (epoch phase metric type ms; ms "?" kept as-is), checks there are samples
# under both kinds of phase, and sets LAT_TABLE: n/min/p50/p90/p99/max per
# metric and phase, nearest-rank, p99 only with n >= 100.
check_latency() {
    local latin=$1 lattsv=$2 bad untimed metric kind
    awk -F'\t' -v phases="$PHASES" '
        BEGIN { OFS = "\t"; print "epoch", "phase", "metric", "type", "ms"
                while ((getline row < phases) > 0) { split(row, p, "\t"); n++; s[n] = p[1]; e[n] = p[2]; k[n] = p[3] } }
        {
            i = index($2, "latency: "); if (!i) next
            split(substr($2, i + 9), w, " ")
            if (w[1] != "detect" && w[1] != "store" && w[1] != "durable") next
            m = w[1]; if (m == "detect") m = "detect-" w[3]
            nw = 0; for (j in w) nw++
            ph = "none"
            for (j = 1; j <= n; j++) if ($1 >= s[j] && $1 < e[j]) { ph = k[j]; break }
            print int($1), ph, m, w[2], w[nw - 1]
        }' "$latin" >"$lattsv"

    untimed=$(grep -c 'samples not timed' "$latin")
    if ((untimed == 0)); then
        pass "latency: every stored record was timed (no 'samples not timed')"
    else
        fail "latency: $untimed 'samples not timed' line(s)"
        evidence "$(grep 'samples not timed' "$latin" | cut -f2)"
    fi
    bad=$(awk -F'\t' 'NR > 1 && $5 == "?"' "$lattsv" | wc -l)
    ((bad == 0)) || fail "latency: $bad sample(s) with an event time after the measurement (ms ?)"
    for metric in detect store; do
        bad=""
        for kind in idle loaded; do
            awk -F'\t' -v m="$metric" -v k="$kind" 'index($3, m) == 1 && $2 == k { f = 1 } END { exit !f }' \
                "$lattsv" || bad="$bad $kind"
        done
        if [ -z "$bad" ]; then
            pass "latency: $metric samples under both idle and loaded CPU"
        else
            fail "latency: no $metric samples under:$bad CPU (run staged trials in both kinds of phase)"
        fi
    done

    LAT_TABLE=$(lat_table "$lattsv")
}

# n/min/p50/p90/p99/max per metric and phase from LATTSV (nearest rank).
lat_table() {
    printf '%-14s %-6s %5s %9s %9s %9s %9s %9s\n' metric phase n min p50 p90 p99 max
    awk -F'\t' 'NR > 1 && $2 != "none" && $5 != "?" { print $3 "\t" $2 "\t" $5 }' "$1" |
        sort -t "$TAB" -k1,1 -k2,2 -k3,3g |
        awk -F'\t' -f <(cat <<'AWK'
function rank(p) { r = p * c; return (r > int(r)) ? int(r) + 1 : int(r) }
function flush() {
    if (!c) return
    p99 = (c >= 100) ? sprintf("%9.3f", v[rank(0.99)]) : sprintf("%9s", "n/a")
    printf "%-14s %-6s %5d %9.3f %9.3f %9.3f %s %9.3f\n", km, kp, c, v[1], v[rank(0.5)], v[rank(0.9)], p99, v[c]
    c = 0
}
$1 != km || $2 != kp { flush(); km = $1; kp = $2 }
{ v[++c] = $3 + 0 }
END { flush() }
AWK
)
}
