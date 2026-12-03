/* Plain-text views of a snapshot (bouquetctl output). Write errors show in ferror(f). */
#include <stdio.h>
#include <string.h>

#include "uiview.h"

void ui_duration(double s, char *out, size_t len)
{
    long long n;

    if (s < 0) {
        snprintf(out, len, "-");
        return;
    }
    n = (long long)s;
    if (n < 60)
        snprintf(out, len, "%llds", n);
    else if (n < 3600)
        snprintf(out, len, "%lldm%02llds", n / 60, n % 60);
    else if (n < 86400)
        snprintf(out, len, "%lldh%02lldm", n / 3600, n % 3600 / 60);
    else
        snprintf(out, len, "%lldd%02lldh", n / 86400, n % 86400 / 3600);
}

void ui_age(const ui_event *e, char *out, size_t len)
{
    char d[32];

    ui_duration(e->age_s, d, sizeof d);
    snprintf(out, len, "%s%s", e->age_exact ? "" : "~", d);
}

void ui_mb(long kb, char *out, size_t len)
{
    if (kb < 0)
        snprintf(out, len, "-");
    else
        snprintf(out, len, "%.1f MB", (double)kb / 1024.0);
}

void ui_fds(const ui_proc_row *p, char *out, size_t len)
{
    if (p->pid && p->fds < 0)
        snprintf(out, len, "n/a");
    else if (p->fds < 0)
        snprintf(out, len, "-");
    else
        snprintf(out, len, "%ld", p->fds);
}

static void cpu(const ui_proc_row *p, char *out, size_t len)
{
    if (p->cpu_s < 0)
        snprintf(out, len, "-");
    else
        snprintf(out, len, "%.2f s", p->cpu_s);
}

static void pid_text(const ui_proc_row *p, char *out, size_t len)
{
    if (p->pid)
        snprintf(out, len, "%d", p->pid);
    else
        snprintf(out, len, "-");
}

void ui_source_line(const ui_snapshot *s, char *out, size_t len)
{
    snprintf(out, len, "data: %s (%s)", s->data_dir,
             s->live ? "live" : "NOT the live log: may be replayed or synthetic");
}

void ui_core_line(const ui_core *core, char *out, size_t len)
{
    char text[UI_TEXT], d[32];
    size_t n;

    if (strcmp(core->state, "UNKNOWN") == 0) {
        snprintf(out, len, "core     UNKNOWN   %s", core->why);
        return;
    }
    if (core->manual)
        n = (size_t)snprintf(text, sizeof text, "bouquetd outside systemd, states from /proc");
    else
        n = (size_t)snprintf(text, sizeof text, "%s %s (%s)", core->unit, core->active_state, core->sub_state);
    if (core->for_s >= 0 && n < sizeof text) {
        ui_duration(core->for_s, d, sizeof d);
        n += (size_t)snprintf(text + n, sizeof text - n, " for %s", d);
    }
    if (core->main_pid > 0 && n < sizeof text)
        n += (size_t)snprintf(text + n, sizeof text - n, ", pid %ld", core->main_pid);
    if (!core->manual && core->n_restarts >= 0 && n < sizeof text)
        snprintf(text + n, sizeof text - n, ", systemd restarts %ld", core->n_restarts);
    snprintf(out, len, "core     %-9s %s", core->state, text);
}

static void header(FILE *f, const char *title, const ui_snapshot *s)
{
    char src[UI_TEXT + 64];

    ui_source_line(s, src, sizeof src);
    fprintf(f, "%s   %s   %s\n", title, s->gen_time, src);
}

static void newest_seq(const ui_snapshot *s, char *out, size_t len)
{
    if (s->has_newest_seq)
        snprintf(out, len, "%u", (unsigned)s->newest_seq);
    else
        snprintf(out, len, "None");
}

void ui_text_status(FILE *f, const ui_snapshot *s)
{
    char title[64], line[UI_TEXT + 64], seq[16], age[48];

    snprintf(title, sizeof title, "Bouquet box: %s", s->overall);
    header(f, title, s);
    for (int i = 0; i < s->n_reasons; i++)
        fprintf(f, "  - %s\n", s->reasons[i]);
    ui_core_line(&s->core, line, sizeof line);
    fprintf(f, "%s\n", line);
    fprintf(f, "daemons  ");
    for (int i = 0; i < UI_N_DAEMONS; i++)
        fprintf(f, "%s%s %s", i ? " | " : "", s->daemons[i].name, s->daemons[i].state);
    fprintf(f, "\n");
    for (int i = 0; i < UI_N_SENSORS; i++)
        fprintf(f, "%s %-6s %-8s %s\n", i == 0 ? "sensors " : "        ", s->sensors[i].name,
                s->sensors[i].state, s->sensors[i].detail);
    if (s->scan.error[0]) {
        fprintf(f, "log      cannot read: %s\n", s->scan.error);
    } else {
        newest_seq(s, seq, sizeof seq);
        fprintf(f, "log      %zu records read%s, newest seq %s, %llu damaged, %llu gaps\n", s->scan.n,
                s->scan.limited ? " (limit reached)" : "", seq, (unsigned long long)s->scan.damaged,
                (unsigned long long)s->gaps);
    }
    if (s->last_verdict >= 0) {
        ui_event v;
        ui_event_of(s, (size_t)s->last_verdict, &v);
        ui_age(&v, age, sizeof age);
        fprintf(f, "verdict  %s (%s ago, log seq %u)\n", v.detail, age, (unsigned)v.r->seq);
    }
}

