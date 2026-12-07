#ifndef UISYS_H
#define UISYS_H

/*
 * The machine around the log: systemd's view of bouquetd, /proc, clocks.
 *
 * Everything here only reads, except ui_systemctl_control (bouquetctl's
 * start/stop/restart), which asks systemd to start, stop or restart a unit,
 * and ui_run_tool (bouquetctl's tare/calibrate), which runs scaled or pird's
 * own calibration mode.
 * `systemctl show` asks systemd (over local D-Bus, AF_UNIX) for properties of
 * bouquetd.service, including the STATUS= text that bouquetd itself sends with
 * sd_notify(); /proc gives pid, uptime, RSS, fd count and CPU time per daemon.
 * Nothing here touches the core's sockets or files. No IP networking.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "uilog.h"

/* The children bouquetd supervises, in its start order (src/sup/child.c NAMES). */
#define UI_N_DAEMONS 5
extern const char *const UI_DAEMONS[UI_N_DAEMONS];

#define UI_SHOW_PROPERTIES \
    "LoadState,ActiveState,SubState,MainPID,NRestarts,StatusText,StateChangeTimestampMonotonic"
#define UI_SHOW_TIMEOUT_MS 2000
/* > bouquetd.service's TimeoutStopSec (20 s): a stop or restart may take that long */
#define UI_CONTROL_TIMEOUT_MS 60000
#define UI_SYSTEMCTL       "/usr/bin/systemctl"

/* What we read from `systemctl show`; a property it did not print is "". */
typedef struct {
    char load[64];
    char active[64];
    char sub[64];
    char main_pid[32];
    char n_restarts[32];
    char status_text[1024]; /* bouquetd's own sd_notify STATUS= */
    char since[32];         /* StateChangeTimestampMonotonic, microseconds */
} ui_show;

/* `systemctl show` output (Key=Value lines). Unknown keys and lines without '=' are skipped. */
void ui_parse_show(const char *text, ui_show *out);

/*
 * Runs `SYSTEMCTL show UNIT --no-pager --property=...` with LC_ALL=C, at most
 * UI_SHOW_TIMEOUT_MS. Returns 0, or -1 with err saying why (not found, timed
 * out, failed with its stderr).
 */
int ui_systemctl_show(const char *systemctl, const char *unit, ui_show *out, char *err, size_t errlen);

/* True for "start", "stop", "restart": the only actions ui_systemctl_control runs. */
bool ui_control_action_valid(const char *action);

/*
 * Runs `SYSTEMCTL ACTION --no-ask-password UNIT` with LC_ALL=C, at most
 * UI_CONTROL_TIMEOUT_MS. Any other action is refused without running anything.
 * Needs root (or polkit rights); never prompts. Returns 0, or -1 with err.
 */
int ui_systemctl_control(const char *systemctl, const char *action, const char *unit, char *err, size_t errlen);

/*
 * bouquetctl tare / calibrate: runs argv[0] (scaled or pird, by full path) in
 * the foreground with this terminal's stdin, stdout and stderr, since the tools
 * ask the operator to press Enter. No timeout: the operator is at the box.
 * While it runs, Ctrl-C reaches only the tool (it aborts without saving), so
 * the caller can still restart the core. Returns the tool's exit code (128 + N
 * if signal N killed it), or -1 with err if it could not be started.
 */
int ui_run_tool(char *const argv[], char *err, size_t errlen);

/*
 * bouquetd's STATUS= text ("logd up, logicd starting, pird OFFLINE"): sets
 * states[i] for each UI_DAEMONS[i] it names, to the state word, or "unknown"
 * for a word we do not know; daemons it does not name stay NULL. Returns false
 * if bouquetd has not sent a status yet (empty text).
 */
bool ui_parse_status_text(const char *text, const char *states[UI_N_DAEMONS]);

typedef struct {
    int    pid;
    int    ppid;
    char   comm[64];
    char   state;
    double start_s; /* since boot */
    double cpu_s;   /* utime + stime */
    long   rss_kb;  /* -1 if /proc did not say */
    long   fds;     /* -1 if we may not list /proc/<pid>/fd */
} ui_proc;

/* Seconds since boot (<root>/uptime). Returns 0 or -1. */
int ui_boot_seconds(const char *proc_root, double *out);
/* Numbers for one process; false if it is gone. */
bool ui_read_proc(const char *proc_root, int pid, long clk_tck, ui_proc *out);
/*
 * Live (non-zombie) processes named comm. Returns how many; the first goes in
 * *out (zeroed if none). Used to find a bouquetd that systemd is not running.
 */
int ui_find_by_comm(const char *proc_root, const char *comm, long clk_tck, ui_proc *out);
/* Processes whose parent is ppid, at most max. Returns how many. */
int ui_children(const char *proc_root, int ppid, long clk_tck, ui_proc *out, int max);

/* Everything outside the log that a snapshot reads. Tests supply fakes. */
typedef struct ui_machine ui_machine;
struct ui_machine {
    const char *proc_root;
    const char *boot_id_path;
    const char *systemctl;
    long        clk_tck;
    int       (*systemd_show)(ui_machine *m, const char *unit, ui_show *out, char *err, size_t errlen);
    int       (*systemd_control)(ui_machine *m, const char *action, const char *unit, char *err, size_t errlen);
    int       (*run_tool)(ui_machine *m, char *const argv[], char *err, size_t errlen);
    uint64_t  (*mono_ns)(ui_machine *m);
    double    (*wall_s)(ui_machine *m);
    void       *ctx;
};

/* The real Pi: /proc, systemctl, CLOCK_MONOTONIC and the wall clock. */
void ui_machine_real(ui_machine *m);

#endif
