/*
 * bouquetctl: queries over the bouquet box's own state, start/stop/restart, and
 * sensor tare/calibration.
 *
 * Run on the Pi (installed by `sudo make install-ui`). status, events and
 * health read what the core already writes and never change anything; start,
 * stop and restart only ask systemd (systemctl) to start or stop the units, and
 * need root. tare and calibrate stop the core (the sensor daemons hold the GPIO
 * lines), run scaled's or pird's own calibration mode in this terminal, then
 * start the core again; they need root too. No networking here: the LAN page
 * stays read-only, so nobody on the network can re-zero the scale.
 */
#include "bouquetctl.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "../src/log/logrec.h"
#include "sensor_config.h"
#include "uiview.h"

static const char USAGE[] =
    "usage: bouquetctl [-h] {status,events,health} [options]\n"
    "       bouquetctl {start,stop,restart} [core|ui|all] [--unit UNIT] [--ui-unit UNIT]\n"
    "       bouquetctl tare [--force] [--state-dir DIR] [--bin-dir DIR] [--unit UNIT]\n"
    "       bouquetctl calibrate {scale REFERENCE_G BOUQUET_G | pir [--quiet SECONDS]}\n"
    "                            [--state-dir DIR] [--bin-dir DIR] [--unit UNIT]\n";

#define UI_UNIT_DEFAULT "bouquet-ui.service"
/* Where `make install` puts scaled and pird (the Makefile passes its BINDIR). */
#ifndef UI_BIN_DIR
#define UI_BIN_DIR "/usr/local/bin"
#endif

static const char HELP[] =
    "Queries over the bouquet box's state (read-only), and start/stop/restart.\n"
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
    "  start, stop, restart only (they take just --unit and this):\n"
    "  --ui-unit UNIT       systemd unit of the LAN page (default " UI_UNIT_DEFAULT ")\n"
    "  tare, calibrate only (they take just --unit and these):\n"
    "  --state-dir DIR      where the calibration files live (default " SCALED_STATE_DIR ")\n"
    "  --bin-dir DIR        where scaled and pird are installed (default " UI_BIN_DIR ")\n"
    "  --force              tare: accept a zero half a bouquet or more from the old one\n"
    "  --quiet SECONDS      calibrate pir: how long to watch the empty slot (5..600,\n"
    "                       default 30)\n"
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
    "  start    start the core (bouquetd.service: bouquetd, which starts logd,\n"
    "           logicd, scaled and pird), then the LAN page (bouquet-ui.service)\n"
    "  stop     stop the LAN page, then the core\n"
    "  restart  restart the core, then the LAN page\n"
    "           start/stop/restart take one optional target: core, ui or all\n"
    "           (default all). They ask systemd and need root: sudo bouquetctl start\n"
    "  tare     re-zero the scale: with the shelf empty, save its reading as the new\n"
    "           zero and keep the calibrated gain (scaled --tare); refused if the\n"
    "           shelf reads half a bouquet or more from the old zero, unless --force\n"
    "  calibrate scale REFERENCE_G BOUQUET_G\n"
    "           full scale calibration: weigh the empty shelf, then a known\n"
    "           REFERENCE_G mass; BOUQUET_G is one typical bouquet (scaled --calibrate)\n"
    "  calibrate pir\n"
    "           watch the deposit slot with nobody there, then time a few test drops,\n"
    "           and save the PIR's stuck-line limit (pird --calibrate)\n"
    "           tare and calibrate stop the core if it is running (the sensor daemons\n"
    "           hold the GPIO lines), run the tool here (it asks you to press Enter;\n"
    "           Ctrl-C aborts it without saving), then start the core again. They\n"
    "           need root: sudo bouquetctl tare\n"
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
    "  4  the event log could not be read (events, health)\n"
    "  5  start/stop/restart, tare/calibrate: systemd refused or failed (the message\n"
    "     names the unit), or another process still holds the sensor\n"
    "  6  tare/calibrate: the tool failed, refused the reading or was aborted;\n"
    "     nothing was saved\n";

typedef enum { V_STATUS, V_EVENTS, V_HEALTH, V_START, V_STOP, V_RESTART, V_TARE, V_CALIBRATE } verb;
typedef enum { T_ALL, T_CORE, T_UI } target;
typedef enum { S_NONE, S_SCALE, S_PIR } sensor_kind;

typedef struct {
    verb        v;
    target      t;
    bool        have_target;
    const char *data_dir;
    const char *unit;
    const char *ui_unit;
    /* tare, calibrate */
    sensor_kind sensor;
    const char *reference_g; /* calibrate scale, already checked */
    const char *bouquet_g;
    const char *quiet_s;     /* calibrate pir, NULL = the tool's default */
    const char *state_dir;
    const char *bin_dir;
    bool        force;
    size_t      max_records;
    bool        json;
    size_t      count;
    bool        want[256]; /* --type */
    bool        have_types;
    bool        alerts;
} args;

