#include "uimodel.h"

#include <ctype.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/statvfs.h>
#include <time.h>

#include "../src/ipc/msg.h"
#include "../src/log/logrec.h"
#include "../src/sensors/sensord_common.h"
#include "logicd_config.h"

#define MAX_CHILDREN 64

typedef struct {
    const char *name;
    int         source; /* logicd's source number, also SENSOR_OK's value */
    const char *daemon;
    const char *what;
    int32_t     reason; /* the SENSOR_FAULT value this sensor's daemon reports */
    const char *reason_text;
} sensor_def;

static const sensor_def SENSORS[UI_N_SENSORS] = {
    { "pir", SM_SRC_PIRD, "pird", "deposit sensor (PIR in the cash box)", BQ_FAULT_PIR_STUCK,
      "PIR stuck active" },
    { "scale", SM_SRC_SCALED, "scaled", "shelf scale (load cell + HX711)", BQ_FAULT_SCALE_NO_DATA,
      "no HX711 data" },
};

int ui_fmt(char *out, size_t len, const char *fmt, ...)
{
    va_list ap;
    int n;

    va_start(ap, fmt);
    n = vsnprintf(out, len, fmt, ap);
    va_end(ap);
    return n;
}

static int sensor_by_source(int32_t v)
{
    for (int i = 0; i < UI_N_SENSORS; i++)
        if (SENSORS[i].source == v)
            return i;
    return -1;
}

static int sensor_by_reason(int32_t v)
{
    for (int i = 0; i < UI_N_SENSORS; i++)
        if (SENSORS[i].reason == v)
            return i;
    return -1;
}

bool ui_is_alert(uint8_t type)
{
    return type == LOG_T_UNPAID || type == LOG_T_UNKNOWN || type == LOG_T_SENSOR_FAULT ||
           type == LOG_T_GAP || type == LOG_T_RECOVERY;
}

void ui_local_time(double wall_s, char *out, size_t len)
{
    time_t t = (time_t)wall_s;
    struct tm tm;

    if (!localtime_r(&t, &tm) || strftime(out, len, "%Y-%m-%d %H:%M:%S", &tm) == 0)
        ui_fmt(out, len, "?");
}

static void fault_text(int32_t v, char *out, size_t len)
{
    int i = sensor_by_reason(v);

    if (v == LOGICD_FAULT_DISCONNECT)
        ui_fmt(out, len, "a sensor disconnected from logicd (logicd does not record which)");
    else if (i >= 0)
        ui_fmt(out, len, "%s: %s (reason %d)", SENSORS[i].name, SENSORS[i].reason_text, (int)v);
    else
        ui_fmt(out, len, "sensor fault, reason %d", (int)v);
}

void ui_describe(const ui_rec *r, char *out, size_t len)
{
    int32_t v = r->value;
    long long mag = v < 0 ? -(long long)v : (long long)v;
    int s;

    switch (r->type) {
    case LOG_T_DEPOSIT:
        if (v > 0)
            ui_fmt(out, len, "deposit, beam broken %d ms", (int)v);
        else
            ui_fmt(out, len, "deposit");
        return;
    case LOG_T_WEIGHT_DELTA:
        ui_fmt(out, len, "weight %s %lld g", v < 0 ? "removed" : "added", mag);
        return;
    case LOG_T_SENSOR_FAULT:
        fault_text(v, out, len);
        return;
    case LOG_T_SENSOR_OK:
        s = sensor_by_source(v);
        if (s >= 0)
            ui_fmt(out, len, "%s OK", SENSORS[s].name);
        else
            ui_fmt(out, len, "sensor %d OK", (int)v);
        return;
    case LOG_T_PAID:
        ui_fmt(out, len, "PAID: %d g taken, matched to a deposit", (int)v);
        return;
    case LOG_T_UNPAID:
        ui_fmt(out, len, "UNPAID: %d g taken, no deposit in the window", (int)v);
        return;
    case LOG_T_UNKNOWN:
        ui_fmt(out, len, "UNKNOWN: %d g taken, not judged (a sensor was in doubt or too many open takes)",
                 (int)v);
        return;
    case LOG_T_DONATION:
        ui_fmt(out, len, "DONATION: a deposit with no take");
        return;
    case LOG_T_GAP:
        ui_fmt(out, len, "%d log events lost (sequence gap)", (int)v);
        return;
    case LOG_T_RECOVERY:
        ui_fmt(out, len, "logd restarted after an abrupt stop (%d damaged records skipped)", (int)v);
        return;
    case LOG_T_SHUTDOWN:
        ui_fmt(out, len, "logd shut down cleanly");
        return;
    default:
        ui_fmt(out, len, "type %d value %d", (int)r->type, (int)v);
        return;
    }
}

