#ifndef CHILD_H
#define CHILD_H

#include <stdbool.h>
#include <stddef.h>
#include <sys/types.h>

/*
 * What bouquetd supervises, and how it starts one child. Linux only.
 * The ids are in start order; shutdown goes in reverse.
 */

typedef enum {
    CH_LOGD,
    CH_LOGICD,
    CH_SCALED,
    CH_PIRD,
    CH_ALARMD,
    CH_COUNT,
} child_id;

/* Exit code a child uses for a bad command line or configuration: restarting cannot help. */
#define CHILD_EXIT_CONFIG 3

#define CHILD_PATH_MAX 256
#define CHILD_ARGV_MAX 16

typedef struct {
    char bindir[CHILD_PATH_MAX];
    char rundir[CHILD_PATH_MAX];   /* sockets */
    char datadir[CHILD_PATH_MAX];  /* the log */
    char bin_override[CH_COUNT][CHILD_PATH_MAX]; /* "" = <bindir>/<name> */
} sup_paths;

/* Plain data: strs[0] is the binary, strs[1..argc) its arguments. Safe to copy; the argv
 * pointer array is built inside child_spawn(), never stored here. */
typedef struct {
    char strs[CHILD_ARGV_MAX][CHILD_PATH_MAX * 2];
    int  argc;
} child_cmd;

const char *child_name(child_id id);
bool child_from_name(const char *name, child_id *out);

/* The full command line for one child, ending in "--hb-fd <hb_fd>". 0, or -1 if a path is too long. */
int child_build_cmd(const sup_paths *p, child_id id, int hb_fd, child_cmd *out);

/* A heartbeat pipe: both ends CLOEXEC, read end non-blocking. */
int child_make_pipe(int fds[2]);

/*
 * fork + exec. The child gets exactly one inherited fd besides stdout/stderr
 * (hb_wr), stdin from /dev/null, an empty signal mask and default dispositions.
 * Returns 0 once exec has succeeded; -1 with errno set (ENOENT, EACCES, EAGAIN, ...)
 * if fork or exec failed, in which case no process is left behind.
 */
int child_spawn(const child_cmd *cmd, int hb_wr, pid_t *pid_out);

/* "exited with code 1" / "killed by signal 9 (Killed)". */
void child_describe_status(int wait_status, char *buf, size_t n);

/* True if the status is a normal exit with CHILD_EXIT_CONFIG. */
bool child_status_is_config_error(int wait_status);

#endif
