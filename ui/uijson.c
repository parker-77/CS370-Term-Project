/*
 * JSON views of a snapshot: sorted keys, one-space indent, ASCII only (non-ASCII
 * as \uXXXX, invalid UTF-8 as U+FFFD). Write errors show in ferror(f).
 */
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "uiview.h"

#define MAX_DEPTH 16

typedef struct {
    FILE *f;
    int   depth;
    bool  empty[MAX_DEPTH]; /* nothing written in the container at this depth yet */
} jw;

static void indent(jw *w)
{
    for (int i = 0; i < w->depth; i++)
        fputc(' ', w->f);
}

static void escaped(FILE *f, const char *s)
{
    const unsigned char *p = (const unsigned char *)s;

    fputc('"', f);
    while (*p) {
        unsigned c = *p;
        unsigned long cp;
        int extra;

        if (c == '"' || c == '\\') {
            fprintf(f, "\\%c", c);
            p++;
            continue;
        }
        if (c < 0x80) {
            switch (c) {
            case '\n': fputs("\\n", f); break;
            case '\r': fputs("\\r", f); break;
            case '\t': fputs("\\t", f); break;
            case '\b': fputs("\\b", f); break;
            case '\f': fputs("\\f", f); break;
            default:
                if (c < 0x20)
                    fprintf(f, "\\u%04x", c);
                else
                    fputc((int)c, f);
            }
            p++;
            continue;
        }
        /* UTF-8 sequence -> code point, or U+FFFD for one bad byte */
        if (c >= 0xC2 && c <= 0xDF) {
            cp = c & 0x1F;
            extra = 1;
        } else if (c >= 0xE0 && c <= 0xEF) {
            cp = c & 0x0F;
            extra = 2;
        } else if (c >= 0xF0 && c <= 0xF4) {
            cp = c & 0x07;
            extra = 3;
        } else {
            fputs("\\ufffd", f);
            p++;
            continue;
        }
        {
            int i;
            for (i = 1; i <= extra; i++) {
                if ((p[i] & 0xC0) != 0x80)
                    break;
                cp = cp << 6 | (p[i] & 0x3F);
            }
            if (i <= extra || (extra == 2 && cp < 0x800) || (extra == 3 && (cp < 0x10000 || cp > 0x10FFFF)) ||
                (cp >= 0xD800 && cp <= 0xDFFF)) {
                fputs("\\ufffd", f);
                p++;
                continue;
            }
            if (cp >= 0x10000) {
                unsigned long v = cp - 0x10000;
                fprintf(f, "\\u%04lx\\u%04lx", 0xD800 + (v >> 10), 0xDC00 + (v & 0x3FF));
            } else {
                fprintf(f, "\\u%04lx", cp);
            }
            p += extra + 1;
        }
    }
    fputc('"', f);
}

/* Starts an item: separator, indent, and "key": when in an object. */
static void item(jw *w, const char *key)
{
    if (w->depth > 0) {
        fputs(w->empty[w->depth] ? "\n" : ",\n", w->f);
        w->empty[w->depth] = false;
        indent(w);
    }
    if (key) {
        escaped(w->f, key);
        fputs(": ", w->f);
    }
}

static void open_c(jw *w, const char *key, char brace)
{
    item(w, key);
    fputc(brace, w->f);
    w->depth++; /* our documents are at most 4 deep; MAX_DEPTH leaves room */
    w->empty[w->depth] = true;
}

static void close_c(jw *w, char brace)
{
    bool was_empty = w->empty[w->depth];

    w->depth--;
    if (!was_empty) {
        fputc('\n', w->f);
        indent(w);
    }
    fputc(brace, w->f);
}

static void j_str(jw *w, const char *key, const char *v)
{
    item(w, key);
    escaped(w->f, v);
}

/* A string, or null when v is NULL or (if empty_is_null) "". */
static void j_str_or_null(jw *w, const char *key, const char *v, bool empty_is_null)
{
    item(w, key);
    if (!v || (empty_is_null && v[0] == '\0'))
        fputs("null", w->f);
    else
        escaped(w->f, v);
}

static void j_int(jw *w, const char *key, long long v)
{
    item(w, key);
    fprintf(w->f, "%lld", v);
}

static void j_uint(jw *w, const char *key, unsigned long long v)
{
    item(w, key);
    fprintf(w->f, "%llu", v);
}

static void j_null(jw *w, const char *key)
{
    item(w, key);
    fputs("null", w->f);
}

static void j_bool(jw *w, const char *key, bool v)
{
    item(w, key);
    fputs(v ? "true" : "false", w->f);
}