static bool all_digits(const char *s)
{
    if (*s == '\0')
        return false;
    for (; *s; s++)
        if (!isdigit((unsigned char)*s))
            return false;
    return true;
}

/* ---- core and daemons ---------------------------------------------------- */

/*
 * systemd has nothing running, but a bouquetd may have been started by hand
 * (make run). Adopt it only if there is exactly one. Returns true if adopted;
 * with several it leaves a reason in core->why and returns false.
 */
static bool adopt_manual(ui_core *core, ui_machine *m, const char *unit)
{
    ui_proc p;
    double up;
    int n = ui_find_by_comm(m->proc_root, "bouquetd", m->clk_tck, &p);

    if (n > 1) {
        ui_fmt(core->why, sizeof core->why,
               "%s is inactive and %d bouquetd processes are running: cannot tell which one to report",
               unit, n);
        return false;
    }
    if (n < 1)
        return false;
    core->state = "UP";
    core->manual = true;
    core->main_pid = p.pid;
    if (ui_boot_seconds(m->proc_root, &up) == 0 && up > p.start_s)
        core->for_s = up - p.start_s;
    ui_fmt(core->why, sizeof core->why,
           "bouquetd (pid %d) is running outside systemd: daemon states are inferred from /proc "
           "and nothing restarts it",
           p.pid);
    return true;
}

static void core_state(ui_core *core, ui_machine *m, const char *unit, uint64_t now_mono_ns)
{
    ui_show p;

    memset(core, 0, sizeof *core);
    ui_fmt(core->unit, sizeof core->unit, "%s", unit);
    core->state = "UNKNOWN";
    core->main_pid = -1;
    core->n_restarts = -1;
    core->for_s = -1.0;
    if (m->systemd_show(m, unit, &p, core->error, sizeof core->error) != 0) {
        if (core->error[0] == '\0')
            ui_fmt(core->error, sizeof core->error, "unknown error");
        ui_fmt(core->why, sizeof core->why, "cannot ask systemd about %s: %s", unit, core->error);
        return;
    }
    core->has_show = true;
    ui_fmt(core->active_state, sizeof core->active_state, "%s", p.active);
    ui_fmt(core->sub_state, sizeof core->sub_state, "%s", p.sub);
    ui_fmt(core->status_text, sizeof core->status_text, "%s", p.status_text);
    if (all_digits(p.main_pid))
        core->main_pid = strtol(p.main_pid, NULL, 10);
    if (all_digits(p.n_restarts))
        core->n_restarts = strtol(p.n_restarts, NULL, 10);
    if (all_digits(p.since)) {
        double since_ns = strtod(p.since, NULL) * 1000.0;
        if (since_ns > 0) {
            double d = ((double)now_mono_ns - since_ns) / 1e9;
            core->for_s = d > 0 ? d : 0.0;
        }
    }
    if (strcmp(p.load, "loaded") != 0) {
        core->state = "DOWN";
        ui_fmt(core->why, sizeof core->why, "%s is not installed (LoadState=%s)", unit,
                 p.load[0] ? p.load : "?");
    } else if (strcmp(p.active, "active") == 0 || strcmp(p.active, "reloading") == 0) {
        core->state = "UP";
    } else if (strcmp(p.active, "activating") == 0 && strncmp(p.sub, "start", 5) == 0) {
        core->state = "STARTING";
        ui_fmt(core->why, sizeof core->why, "bouquetd is starting");
    } else if (strcmp(p.active, "inactive") == 0 && core->main_pid <= 0 && adopt_manual(core, m, unit)) {
        /* adopted: state, pid and why are set */
    } else {
        core->state = "DOWN";
        if (core->why[0] == '\0')
            ui_fmt(core->why, sizeof core->why, "%s is %s (%s): nothing is watching the box", unit,
                     p.active, p.sub);
    }
}