void ui_text_events(FILE *f, const ui_snapshot *s, const size_t *rows, size_t n)
{
    char age[48];

    if (n == 0) {
        fprintf(f, "no matching records in the newest %zu records read\n", s->max_records);
        return;
    }
    fprintf(f, "%-19s %-8s %-5s %-6s %-13s %s\n", "TIME", "AGE", "BOOT", "SEQ", "TYPE", "DETAIL");
    for (size_t i = 0; i < n; i++) {
        ui_event e;
        ui_event_of(s, rows[i], &e);
        ui_age(&e, age, sizeof age);
        fprintf(f, "%-19s %-8s %-5u %-6u %-13s %s%s\n", e.time, age, (unsigned)e.r->boot_id,
                (unsigned)e.r->seq, e.type, e.detail, e.alert ? "  !" : "");
    }
}

static void count_line(FILE *f, const char *label, bool have, const ui_counts *c)
{
    if (!have) {
        fprintf(f, "counts    %s: unknown (boot unknown)\n", label);
        return;
    }
    fprintf(f,
            "counts    %s: deposits %llu, weight removed %llu, weight added %llu, PAID %llu, UNPAID %llu, "
            "UNKNOWN %llu, DONATION %llu, sensor faults %llu, gaps %llu\n",
            label, (unsigned long long)c->deposit, (unsigned long long)c->weight_removed,
            (unsigned long long)c->weight_added, (unsigned long long)c->paid, (unsigned long long)c->unpaid,
            (unsigned long long)c->unknown, (unsigned long long)c->donation,
            (unsigned long long)c->sensor_fault, (unsigned long long)c->gap);
}

void ui_text_health(FILE *f, const ui_snapshot *s)
{
    char pid[16], up[32], rss[32], fds[16], cpus[32], seq[16];

    header(f, "Bouquet box health", s);
    fprintf(f, "%-9s %-11s %-6s %-8s %-9s %-4s %s\n", "process", "state", "pid", "up", "rss", "fds", "cpu");
    for (int i = -1; i < UI_N_DAEMONS; i++) {
        const ui_proc_row *d = i < 0 ? &s->core.proc : &s->daemons[i];
        pid_text(d, pid, sizeof pid);
        ui_duration(d->uptime_s, up, sizeof up);
        ui_mb(d->rss_kb, rss, sizeof rss);
        ui_fds(d, fds, sizeof fds);
        cpu(d, cpus, sizeof cpus);
        fprintf(f, "%-9s %-11s %-6s %-8s %-9s %-4s %s\n", d->name, d->state, pid, up, rss, fds, cpus);
    }
    if (s->core.n_restarts < 0)
        fprintf(f, "systemd   %s restarts: ?\n", s->core.unit);
    else
        fprintf(f, "systemd   %s restarts: %ld\n", s->core.unit, s->core.n_restarts);
    if (s->scan.error[0]) {
        fprintf(f, "log       cannot read: %s\n", s->scan.error);
    } else {
        char lim[48];
        if (s->scan.limited)
            snprintf(lim, sizeof lim, " (limit %zu reached)", s->max_records);
        else
            snprintf(lim, sizeof lim, " (all)");
        newest_seq(s, seq, sizeof seq);
        fprintf(f, "log       %u segments, %.1f KB; read %zu records%s; newest seq %s\n", s->scan.segments,
                (double)s->scan.bytes / 1024.0, s->scan.n, lim, seq);
        fprintf(f, "          damaged %llu, gaps %llu (%lld events lost), recoveries %llu, ignored tail bytes %llu\n",
                (unsigned long long)s->scan.damaged, (unsigned long long)s->gaps, (long long)s->lost,
                (unsigned long long)s->recoveries, (unsigned long long)s->scan.tail_bytes);
    }
    if (s->has_boot)
        fprintf(f, "boot      counter %u (logd has run this boot)\n", (unsigned)s->boot);
    else
        fprintf(f, "boot      unknown: %s\n", s->boot_note);
    if (s->disk_error[0])
        fprintf(f, "disk      cannot read: %s\n", s->disk_error);
    else
        fprintf(f, "disk      %s: %.1f%% used, %.1f MB free of %.1f MB\n", s->data_dir, s->disk_used_pct,
                (double)s->disk_free / 1e6, (double)s->disk_total / 1e6);
    count_line(f, "this boot", s->has_this_boot, &s->this_boot);
    count_line(f, "all read", true, &s->read);
}
