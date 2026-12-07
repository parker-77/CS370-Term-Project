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
    printf 'epoch\tname\tpid\trss_kb\tfds\twrite_bytes\tzombies\tcpu_ticks\n' >"$SAMPLES"
    printf 'wall\tepoch\tname\tpid\tlog_line\n' >"$FAULTS"
}

sample() {
    local now=$EPOCHSECONDS zombies name pid rss fds wb cpu
    zombies=$(ps --ppid "$BQ" -o stat= 2>/dev/null | grep -c '^Z')
    for name in bouquetd logd logicd scaled pird; do
        if [ "$name" = bouquetd ]; then pid=$BQ; else pid=$(child_pid "$name"); fi
        rss=- fds=- wb=- cpu=-
        if [ -n "$pid" ] && [ -d "/proc/$pid" ]; then
            rss=$(awk '/^VmRSS:/ { print $2 }' "/proc/$pid/status" 2>/dev/null)
            fds=$(ls "/proc/$pid/fd" 2>/dev/null | wc -l)
            wb=$(awk '/^write_bytes:/ { print $2 }' "/proc/$pid/io" 2>/dev/null)
            # utime + stime (fields 14, 15): fields 12 and 13 after the ") " closing comm.
            cpu=$(sed 's/^.*) //' "/proc/$pid/stat" 2>/dev/null | awk '{ print $12 + $13 }')
        fi
        printf '%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\n' "$now" "$name" "${pid:--}" "${rss:--}" \
            "$fds" "${wb:--}" "$zombies" "${cpu:--}" >>"$SAMPLES"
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

# While CUR_KILL names an injected fault (and REPORT_DIR is set), results and
# evidence are also collected per fault, for the fault report.
kill_note() {
    [ -n "${CUR_KILL:-}" ] && [ -n "${REPORT_DIR:-}" ] && printf '%s\n' "$1" >>"$REPORT_DIR/.report-$CUR_KILL"
    return 0
}
pass() { printf 'PASS  %s\n' "$*" | tee -a "$SUM"; kill_note "PASS  $*"; }
fail() {
    printf 'FAIL  %s\n' "$*" | tee -a "$SUM"
    kill_note "FAIL  $*"
    FAILS=$((FAILS + 1))
}
evidence() {
    [ -n "$1" ] || return 0
    printf '%s\n' "$1" | sed 's/^/        /' >>"$SUM"
    kill_note "$(printf '%s\n' "$1" | sed 's/^/        /')"
}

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
# The supervisor's side of a kill: killed by signal 9 -> restart -> started -> up.
# Returns 1 if the fault was never injected.
check_restart() {
    local name=$1 old=${KILL_PID[$1]:-} line=${KILL_LINE[$1]:-} out new
    if [ -z "$old" ]; then
        fail "$name: fault not injected (not running at its fault time)"
        return 1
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
}

check_fault() {
    local name=$1 src=$2 line=${KILL_LINE[$1]:-} out
    check_restart "$name" || return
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
    CUR_KILL=scaled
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

    CUR_KILL=pird
    check_fault pird "$SRC_PIRD"
    if out=$(in_order "${KILL_LINE[pird]:-0}" 'pird: INFO sensor checked, sending SENSOR_OK'); then
        pass "pird sent SENSOR_OK again after the restart"
    else
        fail "pird did not report SENSOR_OK after the restart"
    fi
    evidence "$out"
    CUR_KILL=""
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

# ---- resource footprint (evaluation: CPU and RSS per process) ---------------
#
# From SAMPLES (and PHASES, if the caller set it) writes footprint.tsv to $1:
# epoch name pid rss_kb cpu_pct phase steady. cpu_pct is per pid between two
# samples (100 = one core); steady = at least SOAK_WARMUP_SECS into that pid's
# life. Sets FOOT_TABLE and LEAK_TABLE. The leak check fits a line through each
# lifetime's steady RSS: lifetimes >= SOAK_LEAK_MIN_SECS must grow
# <= SOAK_LEAK_KB; shorter ones are listed as not judged.
SOAK_WARMUP_SECS=${SOAK_WARMUP_SECS:-600}
SOAK_LEAK_MIN_SECS=${SOAK_LEAK_MIN_SECS:-21600}
SOAK_LEAK_KB=${SOAK_LEAK_KB:-64}

check_footprint() {
    local foot=$1 hz missing leaks judged
    hz=$(getconf CLK_TCK)
    missing=$(awk -F'\t' 'NR > 1 && $4 ~ /^[0-9]+$/ && $8 !~ /^[0-9]+$/' "$SAMPLES" | wc -l)
    if ((missing == 0)); then
        pass "CPU: every sample of a running process has its cpu_ticks"
    else
        fail "CPU: $missing sample(s) of a running process lack cpu_ticks"
        evidence "$(awk -F'\t' 'NR > 1 && $4 ~ /^[0-9]+$/ && $8 !~ /^[0-9]+$/' "$SAMPLES" | head -n5)"
    fi

    awk -F'\t' -v hz="$hz" -v warm="$SOAK_WARMUP_SECS" -v phases="${PHASES:-/dev/null}" '
        BEGIN { OFS = "\t"; print "epoch", "name", "pid", "rss_kb", "cpu_pct", "phase", "steady"
                while ((getline row < phases) > 0) { split(row, p, "\t"); n++; s[n] = p[1]; e[n] = p[2]; k[n] = p[3] } }
        NR == 1 || $3 !~ /^[0-9]+$/ || $4 !~ /^[0-9]+$/ { next }
        {
            key = $2 SUBSEP $3
            if (!(key in t0)) t0[key] = $1
            cpu = "-"
            if ($8 ~ /^[0-9]+$/ && (key in lt) && $1 > lt[key])
                cpu = sprintf("%.2f", 100 * ($8 - lc[key]) / (($1 - lt[key]) * hz))
            if ($8 ~ /^[0-9]+$/) { lt[key] = $1; lc[key] = $8 }
            ph = "none"
            for (j = 1; j <= n; j++) if ($1 >= s[j] && $1 < e[j]) { ph = k[j]; break }
            print $1, $2, $3, $4, cpu, ph, ($1 - t0[key] >= warm) ? 1 : 0
        }' "$SAMPLES" >"$foot"

    FOOT_TABLE=$(awk -F'\t' -f <(cat <<'AWK'
function qsort(a, lo, hi,   i, last, t) {
    if (lo >= hi) return
    last = lo
    for (i = lo + 1; i <= hi; i++) if (a[i] < a[lo]) { last++; t = a[last]; a[last] = a[i]; a[i] = t }
    t = a[lo]; a[lo] = a[last]; a[last] = t
    qsort(a, lo, last - 1); qsort(a, last + 1, hi)
}
function pick(a, c, p,   r) { if (!c) return "-"; r = p * c; r = (r > int(r)) ? int(r) + 1 : int(r); return a[r < 1 ? 1 : r] }
function stat(name, key,   c, i, a) {
    c = 0
    for (i = 1; i <= nv[key]; i++) a[++c] = v[key, i] + 0
    qsort(a, 1, c)
    S_MED = pick(a, c, 0.5); S_P95 = c ? sprintf("%.2f", pick(a, c, 0.95)) : "-"
    S_MEAN = c ? sprintf("%.2f", sum[key] / c) : "-"
}
function add(key, x) { v[key, ++nv[key]] = x; sum[key] += x }
NR == 1 { next }
{
    nm = $2
    if (!(nm in seen)) { seen[nm] = 1; order[++np] = nm; mn[nm] = $4; mx[nm] = $4 }
    if ($4 + 0 < mn[nm] + 0) mn[nm] = $4
    if ($4 + 0 > mx[nm] + 0) mx[nm] = $4
    if (!((nm, $3) in pids)) { pids[nm, $3] = 1; npid[nm]++ }
    if ($7 == 1) add("rss" SUBSEP nm, $4)
    if ($5 != "-") {
        add("cpu" SUBSEP nm, $5)
        if ($7 == 1 && ($6 == "idle" || $6 == "loaded")) add($6 SUBSEP nm, $5)
    }
}
END {
    printf "%-9s %5s %10s %9s %9s %10s %10s %10s %10s %9s\n", "process", "pids", "rss_med_kB", "rss_min", "rss_max", \
        "cpu%idle", "p95idle", "cpu%load", "p95load", "cpu%all"
    for (i = 1; i <= np; i++) {
        nm = order[i]
        stat(nm, "rss" SUBSEP nm); rmed = S_MED
        stat(nm, "idle" SUBSEP nm); im = S_MEAN; ip = S_P95
        stat(nm, "loaded" SUBSEP nm); lm = S_MEAN; lp = S_P95
        stat(nm, "cpu" SUBSEP nm); am = S_MEAN
        printf "%-9s %5d %10s %9s %9s %10s %10s %10s %10s %9s\n", nm, npid[nm], rmed, mn[nm], mx[nm], im, ip, lm, lp, am
    }
}
AWK
) "$foot")

    LEAK_TABLE=$(awk -F'\t' -v minl="$SOAK_LEAK_MIN_SECS" -v maxkb="$SOAK_LEAK_KB" '
        NR == 1 { next }
        {
            key = $2 " pid " $3
            if (!(key in f)) { f[key] = $1; order[++n] = key }
            l[key] = $1
            if ($7 == 1) {
                if (!(key in c)) { r0[key] = $4; t0[key] = $1 }
                r1[key] = $4; t1[key] = $1
                x = $1 - f[key]; y = $4
                c[key]++; sx[key] += x; sy[key] += y; sxx[key] += x * x; sxy[key] += x * y
            }
        }
        END {
            printf "%-20s %9s %8s %10s %10s %10s  %s\n", "lifetime", "hours", "steady_n", "rss_first", "rss_last", "fit_kB", "verdict (fit kB/day)"
            for (i = 1; i <= n; i++) {
                k = order[i]; life = l[k] - f[k]
                slope = 0; d = c[k] * sxx[k] - sx[k] * sx[k]
                if (c[k] >= 2 && d > 0) slope = (c[k] * sxy[k] - sx[k] * sy[k]) / d
                growth = slope * (t1[k] - t0[k])
                if (life < minl) verdict = "not judged (< " minl / 3600 " h)"
                else if (c[k] < 2) verdict = "LEAK? too few steady samples"
                else if (growth <= maxkb) verdict = "flat"
                else verdict = "LEAK"
                printf "%-20s %9.2f %8d %10s %10s %10.1f  %s (%.1f)\n", k, life / 3600, c[k], \
                    (k in r0) ? r0[k] : "-", (k in r1) ? r1[k] : "-", growth, verdict, slope * 86400
            }
        }' "$foot")

    judged=$(printf '%s\n' "$LEAK_TABLE" | grep -cE ' (flat|LEAK)')
    leaks=$(printf '%s\n' "$LEAK_TABLE" | grep -E ' LEAK')
    if [ -n "$leaks" ]; then
        fail "RSS grows by more than ${SOAK_LEAK_KB} kB over a lifetime of >= $((SOAK_LEAK_MIN_SECS / 3600)) h"
        evidence "$leaks"
    elif ((judged > 0)); then
        pass "RSS flat (fitted growth <= ${SOAK_LEAK_KB} kB) over all $judged lifetime(s) of >= $((SOAK_LEAK_MIN_SECS / 3600)) h"
    else
        echo "note  no process lifetime reached $((SOAK_LEAK_MIN_SECS / 3600)) h: RSS growth not judged" | tee -a "$SUM"
    fi
}

# ---- logicd and logd kills (evaluation: fault injection) --------------------
#
# The caller also sets RECS (wall type value per record, from the raw log) and
# STOP_LINE (journal.log line where the stop began).

# Last journal line belonging to NAME's kill: just before the next kill, or the stop.
seg_end() {
    local me=${KILL_LINE[$1]:-0} end=${STOP_LINE:-$(wc -l <"$LOG")} k
    for k in "${!KILL_LINE[@]}"; do
        ((KILL_LINE[$k] > me && KILL_LINE[$k] < end)) && end=${KILL_LINE[$k]}
    done
    echo "$end"
}

# in_order, but every match must fall inside NAME's kill segment.
seg_order() {
    local name=$1 out last
    shift
    out=$(in_order "${KILL_LINE[$name]:-0}" "$@") || { printf '%s\n' "$out"; return 1; }
    printf '%s\n' "$out"
    last=$(printf '%s\n' "$out" | tail -n1 | cut -d: -f1)
    ((last <= $(seg_end "$name")))
}

# Lines of NAME's kill segment matching ERE (empty = none).
seg_grep() {
    sed -n "$((${KILL_LINE[$1]:-0} + 1)),$(seg_end "$1")p" "$LOG" | grep -E "$2"
}

# Epoch of NAME's kill, from faults.txt.
kill_epoch() {
    awk -F'\t' -v n="$1" 'NR > 1 && $3 == n { print $2; exit }' "$FAULTS"
}

# A record TYPE (with value VALUE, or any if empty) within 120 s after NAME's kill.
record_after_kill() {
    local k
    k=$(kill_epoch "$1")
    [ -n "$k" ] || return 1
    awk -F'\t' -v k="$k" -v t="$2" -v v="$3" '
        $1 >= k - 1 && $1 <= k + 120 && $2 == t && (v == "" || $3 == v) { print; f = 1; exit }
        END { exit !f }' "$RECS"
}

check_fault_logicd() {
    local out bad hit s n
    CUR_KILL=logicd
    if check_restart logicd; then
        bad=$(seg_grep logicd 'supervisor: logd pid [0-9]+ (killed|exited)')
        if [ -z "$bad" ]; then
            pass "logd kept running while logicd was down"
        else
            fail "logd went down too after the logicd kill"
            evidence "$bad"
        fi
        for n in pird scaled; do
            if out=$(seg_order logicd "$n: INFO connected to logicd"); then
                pass "$n reconnected to the new logicd"
            else
                fail "$n did not reconnect to the new logicd"
            fi
            evidence "$out"
        done
        for s in "$SRC_PIRD" "$SRC_SCALED"; do
            if out=$(seg_order logicd "logicd: sensor $s healthy$"); then
                pass "the new logicd accepted sensor $s as healthy"
            else
                fail "the new logicd never marked sensor $s healthy"
            fi
            evidence "$out"
        done
        for s in "$SRC_PIRD" "$SRC_SCALED"; do
            if hit=$(record_after_kill logicd SENSOR_OK "$s"); then
                pass "logd recorded SENSOR_OK from sensor $s within 120 s (nothing dropped before logd's HELLO_ACK)"
                evidence "$hit"
            else
                fail "no SENSOR_OK record from sensor $s within 120 s of the logicd kill: events lost"
            fi
        done
    fi
    CUR_KILL=""
}

# "up U s" and "events dropped D" from a logicd heartbeat line, as "U D".
hb_up_dropped() {
    sed -nE 's/.*logicd: heartbeat: up ([0-9]+) s.*events dropped ([0-9]+).*/\1 \2/p' <<<"$1"
}

check_fault_logd() {
    local out bad hit line before after b a
    CUR_KILL=logd
    if check_restart logd; then
        if out=$(seg_order logd 'logd: recovery: [0-9]+ records, 0 skipped, 0 bytes truncated, last seq [0-9]+'); then
            pass "the new logd scanned the log: nothing skipped or truncated"
        else
            fail "the new logd's recovery scan is missing or skipped/truncated records"
            out=$(seg_grep logd 'logd: recovery: ')
        fi
        evidence "$out"
        bad=$(seg_grep logd 'supervisor: logicd pid [0-9]+ (killed|exited)')
        if [ -z "$bad" ]; then
            pass "logicd kept running while logd was down"
        else
            fail "logicd went down too after the logd kill"
            evidence "$bad"
        fi
        if hit=$(record_after_kill logd RECOVERY 0); then
            pass "logd wrote a RECOVERY record (0 skipped) after its restart"
            evidence "$hit"
        else
            fail "no RECOVERY record with 0 skipped within 120 s of the logd kill"
        fi

        line=${KILL_LINE[logd]}
        before=$(head -n "$line" "$LOG" | grep -F 'logicd: heartbeat: ' | tail -n1)
        after=$(tail -n "+$((line + 1))" "$LOG" | grep -F 'logicd: heartbeat: ' | head -n1)
        b=$(hb_up_dropped "$before")
        a=$(hb_up_dropped "$after")
        if [ -z "$b" ] || [ -z "$a" ]; then
            fail "no logicd heartbeat on both sides of the logd kill: cannot show no events were lost (short run? build with HEARTBEAT_LOG_MS)"
        elif ((${a% *} <= ${b% *})); then
            fail "logicd restarted between its heartbeats around the logd kill: events-dropped counts not comparable"
            evidence "$before"$'\n'"$after"
        elif ((${a#* } == ${b#* })); then
            pass "no events lost while logd was down (logicd events dropped ${b#* } before and after)"
            evidence "$before"$'\n'"$after"
        else
            fail "events lost while logd was down: logicd events dropped ${b#* } -> ${a#* }"
            evidence "$before"$'\n'"$after"
        fi
    fi
    CUR_KILL=""
}

# ---- staged trials (evaluation: verdict accuracy) ----------------------------
#
# Aligns SOAK_TRIALS (e.g. "PAID UNPAID PAID") with the decision records in RECS
# by edit distance: each logged decision is a correct trial, a misclassified
# trial (wanted PAID, logged UNPAID), or an extra; a trial with no decision is
# missed. The trials have no stated times, so the alignment is by order alone:
# when several alignments cost the same, which trial counts as "missed" and which
# as "misclassified" is a tie-break (match, then misclassified, then extra).
# PASS only if every trial is logged correctly. Writes $1 (trials.txt) and sets
# TRIALS_TABLE (a confusion table: expected rows, logged columns).
check_trials() {
    local out=$1 res correct n subs miss extra sublist
    res=$(awk -F'\t' -v want="${SOAK_TRIALS:-PAID UNPAID PAID}" -v phases="${PHASES:-/dev/null}" -v out="$out" '
        BEGIN {
            OFS = "\t"; n = split(want, E, " ")
            while ((getline row < phases) > 0) { split(row, p, "\t"); np++; ps[np] = p[1]; pe[np] = p[2]; pk[np] = p[3] }
        }
        $2 == "PAID" || $2 == "UNPAID" || $2 == "UNKNOWN" || $2 == "DONATION" {
            m++; O[m] = $2; W[m] = $1; G[m] = $3; PH[m] = "none"
            for (j = 1; j <= np; j++) if ($1 >= ps[j] && $1 < pe[j]) { PH[m] = pk[j]; break }
        }
        END {
            for (i = 0; i <= n; i++) D[i, 0] = i
            for (j = 0; j <= m; j++) D[0, j] = j
            for (i = 1; i <= n; i++)
                for (j = 1; j <= m; j++) {
                    c = D[i - 1, j - 1] + (E[i] != O[j])
                    if (D[i - 1, j] + 1 < c) c = D[i - 1, j] + 1
                    if (D[i, j - 1] + 1 < c) c = D[i, j - 1] + 1
                    D[i, j] = c
                }
            # Backtrack: match, then substitution, then extra, then missed.
            i = n; j = m; k = 0
            while (i > 0 || j > 0) {
                if (i > 0 && j > 0 && E[i] == O[j] && D[i, j] == D[i - 1, j - 1]) {
                    L[++k] = W[j] OFS O[j] OFS G[j] OFS PH[j] OFS "expected #" i ", correct"
                    ok++; conf[E[i], O[j]]++; i--; j--
                } else if (i > 0 && j > 0 && D[i, j] == D[i - 1, j - 1] + 1) {
                    L[++k] = W[j] OFS O[j] OFS G[j] OFS PH[j] OFS "expected #" i " (wanted " E[i] "), logged " O[j]
                    nsub++; conf[E[i], O[j]]++; sublist[E[i] "->" O[j]]++; i--; j--
                } else if (j > 0 && D[i, j] == D[i, j - 1] + 1) {
                    L[++k] = W[j] OFS O[j] OFS G[j] OFS PH[j] OFS "extra"
                    ext++; extra[O[j]]++; j--
                } else {
                    L[++k] = "-" OFS "-" OFS "-" OFS "-" OFS "expected #" i " (wanted " E[i] "), missed"
                    mis++; conf[E[i], "missed"]++; i--
                }
            }
            print "wall_s", "decision", "grams", "phase", "alignment" > out
            for (x = k; x >= 1; x--) print L[x] > out
            s = ""
            for (x in sublist) s = s (s == "" ? "" : ", ") x " x" sublist[x]
            printf "RESULT %d %d %d %d %d %s\n", ok, n, nsub, mis, ext, (s == "" ? "-" : s)
            split("PAID UNPAID UNKNOWN DONATION", T, " ")
            printf "%-17s %6s %7s %8s %9s %7s\n", "expected \\ logged", "PAID", "UNPAID", "UNKNOWN", "DONATION", "missed"
            for (a = 1; a <= 4; a++) {
                row = 0; for (x = 1; x <= n; x++) if (E[x] == T[a]) row++
                if (!row) continue
                printf "%-17s %6d %7d %8d %9d %7d\n", T[a] " (" row ")", conf[T[a], "PAID"], conf[T[a], "UNPAID"], \
                    conf[T[a], "UNKNOWN"], conf[T[a], "DONATION"], conf[T[a], "missed"]
            }
            printf "%-17s %6d %7d %8d %9d %7s\n", "extra (no trial)", extra["PAID"], extra["UNPAID"], extra["UNKNOWN"], extra["DONATION"], "-"
        }' "$RECS")
    read -r _ correct n subs miss extra sublist <<<"$(grep '^RESULT ' <<<"$res")"
    TRIALS_TABLE=$(grep -v '^RESULT ' <<<"$res")
    if ((correct == n)); then
        pass "accuracy: $correct/$n staged trials (${SOAK_TRIALS:-PAID UNPAID PAID}) logged correctly, in order; $extra extra decision(s)"
    else
        [ "$sublist" = - ] && sublist="" || sublist=" ($sublist)"
        fail "accuracy: $correct/$n staged trials logged correctly; $subs misclassified$sublist, $miss missed; $extra extra"
    fi
    evidence "$(awk -F'\t' 'NR > 1 && $5 !~ /correct$/' "$out")"
}