static void proc_row(ui_proc_row *row, const char *name, const char *state, const ui_proc *p,
                     bool has_uptime, double uptime_now)
{
    row->name = name;
    row->state = state;
    row->pid = 0;
    row->uptime_s = -1.0;
    row->rss_kb = -1;
    row->fds = -1;
    row->cpu_s = -1.0;
    if (p) {
        row->pid = p->pid;
        row->rss_kb = p->rss_kb;
        row->fds = p->fds;
        row->cpu_s = p->cpu_s;
        if (has_uptime)
            row->uptime_s = uptime_now - p->start_s > 0 ? uptime_now - p->start_s : 0.0;
    }
}

static const ui_proc *find_proc(const ui_proc *procs, int n, const char *comm)
{
    for (int i = 0; i < n; i++)
        if (strcmp(procs[i].comm, comm) == 0)
            return &procs[i]; /* the first one wins */
    return NULL;
}

/* bouquetd's children with the supervisor's word for each, plus /proc numbers. */
static void daemon_rows(ui_snapshot *s, ui_machine *m, ui_proc *procs, int *nprocs)
{
    static const char *LOWER[] = { "up", "starting", "down", "unknown" };
    ui_core *core = &s->core;
    const char *states[UI_N_DAEMONS];
    ui_proc bouquetd;
    bool have_bouquetd = false, has_uptime = false;
    double uptime_now = 0;
    const char *core_lower;

    *nprocs = 0;
    if ((strcmp(core->state, "UP") == 0 || strcmp(core->state, "STARTING") == 0) && core->main_pid > 0) {
        has_uptime = ui_boot_seconds(m->proc_root, &uptime_now) == 0;
        have_bouquetd = ui_read_proc(m->proc_root, (int)core->main_pid, m->clk_tck, &bouquetd);
        *nprocs = ui_children(m->proc_root, (int)core->main_pid, m->clk_tck, procs, MAX_CHILDREN);
    }
    if (strcmp(core->state, "UNKNOWN") == 0) {
        for (int i = 0; i < UI_N_DAEMONS; i++)
            states[i] = "unknown";
    } else if (strcmp(core->state, "DOWN") == 0) {
        for (int i = 0; i < UI_N_DAEMONS; i++)
            states[i] = "down";
    } else if (core->manual) {
        /* no STATUS= without systemd: all /proc can say is whether the child exists */
        for (int i = 0; i < UI_N_DAEMONS; i++)
            states[i] = find_proc(procs, *nprocs, UI_DAEMONS[i]) ? "up" : "off";
    } else if (!ui_parse_status_text(core->status_text, states)) {
        for (int i = 0; i < UI_N_DAEMONS; i++)
            states[i] = "unknown"; /* bouquetd has not sent STATUS= yet */
    } else {
        for (int i = 0; i < UI_N_DAEMONS; i++)
            if (!states[i])
                states[i] = "off";
    }
    for (int i = 0; i < UI_N_DAEMONS; i++)
        proc_row(&s->daemons[i], UI_DAEMONS[i], states[i], find_proc(procs, *nprocs, UI_DAEMONS[i]),
                 has_uptime, uptime_now);
    core_lower = strcmp(core->state, "UP") == 0 ? LOWER[0]
               : strcmp(core->state, "STARTING") == 0 ? LOWER[1]
               : strcmp(core->state, "DOWN") == 0 ? LOWER[2] : LOWER[3];
    proc_row(&core->proc, "bouquetd", core_lower, have_bouquetd ? &bouquetd : NULL, has_uptime, uptime_now);
}

