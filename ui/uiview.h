#ifndef UIVIEW_H
#define UIVIEW_H

/*
 * Views of a snapshot: plain text (bouquetctl), JSON (bouquetctl --json and
 * /status.json) and the HTML status page. They only format; every rule that
 * decides a state lives in uimodel.c.
 */

#include <stdint.h>
#include <stdio.h>

#include "uimodel.h"

/* The LAN page's own numbers, for its heartbeat row and /status.json "ui". */
typedef struct {
    uint64_t requests;
    uint64_t rejected;
    uint64_t errors;
    double   uptime_s;
} ui_page_stats;

/* ---- text (uitext.c) ---- */

/* "12s", "3m04s", "5h07m", "2d03h"; "-" for a negative (unknown) value. */
void ui_duration(double s, char *out, size_t len);
/* "data: DIR (live)" or "data: DIR (NOT the live log: may be replayed or synthetic)". */
void ui_source_line(const ui_snapshot *s, char *out, size_t len);
/* "core     UP        bouquetd.service active (running) for 3m04s, pid 812, ..." */
void ui_core_line(const ui_core *core, char *out, size_t len);
/* Age of a record: exact, or "~" when it comes from the wall clock (another boot). */
void ui_age(const ui_event *e, char *out, size_t len);
/* "1.1 MB", or "-" for a negative (unknown) value. */
void ui_mb(long kb, char *out, size_t len);
/* The fds column: "n/a" when the process exists but we may not look. */
void ui_fds(const ui_proc_row *p, char *out, size_t len);

void ui_text_status(FILE *f, const ui_snapshot *s);
/* rows: indexes into s->scan.recs, oldest first. */
void ui_text_events(FILE *f, const ui_snapshot *s, const size_t *rows, size_t n);
void ui_text_health(FILE *f, const ui_snapshot *s);

/* ---- JSON (uijson.c) ---- */

/* Top-level keys, emitted in this (sorted) order when selected. */
enum {
    UI_J_BOOT         = 1u << 0,
    UI_J_CORE         = 1u << 1,
    UI_J_COUNTS       = 1u << 2,
    UI_J_DAEMONS      = 1u << 3,
    UI_J_DISK         = 1u << 4,
    UI_J_EVENTS       = 1u << 5, /* the rows given */
    UI_J_GENERATED    = 1u << 6,
    UI_J_LAST_VERDICT = 1u << 7,
    UI_J_LOG          = 1u << 8,
    UI_J_OVERALL      = 1u << 9,
    UI_J_SENSORS      = 1u << 10,
    UI_J_SOURCE       = 1u << 11,
    UI_J_UI           = 1u << 12, /* needs page */
};

/* One JSON document, sorted keys, one-space indent, ASCII only. */
void ui_json(FILE *f, const ui_snapshot *s, unsigned keys, const size_t *rows, size_t n,
             const ui_page_stats *page);

/* ---- HTML (uihtml.c) ---- */

/* The whole LAN page: no JavaScript, no external resources, every value escaped. */
void ui_html_page(FILE *f, const ui_snapshot *s, const ui_page_stats *page, int refresh_s);

#endif
