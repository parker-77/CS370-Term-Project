#ifndef LOGCLIENT_H
#define LOGCLIENT_H

#include <stdbool.h>
#include <stdint.h>

#include "logrec.h"

/*
 * logicd's side of the connection to logd. logicd owns the poll() loop; this
 * library never blocks and never sleeps. The loop should:
 *   - poll() logclient_fd() for POLLIN (when >= 0) and call logclient_on_readable()
 *   - use logclient_next_wakeup_ms() as a poll timeout and call logclient_tick()
 *
 * State machine: DISCONNECTED -> CONNECTING (HELLO sent) -> READY (HELLO_ACK).
 * On HELLO_ACK the client resumes numbering after logd's last durable seq and
 * resends its unacknowledged decisions, in order, before anything new. If logd
 * is already past every seq this client has issued (a fresh logicd queued
 * decisions before its first HELLO_ACK), the queued decisions are renumbered
 * after logd's seq rather than counted as acknowledged.
 */

typedef enum {
    LOGC_DISCONNECTED,
    LOGC_CONNECTING,
    LOGC_READY,
} logc_state;

typedef struct {
    char       path[108];
    int        fd;
    logc_state state;
    uint32_t   next_seq;       /* next seq to assign; starts at 1 */
    uint32_t   boot_id;        /* from the last HELLO_ACK */
    uint32_t   last_durable;   /* from the last HELLO_ACK / ACK */
    log_record unacked[LOG_MAX_UNACKED];
    int        n_unacked;
    uint64_t   next_retry_ms;
    uint32_t   backoff_ms;
    uint64_t   dropped_events; /* events not sent (disconnected or queue full) */
    uint64_t   reconnects;
} logclient;

/* Returns 0, or -1 if the path does not fit in sockaddr_un. */
int logclient_init(logclient *c, const char *sock_path);

/* fd to poll for POLLIN, or -1 when disconnected. */
int logclient_fd(const logclient *c);

/* Absolute ms of the next connect attempt, or UINT64_MAX if connected. */
uint64_t logclient_next_wakeup_ms(const logclient *c);

/* Attempts a connect when one is due. */
void logclient_tick(logclient *c, uint64_t now_ms);

/* Reads replies; handles HELLO_ACK, ACK and disconnects. Call on POLLIN/POLLHUP. */
void logclient_on_readable(logclient *c, uint64_t now_ms);

/*
 * Fire-and-forget. Always consumes a seq, so anything dropped shows up as a
 * gap in the log. Dropped events are counted in dropped_events.
 */
void logclient_send_event(logclient *c, uint64_t now_ms, log_type type,
                          uint64_t mono_ns, int32_t value, uint32_t wall_s);

/*
 * Kept until acknowledged and resent after a reconnect. Returns -1 without
 * consuming anything if LOG_MAX_UNACKED decisions are already outstanding;
 * the caller should stop reading sensors until an ACK frees a slot.
 */
int logclient_send_decision(logclient *c, uint64_t now_ms, log_type type,
                            uint64_t mono_ns, int32_t value, uint32_t wall_s);

void logclient_close(logclient *c);

#endif