/* ---- boot and records ---------------------------------------------------- */

static void strip_nl(char *s)
{
    size_t n = strlen(s);
    while (n > 0 && isspace((unsigned char)s[n - 1]))
        s[--n] = '\0';
}

/* The boot counter logd stamps on records now, if logd has run this boot. */
static void current_boot(ui_snapshot *s, const char *data_dir, ui_machine *m)
{
    char path[1024], uuid[UI_UUID_MAX], kernel[128];
    uint32_t counter;
    FILE *f;

    s->has_boot = false;
    ui_fmt(path, sizeof path, "%s/boot.state", data_dir);
    if (!ui_read_boot_state(path, &counter, uuid)) {
        ui_fmt(s->boot_note, sizeof s->boot_note, "boot.state missing or unreadable");
        return;
    }
    f = fopen(m->boot_id_path, "r");
    if (!f || !fgets(kernel, sizeof kernel, f)) {
        if (f)
            fclose(f);
        ui_fmt(s->boot_note, sizeof s->boot_note, "cannot read the kernel boot id");
        return;
    }
    fclose(f);
    strip_nl(kernel);
    if (strcmp(uuid, kernel) != 0) {
        ui_fmt(s->boot_note, sizeof s->boot_note,
                 "logd has not started this boot (boot.state is from boot %u)", (unsigned)counter);
        return;
    }
    s->has_boot = true;
    s->boot = counter;
    s->boot_note[0] = '\0';
}

void ui_event_of(const ui_snapshot *s, size_t i, ui_event *e)
{
    const ui_rec *r = &s->scan.recs[i];
    double age;

    e->r = r;
    e->type = ui_type_name(r->type);
    e->age_exact = s->has_boot && r->boot_id == s->boot;
    age = e->age_exact ? ((double)s->now_mono_ns - (double)r->mono_ns) / 1e9 : s->now_wall - (double)r->wall_s;
    e->age_s = age > 0 ? age : 0.0;
    e->alert = ui_is_alert(r->type);
    ui_describe(r, e->detail, sizeof e->detail);
    ui_local_time((double)r->wall_s, e->time, sizeof e->time);
}

size_t ui_events_shown_from(const ui_snapshot *s)
{
    return s->scan.n > UI_EVENTS_SHOWN ? s->scan.n - UI_EVENTS_SHOWN : 0;
}

static void count(ui_counts *c, const ui_rec *r)
{
    switch (r->type) {
    case LOG_T_WEIGHT_DELTA:
        if (r->value < 0)
            c->weight_removed++;
        else
            c->weight_added++;
        break;
    case LOG_T_DEPOSIT: c->deposit++; break;
    case LOG_T_PAID: c->paid++; break;
    case LOG_T_UNPAID: c->unpaid++; break;
    case LOG_T_UNKNOWN: c->unknown++; break;
    case LOG_T_DONATION: c->donation++; break;
    case LOG_T_SENSOR_FAULT: c->sensor_fault++; break;
    case LOG_T_SENSOR_OK: c->sensor_ok++; break;
    case LOG_T_GAP: c->gap++; break;
    case LOG_T_RECOVERY: c->recovery++; break;
    default: break;
    }
}

/* ---- sensors ------------------------------------------------------------- */

typedef enum { RS_DOUBT, RS_OK, RS_FAULT } rstate;

typedef struct {
    rstate        st;
    const ui_rec *rec;
    char          note[UI_TEXT]; /* "" = none */
} rslot;

static void set_slot(rslot *s, rstate st, const ui_rec *rec, const char *note)
{
    s->st = st;
    s->rec = rec;
    ui_fmt(s->note, sizeof s->note, "%s", note);
}

static bool is_fresh(const ui_snapshot *s, const ui_rec *r, uint64_t start_ns)
{
    return s->has_boot && r->boot_id == s->boot && r->mono_ns >= start_ns;
}

