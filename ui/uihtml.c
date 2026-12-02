/*
 * The LAN status page: one self-contained HTML document, no JavaScript, no
 * external resources (it must work on a LAN with no internet). Every value
 * from a snapshot is escaped. Write errors show in ferror(f).
 */
#include <stdio.h>
#include <string.h>

#include "uiview.h"

static const char CSS[] =
    "\n"
    "body{font:15px/1.4 system-ui,sans-serif;margin:0;background:#f6f6f4;color:#1d1d1b}\n"
    "header{color:#fff;padding:12px 16px}header h1{margin:0;font-size:22px}\n"
    "main{padding:8px 16px 24px;max-width:1100px}h2{font-size:16px;margin:18px 0 6px}\n"
    "table{border-collapse:collapse;background:#fff;width:100%}td,th{border:1px solid #ddd;padding:4px 8px;"
    "text-align:left;vertical-align:top}\n"
    "th{background:#eee}.ok{color:#1b7a35;font-weight:600}.bad{color:#b3261e;font-weight:700}"
    ".warn{color:#a36200;font-weight:600}\n"
    ".alert td{background:#fff1ef}.note{color:#555;font-size:13px}.banner{background:#b3261e;color:#fff;"
    "padding:6px 16px;font-weight:700}\n"
    "code{font-size:13px}\n";

static const char *color(const char *state)
{
    if (strcmp(state, "OK") == 0)
        return "#1b7a35";
    if (strcmp(state, "DEGRADED") == 0)
        return "#a36200";
    if (strcmp(state, "CORE DOWN") == 0)
        return "#b3261e";
    return "#555";
}

static const char *cell_class(const char *word)
{
    static const struct {
        const char *word, *cls;
    } CELL[] = {
        { "OK", "ok" },       { "up", "ok" },          { "FAULT", "bad" },      { "DOWN", "bad" },
        { "down", "bad" },    { "OFFLINE", "bad" },    { "restarting", "warn" }, { "starting", "warn" },
        { "UNKNOWN", "warn" }, { "unknown", "warn" },
    };
    for (size_t i = 0; i < sizeof CELL / sizeof CELL[0]; i++)
        if (strcmp(CELL[i].word, word) == 0)
            return CELL[i].cls;
    return "";
}

/* Like Python's html.escape(s, quote=True). */
static void esc(FILE *f, const char *s)
{
    for (; *s; s++) {
        switch (*s) {
        case '&': fputs("&amp;", f); break;
        case '<': fputs("&lt;", f); break;
        case '>': fputs("&gt;", f); break;
        case '"': fputs("&quot;", f); break;
        case '\'': fputs("&#x27;", f); break;
        default: fputc(*s, f);
        }
    }
}

static void state_cell(FILE *f, const char *word)
{
    fprintf(f, "<td><span class=\"%s\">", cell_class(word));
    esc(f, word);
    fputs("</span></td>", f);
}

static void td(FILE *f, const char *text)
{
    fputs("<td>", f);
    esc(f, text);
    fputs("</td>", f);
}

static void table_head(FILE *f, const char *const *head, int n)
{
    fputs("<table><tr>", f);
    for (int i = 0; i < n; i++) {
        fputs("<th>", f);
        esc(f, head[i]);
        fputs("</th>", f);
    }
    fputs("</tr>", f);
}

static void proc_tr(FILE *f, const ui_proc_row *d)
{
    char pid[16] = "-", up[32], rss[32], fds[16], cpu[32] = "-";

    if (d->pid)
        snprintf(pid, sizeof pid, "%d", d->pid);
    ui_duration(d->uptime_s, up, sizeof up);
    ui_mb(d->rss_kb, rss, sizeof rss);
    ui_fds(d, fds, sizeof fds);
    if (d->cpu_s >= 0)
        snprintf(cpu, sizeof cpu, "%.2f s", d->cpu_s);
    fputs("<tr>", f);
    td(f, d->name);
    state_cell(f, d->state);
    td(f, pid);
    td(f, up);
    td(f, rss);
    td(f, fds);
    td(f, cpu);
    fputs("</tr>", f);
}

static void num_tr(FILE *f, const char *k, const char *v)
{
    fputs("<tr>", f);
    td(f, k);
    td(f, v);
    fputs("</tr>", f);
}

