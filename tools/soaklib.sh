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
