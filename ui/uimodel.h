#ifndef UIMODEL_H
#define UIMODEL_H

/*
 * One snapshot of the box: what the interface reports, and exactly why.
 *
 * ui_snapshot_build() combines systemd's view of bouquetd, /proc, boot.state
 * and the event log; bouquetctl and the LAN page both render it. The rules, in
 * the order they are applied:
 *
 * Core (systemd's view of bouquetd.service)
 *     UP        ActiveState is active (or reloading)
 *     STARTING  activating/start*: bouquetd runs but has not sent READY=1
 *     DOWN      anything else: failed, inactive, stopping, waiting to
 *               auto-restart, not installed
 *     UNKNOWN   systemctl could not be asked
 *   bouquetd's STATUS= text is used only while the core is UP or STARTING;
 *   systemd keeps the last text after bouquetd dies, so when the core is DOWN
 *   every daemon is reported "down", never the stale text.
 *
 * Sensors (pir = pird, logicd source 0; scale = scaled, source 1); first match wins
 *     UNKNOWN   the core is down, or logicd is not up (nobody judges the sensors)
 *     FAULT     the newest fresh record says logicd faulted the sensor
 *     DOWN      the sensor's daemon is not up (starting, restarting, OFFLINE, off)
 *     OK        the newest fresh record is SENSOR_OK and no GAP follows it
 *     UNKNOWN   otherwise: no fresh record, events lost, or a disconnect the
 *               log cannot attribute
 *   "Fresh" means stamped with the current boot counter and not older than
 *   logicd's process start: logicd silently holds both sensors in doubt when
 *   it starts, so older records no longer say what it believes.
 *
 *   logicd logs a sensor record only on a transition (update_fault() in
 *   logicd.c). Its SENSOR_FAULT for a dropped connection (value 1) does not
 *   name the sensor, so it is replayed with that rule: it belongs to whichever
 *   sensor was OK; if both were, the next record settles it (an OK is logged
 *   only for a sensor that was faulted; a named fault only for one that was OK).
 *
 * Nothing here re-applies logicd's thresholds or windows: weight changes are
 * shown raw and verdicts are logicd's own. That logic stays in the core.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "uilog.h"
#include "uisys.h"

#define UI_LIVE_DATA_DIR "/var/lib/bouquet"
#define UI_EVENTS_SHOWN  20
#define UI_TEXT          512
#define UI_MAX_REASONS   12
#define UI_N_SENSORS     2

typedef struct {
    const char *name;
    const char *state;
    int         pid;      /* 0: no process */
    double      uptime_s; /* < 0: unknown */
    long        rss_kb;   /* < 0: unknown */
    long        fds;      /* < 0: unknown (or not allowed to look) */
    double      cpu_s;    /* < 0: unknown */
} ui_proc_row;

typedef struct {
    char        unit[128];
    const char *state;             /* UP STARTING DOWN UNKNOWN */
    char        error[UI_ERR_MAX]; /* "" unless systemctl could not be asked */
    bool        manual;            /* bouquetd runs outside systemd (make run): found in /proc */
    bool        has_show;          /* active_state, sub_state, status_text came from systemctl */
    char        active_state[64];
    char        sub_state[64];
    char        status_text[1024];
    long        main_pid;          /* < 0: not given */
    long        n_restarts;        /* < 0: not given */
    double      for_s;             /* < 0: not given */
    char        why[UI_TEXT];      /* "" when there is nothing to explain */
    ui_proc_row proc;              /* bouquetd itself */
} ui_core;

typedef struct {
    const char   *name;
    const char   *daemon;
    const char   *what;
    const char   *state; /* OK FAULT DOWN UNKNOWN */
    char          detail[UI_TEXT];
    const ui_rec *record; /* the record behind the state, or NULL */
} ui_sensor_row;

typedef struct {
    uint64_t deposit, donation, gap, paid, recovery, sensor_fault, sensor_ok, unknown, unpaid;
    uint64_t weight_added, weight_removed;
} ui_counts;

/* One record as the interface shows it. */
typedef struct {
    const ui_rec *r;
    const char   *type;
    double        age_s;
    bool          age_exact; /* CLOCK_MONOTONIC of this boot; else the wall clock */
    bool          alert;
    char          detail[UI_TEXT];
    char          time[32];
} ui_event;

typedef struct {
    double      gen_wall;
    char        gen_time[32];
    char        data_dir[512];
    bool        live;

    const char *overall; /* OK DEGRADED CORE DOWN UNKNOWN */
    char        reasons[UI_MAX_REASONS][UI_TEXT];
    int         n_reasons;

    ui_core       core;
    ui_proc_row   daemons[UI_N_DAEMONS];
    ui_sensor_row sensors[UI_N_SENSORS];

    bool     has_boot;
    uint32_t boot;
    char     boot_note[UI_TEXT];

    ui_scan  scan;
    size_t   max_records;
    uint64_t now_mono_ns;
    double   now_wall;
    bool     has_newest_seq;
    uint32_t newest_seq;
    uint64_t gaps;
    int64_t  lost;
    uint64_t recoveries;
    long     last_verdict; /* index into scan.recs, or -1 */

    bool      has_this_boot;
    ui_counts this_boot;
    ui_counts read;

    char     disk_error[UI_ERR_MAX]; /* "" if statvfs worked */
    uint64_t disk_total, disk_used, disk_free;
    double   disk_used_pct;
} ui_snapshot;

/* Returns 0, or -1 if memory ran out (nothing to free then). Free with ui_snapshot_free(). */
int ui_snapshot_build(ui_snapshot *s, const char *data_dir, const char *unit, ui_machine *m,
                      size_t max_records, const char *live_dir);
void ui_snapshot_free(ui_snapshot *s);

/* Record i of s->scan as the interface shows it. */
void ui_event_of(const ui_snapshot *s, size_t i, ui_event *e);
/* Index of the first of the newest UI_EVENTS_SHOWN records. */
size_t ui_events_shown_from(const ui_snapshot *s);

/*
 * snprintf for display text, where cutting a long value short is the intended
 * behaviour (a fixed-size buffer). Returns what vsnprintf returns.
 */
#if defined(__GNUC__)
__attribute__((format(printf, 3, 4)))
#endif
int ui_fmt(char *out, size_t len, const char *fmt, ...);

/* True for the alert types: UNPAID, UNKNOWN, SENSOR_FAULT, GAP, RECOVERY. */
bool ui_is_alert(uint8_t type);
/* One line saying what a record means. */
void ui_describe(const ui_rec *r, char *out, size_t len);
void ui_local_time(double wall_s, char *out, size_t len);

#endif