/* logicd's sensor transitions since it started, from its fresh records. */
static void replay_sensors(const ui_snapshot *s, uint64_t start_ns, rslot st[UI_N_SENSORS])
{
    rslot saved[UI_N_SENSORS];
    const ui_rec *pending = NULL; /* an unattributed disconnect */
    char when[32], note[UI_TEXT];

    memset(saved, 0, sizeof saved);
    for (int i = 0; i < UI_N_SENSORS; i++)
        set_slot(&st[i], RS_DOUBT, NULL, ""); /* logicd starts with both in doubt */
    for (size_t k = 0; k < s->scan.n; k++) {
        const ui_rec *r = &s->scan.recs[k];
        int i;

        if (!is_fresh(s, r, start_ns))
            continue;
        if (r->type == LOG_T_SENSOR_OK && (i = sensor_by_source(r->value)) >= 0) {
            if (pending) { /* an OK is logged only for a faulted sensor: the disconnect was i's */
                st[1 - i] = saved[1 - i];
                pending = NULL;
            }
            set_slot(&st[i], RS_OK, r, "");
        } else if (r->type == LOG_T_SENSOR_FAULT && (i = sensor_by_reason(r->value)) >= 0) {
            if (pending) { /* a named fault is logged only for an OK sensor: the disconnect was the other's */
                set_slot(&st[1 - i], RS_FAULT, pending, "disconnected from logicd");
                pending = NULL;
            }
            set_slot(&st[i], RS_FAULT, r, "");
        } else if (r->type == LOG_T_SENSOR_FAULT) {
            int nok = 0, which = -1;
            for (int j = 0; j < UI_N_SENSORS; j++)
                if (st[j].st == RS_OK) {
                    nok++;
                    if (which < 0)
                        which = j;
                }
            if (pending) { /* the second one takes the sensor that was still OK */
                for (int j = 0; j < UI_N_SENSORS; j++)
                    set_slot(&st[j], RS_FAULT, r, "disconnected from logicd (both sensors)");
                pending = NULL;
            } else if (nok == 1) {
                set_slot(&st[which], RS_FAULT, r, "disconnected from logicd");
            } else if (nok == UI_N_SENSORS) {
                pending = r;
                memcpy(saved, st, sizeof saved);
                ui_local_time((double)r->wall_s, when, sizeof when);
                ui_fmt(note, sizeof note, "a sensor disconnected at %s and logicd does not record which", when);
                for (int j = 0; j < UI_N_SENSORS; j++)
                    set_slot(&st[j], RS_DOUBT, r, note);
            }
        } else if (r->type == LOG_T_GAP) {
            ui_fmt(note, sizeof note, "%d log events were lost after the last record about it", (int)r->value);
            for (int j = 0; j < UI_N_SENSORS; j++)
                if (st[j].st != RS_DOUBT || st[j].rec != NULL)
                    set_slot(&st[j], RS_DOUBT, st[j].rec, note);
        }
    }
}

static const char *daemon_state(const ui_snapshot *s, const char *name)
{
    for (int i = 0; i < UI_N_DAEMONS; i++)
        if (strcmp(s->daemons[i].name, name) == 0)
            return s->daemons[i].state;
    return "unknown";
}

