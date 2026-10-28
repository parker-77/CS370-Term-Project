#ifndef LOGSVC_H
#define LOGSVC_H

#include <stdbool.h>
#include <stdint.h>

#include "logrec.h"
#include "logstore.h"

/*
 * logd's protocol layer: turns messages from logicd into stored records and
 * replies. No sockets and no clock, so it is testable without either.
 *
 * Usage per wakeup: replies.n = 0; call logsvc_handle() for every message
 * read, then logsvc_end_batch(); send replies.r[0..n) back to logicd.
 *
 * A decision is acknowledged only after the store has synced it. ACKs are
 * cumulative: ACK.seq is the highest seq that is durable.
 */

/* Per batch: at most one reply per message plus one ACK. */
#define LOGSVC_MAX_REPLIES (LOG_BATCH_MAX + 1)

typedef struct {
    int        n;
    log_record r[LOGSVC_MAX_REPLIES];
} logsvc_replies;

typedef struct {
    logstore *store;
    uint32_t  boot_id;
    uint32_t  last_written_seq;
    uint32_t  last_durable_seq;
    bool      dirty;            /* appended since the last sync */
    bool      batch_needs_ack;
    uint64_t  bad_msgs;         /* rejected on arrival */
    uint64_t  dup_msgs;         /* already stored (resend after reconnect) */
    uint64_t  gaps;             /* LOG_GAP records written */
} logsvc;

/* store must already be open; its scan result seeds the sequence state. */
void logsvc_init(logsvc *s, logstore *store, uint32_t boot_id);

/*
 * Call once after init. If the previous run ended abruptly (last record is
 * not LOG_SHUTDOWN) or the scan found damage, writes a LOG_RECOVERY record.
 * Returns 0 or a LOGSTORE_ERR_* code.
 */
int logsvc_start(logsvc *s, uint64_t mono_ns, uint32_t wall_s);

/* Returns 0 or a LOGSTORE_ERR_* code. Bad messages are counted, not errors. */
int logsvc_handle(logsvc *s, const log_record *in, logsvc_replies *out);

/* Syncs and appends the cumulative ACK if the batch held a decision. */
int logsvc_end_batch(logsvc *s, logsvc_replies *out);

/* Makes everything written so far durable (peer closed, shutdown). */
int logsvc_sync(logsvc *s);

/* Writes LOG_SHUTDOWN and syncs. */
int logsvc_shutdown(logsvc *s, uint64_t mono_ns, uint32_t wall_s);

#endif
