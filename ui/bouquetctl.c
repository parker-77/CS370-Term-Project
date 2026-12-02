/*
 * bouquetctl: read-only queries over the bouquet box's own state.
 *
 * Run on the Pi (installed by `sudo make install-ui`). It reads what the core
 * already writes and never changes anything; no networking here.
 */
#include "bouquetctl.h"

#include <ctype.h>
#include <errno.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include "../src/log/logrec.h"
#include "uiview.h"

static const char USAGE[] = "usage: bouquetctl [-h] {status,events,health} [options]\n";

static const char HELP[] =
    "Read-only queries over the bouquet box's state.\n"
    "\n"
    "options (after the verb):\n"
    "  --data-dir DIR       logd's directory (default " UI_LIVE_DATA_DIR ")\n"
    "  --unit UNIT          systemd unit of the core (default bouquetd.service)\n"
    "  --max-records N      read at most the newest N records of the log (default 20000)\n"
    "  --json               print JSON instead of text\n"
    "  events only:\n"
    "  -n, --count N        newest N matching records (default 20)\n"
    "  --type T1,T2         only these record types, comma separated\n"
    "  --alerts             only alerts: UNPAID,UNKNOWN,SENSOR_FAULT,GAP,RECOVERY\n"
    "\n"
    "verbs:\n"
    "  status   one screen: core (bouquetd.service as systemd sees it), each daemon as\n"
    "           bouquetd reports it, each sensor (OK, FAULT, DOWN, UNKNOWN, with the\n"
    "           reason and the log record behind it), the last verdict\n"
    "  events   the newest N records of logd's event log, oldest first: takes and\n"
    "           restocks (weight removed/added), deposits, verdicts, sensor faults,\n"
    "           gaps, recoveries; \"!\" marks an alert (UNPAID, UNKNOWN, SENSOR_FAULT,\n"
    "           GAP, RECOVERY); AGE with \"~\" is from the wall clock (other boot)\n"
    "  health   heartbeat numbers: pid, uptime, RSS, fds, CPU per process; systemd\n"
    "           restarts; log size, damage, gaps; disk use; event counts this boot\n"
    "\n"
    "sensor states (first match wins): UNKNOWN if the core is down or logicd is not\n"
    "up; FAULT if logicd's newest record about the sensor this boot is a fault; DOWN\n"
    "if its daemon is not up; OK if that record is SENSOR_OK with no gap after it;\n"
    "otherwise UNKNOWN. Records older than logicd's start do not count: logicd holds\n"
    "both sensors in doubt when it starts.\n"
    "\n"
    "exit codes:\n"
    "  0  ok; for status: core up, every supervised daemon up, both sensors OK\n"
    "  1  status: degraded or unknown (core starting, a daemon or sensor not OK)\n"
    "  2  status: core down (bouquetd.service not active)\n"
    "  3  bad usage (the daemons use 3 too)\n"
    "  4  the event log could not be read (events, health)\n";

typedef enum { V_STATUS, V_EVENTS, V_HEALTH } verb;

typedef struct {
    verb        v;
    const char *data_dir;
    const char *unit;
    size_t      max_records;
    bool        json;
    size_t      count;
    bool        want[256]; /* --type */
    bool        have_types;
    bool        alerts;
} args;

static int usage_error(FILE *err, const char *fmt, const char *a, const char *b)
{
    fputs(USAGE, err);
    fputs("bouquetctl: error: ", err);
    fprintf(err, fmt, a, b);
    fputc('\n', err);
    return BQCTL_EXIT_USAGE;
}

static bool positive(const char *text, size_t *out, const char **why)
{
    char *end;
    long long n;

    errno = 0;
    n = strtoll(text, &end, 10);
    while (*end && isspace((unsigned char)*end))
        end++;
    if (end == text || *end != '\0' || errno == ERANGE) {
        *why = "not a number";
        return false;
    }
    if (n < 1 || n > (long long)UI_MAX_RECORDS_LIMIT) {
        *why = "must be 1..10000000";
        return false;
    }
    *out = (size_t)n;
    return true;
}