/* Shortest text that reads back as the same double, like Python's repr. */
static void j_double(jw *w, const char *key, double v)
{
    char buf[40];

    item(w, key);
    for (int prec = 1; prec <= 17; prec++) {
        snprintf(buf, sizeof buf, "%.*g", prec, v);
        if (strtod(buf, NULL) == v)
            break;
    }
    if (!strpbrk(buf, ".eEn"))
        strcat(buf, ".0");
    fputs(buf, w->f);
}

static void j_double_or_null(jw *w, const char *key, double v)
{
    if (v < 0)
        j_null(w, key);
    else
        j_double(w, key, v);
}

static void j_proc(jw *w, const char *key, const ui_proc_row *p)
{
    open_c(w, key, '{');
    j_double_or_null(w, "cpu_s", p->cpu_s);
    if (p->fds < 0)
        j_null(w, "fds");
    else
        j_int(w, "fds", p->fds);
    j_str(w, "name", p->name);
    if (p->pid)
        j_int(w, "pid", p->pid);
    else
        j_null(w, "pid");
    if (p->rss_kb < 0)
        j_null(w, "rss_kb");
    else
        j_int(w, "rss_kb", p->rss_kb);
    j_str(w, "state", p->state);
    j_double_or_null(w, "uptime_s", p->uptime_s);
    close_c(w, '}');
}

static void j_event(jw *w, const char *key, const ui_snapshot *s, size_t i)
{
    ui_event e;
    char seg[32];

    ui_event_of(s, i, &e);
    snprintf(seg, sizeof seg, "seg-%08u.log", (unsigned)e.r->segment);
    open_c(w, key, '{');
    j_bool(w, "age_exact", e.age_exact);
    j_double(w, "age_s", e.age_s);
    j_bool(w, "alert", e.alert);
    j_uint(w, "boot", e.r->boot_id);
    j_str(w, "detail", e.detail);
    j_uint(w, "index", e.r->index);
    j_uint(w, "mono_ns", e.r->mono_ns);
    j_uint(w, "seq", e.r->seq);
    j_str(w, "segment", seg);
    j_str(w, "time", e.time);
    j_str(w, "type", e.type);
    j_int(w, "value", e.r->value);
    j_uint(w, "wall_s", e.r->wall_s);
    close_c(w, '}');
}

static void j_counts(jw *w, const char *key, const ui_counts *c)
{
    open_c(w, key, '{');
    j_uint(w, "DEPOSIT", c->deposit);
    j_uint(w, "DONATION", c->donation);
    j_uint(w, "GAP", c->gap);
    j_uint(w, "PAID", c->paid);
    j_uint(w, "RECOVERY", c->recovery);
    j_uint(w, "SENSOR_FAULT", c->sensor_fault);
    j_uint(w, "SENSOR_OK", c->sensor_ok);
    j_uint(w, "UNKNOWN", c->unknown);
    j_uint(w, "UNPAID", c->unpaid);
    j_uint(w, "weight_added", c->weight_added);
    j_uint(w, "weight_removed", c->weight_removed);
    close_c(w, '}');
}