void ui_html_page(FILE *f, const ui_snapshot *s, const ui_page_stats *page, int refresh_s)
{
    static const char *const PROC_HEAD[] = { "process", "state", "pid", "uptime", "RSS", "fds", "CPU" };
    static const char *const SENSOR_HEAD[] = { "sensor", "state", "why" };
    static const char *const EVENT_HEAD[] = { "time", "age", "boot", "seq", "type", "detail" };
    static const char *const NUM_HEAD[] = { "", "" };
    char src[UI_TEXT + 64], line[UI_TEXT + 64], v[UI_TEXT + 128], d[32];
    size_t from = ui_events_shown_from(s);

    ui_source_line(s, src, sizeof src);
    fprintf(f, "<!doctype html><html lang=en><head><meta charset=utf-8>"
               "<meta name=viewport content=\"width=device-width,initial-scale=1\">"
               "<meta http-equiv=\"refresh\" content=\"%d\"><title>Bouquet box: ", refresh_s);
    esc(f, s->overall);
    fprintf(f, "</title><style>%s</style></head><body><header style=\"background:%s\"><h1>Bouquet box: ", CSS,
            color(s->overall));
    esc(f, s->overall);
    fputs("</h1>", f);
    for (int i = 0; i < s->n_reasons; i++) {
        fputs("<div>", f);
        esc(f, s->reasons[i]);
        fputs("</div>", f);
    }
    fputs("</header>", f);
    if (!s->live) {
        fputs("<div class=banner>", f);
        esc(f, src);
        fputs("</div>", f);
    }
    fputs("<main><p class=note>Read-only view, ", f);
    esc(f, s->gen_time);
    fprintf(f, ". Refreshes every %d s. ", refresh_s);
    esc(f, src);
    fputs("</p>", f);

    ui_core_line(&s->core, line, sizeof line);
    fputs("<h2>Core</h2><p>", f);
    esc(f, strlen(line) > 9 ? line + 9 : ""); /* without the "core     " label */
    fputs("</p>", f);

    fputs("<h2>Daemons</h2>", f);
    table_head(f, PROC_HEAD, 7);
    proc_tr(f, &s->core.proc);
    for (int i = 0; i < UI_N_DAEMONS; i++)
        proc_tr(f, &s->daemons[i]);
    fputs("</table>", f);

    fputs("<h2>Sensors</h2>", f);
    table_head(f, SENSOR_HEAD, 3);
    for (int i = 0; i < UI_N_SENSORS; i++) {
        fputs("<tr><td>", f);
        esc(f, s->sensors[i].name);
        fputs("<br><span class=note>", f);
        esc(f, s->sensors[i].what);
        fputs("</span></td>", f);
        state_cell(f, s->sensors[i].state);
        td(f, s->sensors[i].detail);
        fputs("</tr>", f);
    }
    fputs("</table>", f);

    fputs("<h2>Recent events</h2>", f);
    if (s->scan.n > from) {
        table_head(f, EVENT_HEAD, 6);
        for (size_t i = s->scan.n; i-- > from;) { /* newest first */
            ui_event e;
            char age[48], boot[16], seq[16];
            ui_event_of(s, i, &e);
            ui_age(&e, age, sizeof age);
            snprintf(boot, sizeof boot, "%u", (unsigned)e.r->boot_id);
            snprintf(seq, sizeof seq, "%u", (unsigned)e.r->seq);
            fputs(e.alert ? "<tr class=\"alert\">" : "<tr>", f);
            td(f, e.time);
            td(f, age);
            td(f, boot);
            td(f, seq);
            td(f, e.type);
            td(f, e.detail);
            fputs("</tr>", f);
        }
        fputs("</table><p class=note>Newest first. Highlighted rows are alerts. Age with ~ comes from the "
              "wall clock (another boot); without, from CLOCK_MONOTONIC.</p>", f);
    } else {
        fputs("<p>No records in the event log.</p>", f);
    }

    fputs("<h2>Heartbeat numbers</h2>", f);
    table_head(f, NUM_HEAD, 2);
    if (s->scan.error[0]) {
        snprintf(v, sizeof v, "cannot read: %s", s->scan.error);
    } else {
        char seq[16] = "None";
        if (s->has_newest_seq)
            snprintf(seq, sizeof seq, "%u", (unsigned)s->newest_seq);
        snprintf(v, sizeof v,
                 "%u segments, %.1f KB; read %zu records%s; newest seq %s; damaged %llu; gaps %llu "
                 "(%lld events lost); recoveries %llu",
                 s->scan.segments, (double)s->scan.bytes / 1024.0, s->scan.n,
                 s->scan.limited ? " (limit reached)" : "", seq, (unsigned long long)s->scan.damaged,
                 (unsigned long long)s->gaps, (long long)s->lost, (unsigned long long)s->recoveries);
    }
    num_tr(f, "log", v);
    if (s->has_boot)
        snprintf(v, sizeof v, "counter %u", (unsigned)s->boot);
    else
        snprintf(v, sizeof v, "unknown: %s", s->boot_note);
    num_tr(f, "boot", v);
    if (s->disk_error[0])
        snprintf(v, sizeof v, "cannot read: %s", s->disk_error);
    else
        snprintf(v, sizeof v, "%.1f%% used, %.1f MB free", s->disk_used_pct, (double)s->disk_free / 1e6);
    num_tr(f, "disk", v);
    if (!s->has_this_boot) {
        snprintf(v, sizeof v, "unknown");
    } else {
        const ui_counts *c = &s->this_boot;
        snprintf(v, sizeof v,
                 "deposits %llu, weight removed %llu, added %llu, PAID %llu, UNPAID %llu, UNKNOWN %llu, "
                 "DONATION %llu, faults %llu",
                 (unsigned long long)c->deposit, (unsigned long long)c->weight_removed,
                 (unsigned long long)c->weight_added, (unsigned long long)c->paid,
                 (unsigned long long)c->unpaid, (unsigned long long)c->unknown,
                 (unsigned long long)c->donation, (unsigned long long)c->sensor_fault);
    }
    num_tr(f, "this boot", v);
    ui_duration(page ? page->uptime_s : -1.0, d, sizeof d);
    snprintf(v, sizeof v, "up %s; requests %llu, rejected (not LAN) %llu, errors %llu", d,
             (unsigned long long)(page ? page->requests : 0), (unsigned long long)(page ? page->rejected : 0),
             (unsigned long long)(page ? page->errors : 0));
    num_tr(f, "this page", v);
    fputs("</table><p class=note>Same data as <code>bouquetctl status|events|health</code> and "
          "<a href=\"/status.json\">/status.json</a>.</p></main></body></html>",
          f);
}