/* "paid, deposit" -> want[]. Returns the first unknown name, "" if empty, NULL if fine. */
static const char *parse_types(const char *text, args *a, char *bad, size_t badlen)
{
    char buf[512], *tok, *save = NULL;
    bool any = false;

    snprintf(buf, sizeof buf, "%s", text);
    for (tok = strtok_r(buf, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
        char *end;
        uint8_t t;
        while (isspace((unsigned char)*tok))
            tok++;
        end = tok + strlen(tok);
        while (end > tok && isspace((unsigned char)end[-1]))
            *--end = '\0';
        if (*tok == '\0')
            continue;
        for (char *p = tok; *p; p++)
            *p = (char)toupper((unsigned char)*p);
        if (!ui_type_from_name(tok, &t)) {
            snprintf(bad, badlen, "%s", tok);
            return bad;
        }
        a->want[t] = true;
        any = true;
    }
    a->have_types = true;
    return any ? NULL : "";
}

/* "--opt=value" or "--opt value"; "-nVALUE" or "-n VALUE". NULL if the option has no value. */
static const char *opt_value(int argc, char **argv, int *i, const char *name)
{
    size_t len = strlen(name);
    const char *arg = argv[*i];

    if (strncmp(arg, name, len) == 0 && arg[len] == '=')
        return arg + len + 1;
    if (name[1] != '-' && strncmp(arg, name, len) == 0 && arg[len] != '\0')
        return arg + len; /* -n5 */
    if (*i + 1 < argc)
        return argv[++*i];
    return NULL;
}

static bool is_opt(const char *arg, const char *name)
{
    size_t len = strlen(name);
    return strncmp(arg, name, len) == 0 &&
           (arg[len] == '\0' || arg[len] == '=' || (name[1] != '-' && arg[len] != '\0'));
}

/* Returns -1 to go on, or an exit code. */
static int parse(int argc, char **argv, args *a, FILE *out, FILE *err)
{
    const char *verb_name;

    memset(a, 0, sizeof *a);
    a->data_dir = UI_LIVE_DATA_DIR;
    a->unit = "bouquetd.service";
    a->max_records = UI_DEFAULT_MAX_RECORDS;
    a->count = 20;
    if (argc < 2)
        return usage_error(err, "the following arguments are required: %s%s", "verb", "");
    verb_name = argv[1];
    if (strcmp(verb_name, "-h") == 0 || strcmp(verb_name, "--help") == 0) {
        fputs(USAGE, out);
        fputc('\n', out);
        fputs(HELP, out);
        return BQCTL_EXIT_OK;
    }
    if (strcmp(verb_name, "status") == 0)
        a->v = V_STATUS;
    else if (strcmp(verb_name, "events") == 0)
        a->v = V_EVENTS;
    else if (strcmp(verb_name, "health") == 0)
        a->v = V_HEALTH;
    else
        return usage_error(err, "argument verb: invalid choice: '%s' (choose from %s)", verb_name,
                           "'status', 'events', 'health'");

    for (int i = 2; i < argc; i++) {
        const char *arg = argv[i], *v, *why;
        char bad[128];

        if (strcmp(arg, "-h") == 0 || strcmp(arg, "--help") == 0) {
            fprintf(out, "usage: bouquetctl %s [options]\n\n", verb_name);
            fputs(HELP, out);
            return BQCTL_EXIT_OK;
        } else if (strcmp(arg, "--json") == 0) {
            a->json = true;
        } else if (a->v == V_EVENTS && strcmp(arg, "--alerts") == 0) {
            a->alerts = true;
        } else if (is_opt(arg, "--data-dir")) {
            if (!(v = opt_value(argc, argv, &i, "--data-dir")))
                return usage_error(err, "argument %s: %s", "--data-dir", "expected one argument");
            a->data_dir = v;
        } else if (is_opt(arg, "--unit")) {
            if (!(v = opt_value(argc, argv, &i, "--unit")))
                return usage_error(err, "argument %s: %s", "--unit", "expected one argument");
            a->unit = v;
        } else if (is_opt(arg, "--max-records")) {
            if (!(v = opt_value(argc, argv, &i, "--max-records")))
                return usage_error(err, "argument %s: %s", "--max-records", "expected one argument");
            if (!positive(v, &a->max_records, &why))
                return usage_error(err, "argument --max-records: %s: '%s'", why, v);
        } else if (a->v == V_EVENTS && (is_opt(arg, "--count") || is_opt(arg, "-n"))) {
            const char *name = is_opt(arg, "--count") ? "--count" : "-n";
            if (!(v = opt_value(argc, argv, &i, name)))
                return usage_error(err, "argument %s: %s", "-n/--count", "expected one argument");
            if (!positive(v, &a->count, &why))
                return usage_error(err, "argument -n/--count: %s: '%s'", why, v);
        } else if (a->v == V_EVENTS && is_opt(arg, "--type")) {
            const char *badname;
            if (!(v = opt_value(argc, argv, &i, "--type")))
                return usage_error(err, "argument %s: %s", "--type", "expected one argument");
            badname = parse_types(v, a, bad, sizeof bad);
            if (badname)
                return usage_error(err,
                                   "argument --type: unknown record type %s (known: %s)", badname,
                                   "DEPOSIT,WEIGHT_DELTA,SENSOR_FAULT,SENSOR_OK,PAID,UNPAID,UNKNOWN,DONATION,"
                                   "GAP,RECOVERY,SHUTDOWN");
        } else {
            return usage_error(err, "unrecognized arguments: %s%s", arg, "");
        }
    }
    return -1;
}

static int status_exit(const char *overall)
{
    if (strcmp(overall, "OK") == 0)
        return BQCTL_EXIT_OK;
    if (strcmp(overall, "CORE DOWN") == 0)
        return BQCTL_EXIT_CORE_DOWN;
    return BQCTL_EXIT_DEGRADED; /* DEGRADED, UNKNOWN */
}

int bouquetctl_main(int argc, char **argv, ui_machine *m, FILE *out, FILE *err)
{
    ui_machine real;
    ui_snapshot *snap = NULL;
    size_t *rows = NULL, n = 0;
    args a;
    int rc = parse(argc, argv, &a, out, err);

    if (rc >= 0)
        return rc;
    if (!m) {
        ui_machine_real(&real);
        m = &real;
    }
    snap = malloc(sizeof *snap);
    if (!snap || ui_snapshot_build(snap, a.data_dir, a.unit, m, a.max_records, UI_LIVE_DATA_DIR) != 0) {
        free(snap);
        fprintf(err, "bouquetctl: out of memory\n");
        return BQCTL_EXIT_NO_LOG;
    }

    if (a.v == V_STATUS) {
        if (a.json)
            ui_json(out, snap, UI_J_GENERATED | UI_J_SOURCE | UI_J_OVERALL | UI_J_CORE | UI_J_DAEMONS |
                               UI_J_SENSORS | UI_J_BOOT | UI_J_LAST_VERDICT, NULL, 0, NULL);
        else
            ui_text_status(out, snap);
        rc = status_exit(snap->overall);
    } else if (snap->scan.error[0]) {
        fprintf(err, "bouquetctl: event log: %s\n", snap->scan.error);
        rc = BQCTL_EXIT_NO_LOG;
    } else if (a.v == V_EVENTS) {
        rows = malloc((snap->scan.n ? snap->scan.n : 1) * sizeof *rows);
        if (!rows) {
            fprintf(err, "bouquetctl: out of memory\n");
            rc = BQCTL_EXIT_NO_LOG;
            goto out;
        }
        for (size_t i = 0; i < snap->scan.n; i++) {
            uint8_t t = snap->scan.recs[i].type;
            bool filtered = a.have_types || a.alerts;
            if (!filtered || a.want[t] || (a.alerts && ui_is_alert(t)))
                rows[n++] = i;
        }
        if (n > a.count) { /* the newest count, oldest first */
            memmove(rows, rows + (n - a.count), a.count * sizeof *rows);
            n = a.count;
        }
        if (a.json)
            ui_json(out, snap, UI_J_GENERATED | UI_J_SOURCE | UI_J_LOG | UI_J_EVENTS, rows, n, NULL);
        else
            ui_text_events(out, snap, rows, n);
        rc = BQCTL_EXIT_OK;
    } else {
        if (a.json)
            ui_json(out, snap, UI_J_GENERATED | UI_J_SOURCE | UI_J_CORE | UI_J_DAEMONS | UI_J_LOG | UI_J_BOOT |
                               UI_J_COUNTS | UI_J_DISK, NULL, 0, NULL);
        else
            ui_text_health(out, snap);
        rc = BQCTL_EXIT_OK;
    }
    if (fflush(out) != 0 || ferror(out)) {
        fprintf(err, "bouquetctl: cannot write the output: %s\n", strerror(errno));
        rc = BQCTL_EXIT_DEGRADED;
    }
out:
    free(rows);
    ui_snapshot_free(snap);
    free(snap);
    return rc;
}

#ifndef UI_NO_MAIN
int main(int argc, char **argv)
{
    int rc = bouquetctl_main(argc, argv, NULL, stdout, stderr);

    if (fclose(stdout) != 0 && rc == BQCTL_EXIT_OK) {
        fprintf(stderr, "bouquetctl: cannot write the output: %s\n", strerror(errno));
        rc = BQCTL_EXIT_DEGRADED;
    }
    return rc;
}
#endif