static void sensor_rows(ui_snapshot *s, const ui_proc *procs, int nprocs)
{
    const ui_proc *logicd = find_proc(procs, nprocs, "logicd");
    uint64_t start_ns = logicd ? (uint64_t)(logicd->start_s * 1e9) : 0;
    const char *logicd_state = daemon_state(s, "logicd");
    rslot st[UI_N_SENSORS];

    replay_sensors(s, start_ns, st);
    for (int i = 0; i < UI_N_SENSORS; i++) {
        ui_sensor_row *row = &s->sensors[i];
        const char *dstate = daemon_state(s, SENSORS[i].daemon);
        const ui_rec *rec = st[i].rec;
        char when[UI_TEXT] = "", what[UI_TEXT], t[32];

        row->name = SENSORS[i].name;
        row->daemon = SENSORS[i].daemon;
        row->what = SENSORS[i].what;
        row->record = rec;
        if (rec) {
            ui_local_time((double)rec->wall_s, t, sizeof t);
            ui_fmt(when, sizeof when, "%s, log seq %u", t, (unsigned)rec->seq);
        }
        if (strcmp(s->core.state, "DOWN") == 0) {
            row->state = "UNKNOWN";
            ui_fmt(row->detail, sizeof row->detail, "the core is down: nothing reads this sensor");
        } else if (strcmp(s->core.state, "UNKNOWN") == 0) {
            row->state = "UNKNOWN";
            ui_fmt(row->detail, sizeof row->detail, "the core's state is unknown (%s)", s->core.error);
        } else if (s->scan.error[0]) {
            row->state = "UNKNOWN";
            ui_fmt(row->detail, sizeof row->detail, "the event log cannot be read: %s", s->scan.error);
        } else if (strcmp(logicd_state, "up") != 0) {
            row->state = "UNKNOWN";
            ui_fmt(row->detail, sizeof row->detail, "logicd is %s: nobody judges sensor input", logicd_state);
        } else if (st[i].st == RS_FAULT) {
            if (st[i].note[0])
                ui_fmt(what, sizeof what, "%s", st[i].note);
            else
                ui_describe(rec, what, sizeof what);
            row->state = "FAULT";
            ui_fmt(row->detail, sizeof row->detail, "%s at %s; %s is %s", what, when, SENSORS[i].daemon, dstate);
        } else if (strcmp(dstate, "up") != 0) {
            row->state = "DOWN";
            ui_fmt(row->detail, sizeof row->detail, "%s is %s (supervisor)", SENSORS[i].daemon, dstate);
        } else if (st[i].st == RS_OK) {
            row->state = "OK";
            ui_fmt(row->detail, sizeof row->detail, "since %s", when);
        } else if (st[i].note[0]) {
            row->state = "UNKNOWN";
            ui_fmt(row->detail, sizeof row->detail, "%s", st[i].note);
        } else if (!s->has_boot) {
            row->state = "UNKNOWN";
            ui_fmt(row->detail, sizeof row->detail, "cannot tell which records are from this boot: %s",
                     s->boot_note);
        } else {
            row->state = "UNKNOWN";
            ui_fmt(row->detail, sizeof row->detail,
                     "no record about it since logicd started "
                     "(logicd holds a sensor in doubt until it reports OK)");
        }
    }
}

/* ---- the snapshot -------------------------------------------------------- */

static void add_reason(ui_snapshot *s, const char *fmt, const char *a, const char *b)
{
    if (s->n_reasons < UI_MAX_REASONS)
        ui_fmt(s->reasons[s->n_reasons++], UI_TEXT, fmt, a, b);
}

static void overall(ui_snapshot *s)
{
    s->n_reasons = 0;
    if (strcmp(s->core.state, "DOWN") == 0) {
        s->overall = "CORE DOWN";
        add_reason(s, "%s%s", s->core.why, "");
        return;
    }
    if (strcmp(s->core.state, "UNKNOWN") == 0) {
        s->overall = "UNKNOWN";
        add_reason(s, "%s%s", s->core.why, "");
        return;
    }
    if (strcmp(s->core.state, "STARTING") == 0 || s->core.manual)
        add_reason(s, "%s%s", s->core.why, "");
    for (int i = 0; i < UI_N_DAEMONS; i++)
        if (strcmp(s->daemons[i].state, "up") != 0 && strcmp(s->daemons[i].state, "off") != 0)
            add_reason(s, "%s is %s", s->daemons[i].name, s->daemons[i].state);
    for (int i = 0; i < UI_N_SENSORS; i++)
        if (strcmp(s->sensors[i].state, "OK") != 0)
            add_reason(s, "%s: %s", s->sensors[i].name, s->sensors[i].state);
    if (s->scan.error[0])
        add_reason(s, "event log: %s%s", s->scan.error, "");
    s->overall = s->n_reasons ? "DEGRADED" : "OK";
}