/*
 * nonnull(2): every caller passes a literal. Without it gcc -fsanitize=undefined
 * adds a fmt == NULL path and -Wformat-overflow fails the build on it.
 */
#if defined(__GNUC__)
__attribute__((nonnull(2)))
#endif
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

/* A whole number in lo..hi, nothing else (the same ranges scaled and pird accept). */
static bool in_range(const char *text, long lo, long hi)
{
    char *end;
    long n;

    errno = 0;
    n = strtol(text, &end, 10);
    return end != text && *end == '\0' && errno != ERANGE && n >= lo && n <= hi;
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

/* One argument of tare or calibrate. Returns -1 to go on, or an exit code. */
static int parse_tool_arg(int argc, char **argv, int *i, args *a, FILE *err)
{
    static const char *const PATH_OPTS[] = { "--state-dir", "--bin-dir", "--unit" };
    const char *arg = argv[*i], *v;

    if (arg[0] != '-') {
        if (a->v == V_CALIBRATE && a->sensor == S_NONE) {
            if (strcmp(arg, "scale") == 0)
                a->sensor = S_SCALE;
            else if (strcmp(arg, "pir") == 0)
                a->sensor = S_PIR;
            else
                return usage_error(err, "argument sensor: invalid choice: '%s' (choose from %s)", arg,
                                   "'scale', 'pir'");
            return -1;
        }
        if (a->sensor == S_SCALE && !a->bouquet_g) {
            if (!in_range(arg, 1, 1000000))
                return usage_error(err, "calibrate scale: not a weight in grams (1..1000000): '%s'%s", arg, "");
            if (!a->reference_g)
                a->reference_g = arg;
            else
                a->bouquet_g = arg;
            return -1;
        }
        return usage_error(err, "unrecognized arguments: %s%s", arg, "");
    }
    if (a->v == V_TARE && strcmp(arg, "--force") == 0) {
        a->force = true;
        return -1;
    }
    if (a->v == V_CALIBRATE && is_opt(arg, "--quiet")) {
        if (!(v = opt_value(argc, argv, i, "--quiet")))
            return usage_error(err, "argument %s: %s", "--quiet", "expected one argument");
        if (!in_range(v, 5, 600))
            return usage_error(err, "argument --quiet: must be 5..600 seconds: '%s'%s", v, "");
        a->quiet_s = v;
        return -1;
    }
    for (size_t k = 0; k < sizeof PATH_OPTS / sizeof PATH_OPTS[0]; k++) {
        const char *name = PATH_OPTS[k];
        if (!is_opt(arg, name))
            continue;
        if (!(v = opt_value(argc, argv, i, name)))
            return usage_error(err, "argument %s: %s", name, "expected one argument");
        if (v[0] == '\0' || v[0] == '-')
            return usage_error(err, "argument %s: not a name: '%s'", name, v);
        if (k == 0)
            a->state_dir = v;
        else if (k == 1)
            a->bin_dir = v;
        else
            a->unit = v;
        return -1;
    }
    return usage_error(err, "unrecognized arguments: %s%s", arg, "");
}

/* Returns -1 to go on, or an exit code. */
static int parse(int argc, char **argv, args *a, FILE *out, FILE *err)
{
    const char *verb_name;

    memset(a, 0, sizeof *a);
    a->data_dir = UI_LIVE_DATA_DIR;
    a->unit = "bouquetd.service";
    a->ui_unit = UI_UNIT_DEFAULT;
    a->max_records = UI_DEFAULT_MAX_RECORDS;
    a->count = 20;
    a->state_dir = SCALED_STATE_DIR;
    a->bin_dir = UI_BIN_DIR;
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
    else if (strcmp(verb_name, "start") == 0)
        a->v = V_START;
    else if (strcmp(verb_name, "stop") == 0)
        a->v = V_STOP;
    else if (strcmp(verb_name, "restart") == 0)
        a->v = V_RESTART;
    else if (strcmp(verb_name, "tare") == 0)
        a->v = V_TARE;
    else if (strcmp(verb_name, "calibrate") == 0)
        a->v = V_CALIBRATE;
    else
        return usage_error(err, "argument verb: invalid choice: '%s' (choose from %s)", verb_name,
                           "'status', 'events', 'health', 'start', 'stop', 'restart', 'tare', 'calibrate'");

    for (int i = 2; i < argc; i++) {
        const char *arg = argv[i], *v, *why;
        bool control = a->v == V_START || a->v == V_STOP || a->v == V_RESTART;
        bool tool = a->v == V_TARE || a->v == V_CALIBRATE;
        char bad[128];

        if (strcmp(arg, "-h") == 0 || strcmp(arg, "--help") == 0) {
            fprintf(out, "usage: bouquetctl %s [options]\n\n", verb_name);
            fputs(HELP, out);
            return BQCTL_EXIT_OK;
        } else if (tool) {
            int rc = parse_tool_arg(argc, argv, &i, a, err);
            if (rc >= 0)
                return rc;
        } else if (control && arg[0] != '-') {
            if (a->have_target)
                return usage_error(err, "unrecognized arguments: %s%s", arg, "");
            if (strcmp(arg, "all") == 0)
                a->t = T_ALL;
            else if (strcmp(arg, "core") == 0)
                a->t = T_CORE;
            else if (strcmp(arg, "ui") == 0)
                a->t = T_UI;
            else
                return usage_error(err, "argument target: invalid choice: '%s' (choose from %s)", arg,
                                   "'core', 'ui', 'all'");
            a->have_target = true;
        } else if (control && is_opt(arg, "--ui-unit")) {
            if (!(v = opt_value(argc, argv, &i, "--ui-unit")))
                return usage_error(err, "argument %s: %s", "--ui-unit", "expected one argument");
            a->ui_unit = v;
        } else if (control && !is_opt(arg, "--unit")) {
            return usage_error(err, "unrecognized arguments: %s%s", arg, "");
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
    if (a->v == V_CALIBRATE) {
        if (a->sensor == S_NONE)
            return usage_error(err, "calibrate: which sensor? %s%s", "choose from 'scale', 'pir'", "");
        if (a->sensor == S_SCALE && !a->bouquet_g)
            return usage_error(err, "calibrate scale: %s%s",
                               "needs REFERENCE_G BOUQUET_G (the reference mass and one bouquet, in grams)", "");
        if (a->sensor != S_PIR && a->quiet_s)
            return usage_error(err, "argument --quiet: %s%s", "only for calibrate pir", "");
    }
    return -1;
}

/*
 * ActiveState values for which the core holds (or is about to hold) the
 * sensors. "deactivating" is not one: someone else is stopping it, and we must
 * not start it again afterwards; if its daemons still hold the line, the /proc
 * check below refuses.
 */
static bool core_running(const char *active)
{
    return strcmp(active, "active") == 0 || strcmp(active, "activating") == 0 ||
           strcmp(active, "reloading") == 0;
}

/*
 * tare, calibrate: stop the core if it runs, make sure nothing else holds the
 * sensor, run the tool here, and start the core again even if the tool failed,
 * so a calibration never leaves the box down.
 */
static int sensor_tool(const args *a, ui_machine *m, FILE *out, FILE *err)
{
    const char *daemon = a->sensor == S_PIR ? "pird" : "scaled";
    const char *what = a->v == V_TARE ? "tare" : a->sensor == S_PIR ? "PIR calibration" : "scale calibration";
    char path[PATH_MAX], e[UI_ERR_MAX];
    char *argv[12];
    int n = 0, rc = BQCTL_EXIT_OK, trc;
    bool was_running = false;
    ui_show show;
    ui_proc p;

    if (snprintf(path, sizeof path, "%s/%s", a->bin_dir, daemon) >= (int)sizeof path)
        return usage_error(err, "argument --bin-dir: %s%s", "path too long", "");
    argv[n++] = path;
    if (a->v == V_TARE) {
        argv[n++] = "--tare";
        if (a->force)
            argv[n++] = "--force";
    } else {
        argv[n++] = "--calibrate";
        if (a->sensor == S_SCALE) {
            argv[n++] = (char *)a->reference_g;
            argv[n++] = (char *)a->bouquet_g;
        } else if (a->quiet_s) {
            argv[n++] = "--quiet";
            argv[n++] = (char *)a->quiet_s;
        }
    }
    argv[n++] = "--state-dir";
    argv[n++] = (char *)a->state_dir;
    argv[n] = NULL;

    /* 1. The core's sensor daemons hold the GPIO lines: stop it first. */
    e[0] = '\0';
    if (m->systemd_show(m, a->unit, &show, e, sizeof e) != 0)
        fprintf(err, "bouquetctl: cannot ask systemd about %s (%s); going on as if it is stopped\n", a->unit,
                e[0] ? e : "failed");
    else
        was_running = core_running(show.active);
    if (was_running) {
        fprintf(out, "stopping %s so %s can use the sensor\n", a->unit, daemon);
        fflush(out);
        e[0] = '\0';
        if (m->systemd_control(m, "stop", a->unit, e, sizeof e) != 0) {
            fprintf(err, "bouquetctl: stop %s: %s\n", a->unit, e[0] ? e : "failed");
            rc = BQCTL_EXIT_CONTROL;
            goto out; /* still running: nothing to start again */
        }
    }

    /* 2. Anything else on the line (make run, a hand-started daemon) would make the tool fail. */
    if (ui_find_by_comm(m->proc_root, daemon, m->clk_tck, &p) > 0) {
        fprintf(err, "bouquetctl: %s is still running (pid %d) outside %s: stop it first "
                     "(Ctrl-C a `make run`)\n", daemon, p.pid, a->unit);
        rc = BQCTL_EXIT_CONTROL;
        goto restart;
    }

    /* 3. The tool talks to the operator directly. */
    fflush(out);
    e[0] = '\0';
    trc = m->run_tool(m, argv, e, sizeof e);
    if (trc < 0) {
        fprintf(err, "bouquetctl: %s\n", e[0] ? e : "the tool could not be started");
        rc = BQCTL_EXIT_TOOL;
    } else if (trc != 0) {
        fprintf(err, "bouquetctl: %s exited with %d: %s not saved\n", daemon, trc, what);
        rc = BQCTL_EXIT_TOOL;
    } else {
        fprintf(out, "%s saved in %s\n", what, a->state_dir);
    }

restart:
    /* 4. Back to how it was. The daemons read the new calibration as they start. */
    if (was_running) {
        e[0] = '\0';
        if (m->systemd_control(m, "start", a->unit, e, sizeof e) != 0) {
            fprintf(err, "bouquetctl: start %s: %s: the box is DOWN, run: sudo bouquetctl start core\n",
                    a->unit, e[0] ? e : "failed");
            if (rc == BQCTL_EXIT_OK)
                rc = BQCTL_EXIT_CONTROL;
        } else {
            fprintf(out, "started %s\n", a->unit);
        }
    }
out:
    if (rc != BQCTL_EXIT_OK && geteuid() != 0)
        fprintf(err, "bouquetctl: tare and calibrate need root: sudo bouquetctl %s\n",
                a->v == V_TARE ? "tare" : "calibrate ...");
    if (fflush(out) != 0 || ferror(out)) {
        fprintf(err, "bouquetctl: cannot write the output: %s\n", strerror(errno));
        if (rc == BQCTL_EXIT_OK)
            rc = BQCTL_EXIT_DEGRADED;
    }
    return rc;
}

static int status_exit(const char *overall)
{
    if (strcmp(overall, "OK") == 0)
        return BQCTL_EXIT_OK;
    if (strcmp(overall, "CORE DOWN") == 0)
        return BQCTL_EXIT_CORE_DOWN;
    return BQCTL_EXIT_DEGRADED; /* DEGRADED, UNKNOWN */
}

/*
 * start/stop/restart: the core first on start and restart (so the page has
 * something to show), the page first on stop. Every unit is tried even if one
 * fails; exit 5 if any failed.
 */
static int control(const args *a, ui_machine *m, FILE *out, FILE *err)
{
    static const char *const ACTION[] = { [V_START] = "start", [V_STOP] = "stop", [V_RESTART] = "restart" };
    static const char *const DONE[] = { [V_START] = "started", [V_STOP] = "stopped", [V_RESTART] = "restarted" };
    const char *units[2];
    bool core = a->t != T_UI, ui = a->t != T_CORE;
    int n = 0, rc = BQCTL_EXIT_OK;

    if (a->v == V_STOP) {
        if (ui)
            units[n++] = a->ui_unit;
        if (core)
            units[n++] = a->unit;
    } else {
        if (core)
            units[n++] = a->unit;
        if (ui)
            units[n++] = a->ui_unit;
    }
    for (int i = 0; i < n; i++) {
        if (units[i][0] == '\0' || units[i][0] == '-')
            return usage_error(err, "not a unit name: '%s'%s", units[i], "");
    }
    for (int i = 0; i < n; i++) {
        char e[UI_ERR_MAX];
        e[0] = '\0';
        if (m->systemd_control(m, ACTION[a->v], units[i], e, sizeof e) != 0) {
            fprintf(err, "bouquetctl: %s %s: %s\n", ACTION[a->v], units[i], e[0] ? e : "failed");
            rc = BQCTL_EXIT_CONTROL;
        } else {
            fprintf(out, "%s %s\n", DONE[a->v], units[i]);
        }
    }
    if (rc != BQCTL_EXIT_OK && geteuid() != 0)
        fprintf(err, "bouquetctl: start, stop and restart need root: sudo bouquetctl %s\n", ACTION[a->v]);
    if (fflush(out) != 0 || ferror(out)) {
        fprintf(err, "bouquetctl: cannot write the output: %s\n", strerror(errno));
        if (rc == BQCTL_EXIT_OK)
            rc = BQCTL_EXIT_DEGRADED;
    }
    return rc;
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
    if (a.v == V_START || a.v == V_STOP || a.v == V_RESTART)
        return control(&a, m, out, err);
    if (a.v == V_TARE || a.v == V_CALIBRATE)
        return sensor_tool(&a, m, out, err);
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