void ui_json(FILE *f, const ui_snapshot *s, unsigned keys, const size_t *rows, size_t n,
             const ui_page_stats *page)
{
    jw w = { .f = f, .depth = 0 };

    open_c(&w, NULL, '{');
    if (keys & UI_J_BOOT) {
        open_c(&w, "boot", '{');
        if (s->has_boot)
            j_uint(&w, "counter", s->boot);
        else
            j_null(&w, "counter");
        j_str_or_null(&w, "note", s->has_boot ? NULL : s->boot_note, true);
        close_c(&w, '}');
    }
    if (keys & UI_J_CORE) {
        const ui_core *c = &s->core;
        open_c(&w, "core", '{');
        j_str_or_null(&w, "active_state", c->has_show ? c->active_state : NULL, false);
        j_str_or_null(&w, "error", c->error, true);
        j_double_or_null(&w, "for_s", c->for_s);
        if (c->main_pid < 0)
            j_null(&w, "main_pid");
        else
            j_int(&w, "main_pid", c->main_pid);
        if (c->n_restarts < 0)
            j_null(&w, "n_restarts");
        else
            j_int(&w, "n_restarts", c->n_restarts);
        j_proc(&w, "proc", &c->proc);
        j_str(&w, "state", c->state);
        j_str_or_null(&w, "status_text", c->has_show ? c->status_text : NULL, false);
        j_str_or_null(&w, "sub_state", c->has_show ? c->sub_state : NULL, false);
        j_str(&w, "unit", c->unit);
        j_str_or_null(&w, "why", c->why, true);
        close_c(&w, '}');
    }
    if (keys & UI_J_COUNTS) {
        open_c(&w, "counts", '{');
        j_counts(&w, "read", &s->read);
        if (s->has_this_boot)
            j_counts(&w, "this_boot", &s->this_boot);
        else
            j_null(&w, "this_boot");
        close_c(&w, '}');
    }
    if (keys & UI_J_DAEMONS) {
        open_c(&w, "daemons", '[');
        for (int i = 0; i < UI_N_DAEMONS; i++)
            j_proc(&w, NULL, &s->daemons[i]);
        close_c(&w, ']');
    }
    if (keys & UI_J_DISK) {
        open_c(&w, "disk", '{');
        if (s->disk_error[0]) {
            j_str(&w, "error", s->disk_error);
            j_str(&w, "path", s->data_dir);
        } else {
            j_null(&w, "error");
            j_uint(&w, "free", s->disk_free);
            j_str(&w, "path", s->data_dir);
            j_uint(&w, "total", s->disk_total);
            j_uint(&w, "used", s->disk_used);
            j_double(&w, "used_pct", s->disk_used_pct);
        }
        close_c(&w, '}');
    }
    if (keys & UI_J_EVENTS) {
        open_c(&w, "events", '[');
        for (size_t i = 0; i < n; i++)
            j_event(&w, NULL, s, rows[i]);
        close_c(&w, ']');
    }
    if (keys & UI_J_GENERATED) {
        open_c(&w, "generated", '{');
        j_str(&w, "time", s->gen_time);
        j_double(&w, "wall_s", s->gen_wall);
        close_c(&w, '}');
    }
    if (keys & UI_J_LAST_VERDICT) {
        if (s->last_verdict >= 0)
            j_event(&w, "last_verdict", s, (size_t)s->last_verdict);
        else
            j_null(&w, "last_verdict");
    }
    if (keys & UI_J_LOG) {
        open_c(&w, "log", '{');
        j_uint(&w, "bytes", s->scan.bytes);
        j_uint(&w, "damaged", s->scan.damaged);
        j_str(&w, "dir", s->data_dir);
        j_str_or_null(&w, "error", s->scan.error, true);
        j_uint(&w, "gaps", s->gaps);
        j_bool(&w, "limited", s->scan.limited);
        j_int(&w, "lost", s->lost);
        j_uint(&w, "max_records", s->max_records);
        if (s->has_newest_seq)
            j_uint(&w, "newest_seq", s->newest_seq);
        else
            j_null(&w, "newest_seq");
        j_uint(&w, "records", s->scan.n);
        j_uint(&w, "recoveries", s->recoveries);
        j_uint(&w, "segments", s->scan.segments);
        j_uint(&w, "tail_bytes", s->scan.tail_bytes);
        close_c(&w, '}');
    }
    if (keys & UI_J_OVERALL) {
        open_c(&w, "overall", '{');
        open_c(&w, "reasons", '[');
        for (int i = 0; i < s->n_reasons; i++)
            j_str(&w, NULL, s->reasons[i]);
        close_c(&w, ']');
        j_str(&w, "state", s->overall);
        close_c(&w, '}');
    }
    if (keys & UI_J_SENSORS) {
        open_c(&w, "sensors", '[');
        for (int i = 0; i < UI_N_SENSORS; i++) {
            const ui_sensor_row *r = &s->sensors[i];
            open_c(&w, NULL, '{');
            j_str(&w, "daemon", r->daemon);
            j_str(&w, "detail", r->detail);
            j_str(&w, "name", r->name);
            if (r->record) {
                char t[32];
                ui_local_time((double)r->record->wall_s, t, sizeof t);
                open_c(&w, "record", '{');
                j_uint(&w, "seq", r->record->seq);
                j_str(&w, "time", t);
                j_str(&w, "type", ui_type_name(r->record->type));
                j_int(&w, "value", r->record->value);
                close_c(&w, '}');
            } else {
                j_null(&w, "record");
            }
            j_str(&w, "state", r->state);
            j_str(&w, "what", r->what);
            close_c(&w, '}');
        }
        close_c(&w, ']');
    }
    if (keys & UI_J_SOURCE) {
        open_c(&w, "source", '{');
        j_str(&w, "data_dir", s->data_dir);
        j_bool(&w, "live", s->live);
        close_c(&w, '}');
    }
    if ((keys & UI_J_UI) && page) {
        open_c(&w, "ui", '{');
        j_uint(&w, "errors", page->errors);
        j_uint(&w, "rejected", page->rejected);
        j_uint(&w, "requests", page->requests);
        j_double(&w, "uptime_s", page->uptime_s);
        close_c(&w, '}');
    }
    close_c(&w, '}');
    fputc('\n', f);
}
