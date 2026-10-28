#ifndef LOGSTORE_H
#define LOGSTORE_H

#include <stdbool.h>
#include <stdint.h>

#include "logrec.h"

/*
 * Append-only segment store for logd. Records go to fixed-size segment files
 * (seg-%08u.log) in one directory. Nothing is overwritten in place; when the
 * total size cap is passed the oldest segment is deleted.
 *
 * open() runs the recovery scan: a damaged tail of the last segment (an
 * interrupted write) is truncated; damaged records followed by good ones
 * (media corruption) are skipped and counted, never truncated.
 */

#define LOGSTORE_ERR_IO   (-1)
#define LOGSTORE_ERR_SYNC (-2) /* a sync call failed; the data is not durable */

typedef struct {
    const char *dir;               /* must already exist */
    uint64_t segment_bytes;        /* nonzero multiple of sizeof(log_record) */
    uint64_t max_total_bytes;
    int (*sync_fn)(int fd);        /* NULL = fdatasync; tests inject failures */
    void (*heartbeat)(void *arg);  /* called once per segment during the scan */
    void *heartbeat_arg;
} logstore_cfg;

typedef struct {
    uint64_t records;          /* valid records found */
    uint64_t skipped;          /* damaged records followed by good ones */
    uint64_t truncated_bytes;  /* interrupted tail removed from the last segment */
    uint32_t last_seq;
    uint32_t max_boot_id;
    uint8_t  last_type;        /* type of the last valid record */
    bool     empty;            /* no valid record anywhere */
} logstore_scan;

typedef struct {
    logstore_cfg  cfg;
    int           dirfd;
    int           fd;            /* active segment */
    uint32_t      active_idx;
    uint64_t      active_bytes;
    log_record    buf[LOG_WRITE_BUF_RECORDS];
    int           n_buf;
    logstore_scan scan;          /* result of the open-time scan */
} logstore;

/* The sync used when cfg.sync_fn is NULL (fdatasync; fsync on macOS). */
int logstore_default_sync(int fd);

/* Returns 0, LOGSTORE_ERR_IO or LOGSTORE_ERR_SYNC (errno set for IO). */
int logstore_open(logstore *s, const logstore_cfg *cfg);

/* Buffers the record; writes the buffer out when it is full. */
int logstore_append(logstore *s, const log_record *r);

/* write()s buffered records. Not durable until logstore_sync(). */
int logstore_flush(logstore *s);

/* Flush, then make everything written so far durable. */
int logstore_sync(logstore *s);

/* Records buffered but not yet written. */
int logstore_pending(const logstore *s);

/* Closes descriptors. Does not flush: sync first if the data matters. */
void logstore_close(logstore *s);

#endif