static void disk(ui_snapshot *s, const char *data_dir)
{
    struct statvfs v;
    uint64_t frsize;

    s->disk_error[0] = '\0';
    if (statvfs(data_dir, &v) != 0) {
        ui_describe_errno(errno, data_dir, s->disk_error, sizeof s->disk_error);
        return;
    }
    frsize = v.f_frsize ? (uint64_t)v.f_frsize : (uint64_t)v.f_bsize;
    s->disk_total = (uint64_t)v.f_blocks * frsize;
    s->disk_used = ((uint64_t)v.f_blocks - (uint64_t)v.f_bfree) * frsize;
    s->disk_free = (uint64_t)v.f_bavail * frsize;
    s->disk_used_pct = s->disk_total ? 100.0 * (double)s->disk_used / (double)s->disk_total : 0.0;
}

/* os.path.normpath, lexically: no symlinks are followed. */
static void normpath(const char *in, char *out, size_t len)
{
    char buf[1024], *parts[128], *tok, *save = NULL;
    int n = 0;
    bool abs = in[0] == '/';
    size_t used = 0;

    ui_fmt(buf, sizeof buf, "%s", in);
    for (tok = strtok_r(buf, "/", &save); tok; tok = strtok_r(NULL, "/", &save)) {
        if (strcmp(tok, ".") == 0)
            continue;
        if (strcmp(tok, "..") == 0) {
            if (n > 0 && strcmp(parts[n - 1], "..") != 0) {
                n--;
                continue;
            }
            if (abs)
                continue;
        }
        if (n < 128)
            parts[n++] = tok;
    }
    out[0] = '\0';
    if (abs)
        used += (size_t)ui_fmt(out, len, "/");
    for (int i = 0; i < n && used < len; i++)
        used += (size_t)ui_fmt(out + used, len - used, "%s%s", i ? "/" : "", parts[i]);
    if (out[0] == '\0')
        ui_fmt(out, len, ".");
}

int ui_snapshot_build(ui_snapshot *s, const char *data_dir, const char *unit, ui_machine *m,
                      size_t max_records, const char *live_dir)
{
    ui_proc *procs;
    int nprocs = 0;
    char a[1024], b[1024];

    memset(s, 0, sizeof *s);
    procs = calloc(MAX_CHILDREN, sizeof *procs);
    if (!procs)
        return -1;
    s->now_mono_ns = m->mono_ns(m);
    s->now_wall = m->wall_s(m);
    s->max_records = max_records;
    core_state(&s->core, m, unit, s->now_mono_ns);
    daemon_rows(s, m, procs, &nprocs);
    current_boot(s, data_dir, m);
    if (ui_read_log(data_dir, max_records, &s->scan) != 0) {
        free(procs);
        return -1;
    }
    sensor_rows(s, procs, nprocs);
    free(procs);

    s->last_verdict = -1;
    for (size_t i = 0; i < s->scan.n; i++) {
        const ui_rec *r = &s->scan.recs[i];
        if (log_type_is_decision(r->type))
            s->last_verdict = (long)i;
        if (r->type == LOG_T_GAP) {
            s->gaps++;
            s->lost += r->value;
        }
        if (r->type == LOG_T_RECOVERY)
            s->recoveries++;
        if (!s->has_newest_seq || r->seq > s->newest_seq) {
            s->has_newest_seq = true;
            s->newest_seq = r->seq;
        }
        count(&s->read, r);
        if (s->has_boot && r->boot_id == s->boot)
            count(&s->this_boot, r);
    }
    s->has_this_boot = s->has_boot;
    overall(s);
    disk(s, data_dir);

    ui_fmt(s->data_dir, sizeof s->data_dir, "%s", data_dir);
    normpath(data_dir, a, sizeof a);
    normpath(live_dir, b, sizeof b);
    s->live = strcmp(a, b) == 0;
    s->gen_wall = s->now_wall;
    ui_local_time(s->now_wall, s->gen_time, sizeof s->gen_time);
    return 0;
}

void ui_snapshot_free(ui_snapshot *s)
{
    ui_scan_free(&s->scan);
}
