#ifndef UILOG_H
#define UILOG_H

/*
 * Read-only reader for logd's segment store (src/log/logstore.c) and its
 * boot.state (src/log/logboot.c), for the interface (bouquetctl, bouquet_web).
 *
 * The log is a directory of seg-%08u.log files, each a run of 32-byte
 * log_record (src/log/logrec.h). A record counts only if log_rec_valid() and
 * log_type_is_stored() both hold: the same test logstore.c's recovery scan
 * applies. Files are opened O_RDONLY, never locked, and at most max_records
 * slots are read, newest first, so reading can neither slow logd nor change
 * its log.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define UI_DEFAULT_MAX_RECORDS 20000u
#define UI_MAX_RECORDS_LIMIT   10000000u
#define UI_ERR_MAX             320
#define UI_UUID_MAX            40

typedef struct {
    uint32_t seq;
    uint8_t  type;
    uint64_t mono_ns;
    uint32_t boot_id;
    int32_t  value;
    uint32_t wall_s;
    uint32_t segment; /* index in the segment file name */
    uint64_t index;   /* slot within that segment */
} ui_rec;

typedef struct {
    ui_rec  *recs;        /* oldest first; free with ui_scan_free() */
    size_t   n;
    unsigned segments;    /* segment files present */
    uint64_t bytes;       /* their total size */
    uint64_t damaged;     /* bad records that had a good one after them */
    uint64_t tail_bytes;  /* bytes after the last good record of the newest segment */
    bool     limited;     /* older records exist that were not read */
    char     error[UI_ERR_MAX]; /* why the log could not be read; "" if it could */
} ui_scan;

/*
 * Reads at most the newest max_records records (good or bad). Returns 0, also
 * when the log cannot be read (scan->error says why), or -1 if memory ran out.
 */
int ui_read_log(const char *dir, size_t max_records, ui_scan *scan);
void ui_scan_free(ui_scan *scan);

/* Counter and kernel boot uuid from logd's boot.state; false if missing or damaged. */
bool ui_read_boot_state(const char *path, uint32_t *counter, char uuid[UI_UUID_MAX]);

/* Name of a stored record type ("DEPOSIT", ...), or NULL for any other type. */
const char *ui_type_name(uint8_t type);
/* Case-sensitive: "PAID" -> LOG_T_PAID. False for names of unstored types. */
bool ui_type_from_name(const char *name, uint8_t *type);

/* "PATH does not exist", "permission denied: PATH (...)", or "PATH: strerror". */
void ui_describe_errno(int err, const char *path, char *out, size_t len);

#endif
