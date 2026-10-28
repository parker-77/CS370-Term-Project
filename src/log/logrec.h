#ifndef LOGREC_H
#define LOGREC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "log_config.h"

/*
 * The 32-byte record used both on the logicd <-> logd socket and on disk.
 * Fields are host byte order: the log is only ever read by the machine
 * that wrote it. crc32 covers every byte before it.
 */

#define LOG_MAGIC   0xB0C7u
#define LOG_VERSION 1u

typedef enum {
    /* logicd -> logd */
    LOG_T_HELLO        = 1,
    LOG_T_DEPOSIT      = 2,
    LOG_T_WEIGHT_DELTA = 3,
    LOG_T_SENSOR_FAULT = 4,
    LOG_T_SENSOR_OK    = 5,
    LOG_T_PAID         = 16,
    LOG_T_UNPAID       = 17,
    LOG_T_UNKNOWN      = 18,
    LOG_T_DONATION     = 19,
    /* written by logd itself, seq 0 */
    LOG_T_GAP          = 0x40, /* value = number of missing seqs */
    LOG_T_RECOVERY     = 0x41, /* value = records skipped; prior run ended abruptly */
    LOG_T_SHUTDOWN     = 0x42, /* clean shutdown marker */
    /* logd -> logicd, never stored */
    LOG_T_HELLO_ACK    = 0x80, /* seq = last durable seq, boot_id = boot counter */
    LOG_T_ACK          = 0x81, /* seq = highest durable seq (cumulative) */
} log_type;

typedef struct {
    uint16_t magic;
    uint8_t  version;
    uint8_t  type;
    uint32_t seq;      /* assigned by logicd; 0 for logd-written records */
    uint64_t mono_ns;  /* CLOCK_MONOTONIC, from the kernel edge event */
    uint32_t boot_id;  /* stamped by logd */
    int32_t  value;
    uint32_t wall_s;   /* wall clock, may be wrong without an RTC */
    uint32_t crc32;
} log_record;

_Static_assert(sizeof(log_record) == 32, "log_record must be exactly 32 bytes");

uint32_t log_crc32(const void *data, size_t len);

/* Fills magic and version, zeroes the rest. */
void log_rec_init(log_record *r, log_type type, uint32_t seq, uint64_t mono_ns,
                  int32_t value, uint32_t wall_s);

/* Computes and stores the CRC. Call after the last field change. */
void log_rec_seal(log_record *r);

/* True if magic, version, type and CRC are all good. */
bool log_rec_valid(const log_record *r);

bool log_type_is_decision(uint8_t type);
/* Types logicd is allowed to send (HELLO, events, decisions). */
bool log_type_is_client(uint8_t type);
/* Types that may appear in a segment file: events, decisions, logd markers. */
bool log_type_is_stored(uint8_t type);

#endif
