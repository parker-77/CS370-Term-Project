#include <stdint.h>
#include <string.h>

#include "../src/log/logsvc.h"
#include "testutil.h"

#define REC sizeof(log_record)
#define BOOT 4u

static char dir[64];
static char seg1[128];

static logstore_cfg cfg(void)
{
    logstore_cfg c;
    memset(&c, 0, sizeof c);
    c.dir = dir;
    c.segment_bytes = REC * 100000;
    c.max_total_bytes = REC * 1000000;
    return c;
}

static void setup(void)
{
    tmpdir_make(dir);
    snprintf(seg1, sizeof seg1, "%s/seg-00000001.log", dir);
}

static void teardown(void)
{
    tmpdir_remove(dir);
}

typedef struct {
    logstore store;
    logsvc   svc;
} rig;

static void rig_open(rig *g)
{
    logstore_cfg c = cfg();
    CHECK(logstore_open(&g->store, &c) == 0);
    logsvc_init(&g->svc, &g->store, BOOT);
}

static void rig_close(rig *g)
{
    logstore_close(&g->store);
}

static log_record mk(log_type type, uint32_t seq)
{
    log_record r;
    log_rec_init(&r, type, seq, 5000u + seq, (int32_t)seq * 10, 0);
    log_rec_seal(&r);
    return r;
}

static int feed(rig *g, log_record r, logsvc_replies *out)
{
    return logsvc_handle(&g->svc, &r, out);
}

/* All records currently in segment 1, as written to the file. Caller frees. */
static log_record *on_disk(size_t *n)
{
    size_t bytes;
    unsigned char *b = read_file(seg1, &bytes);
    *n = bytes / REC;
    return (log_record *)b;
}

static void test_hello_on_fresh_log(void)
{
    setup();
    rig g;
    rig_open(&g);
    logsvc_replies out = {0};
    CHECK(feed(&g, mk(LOG_T_HELLO, 0), &out) == 0);
    CHECK(out.n == 1 && out.r[0].type == LOG_T_HELLO_ACK);
    CHECK(out.r[0].seq == 0 && out.r[0].boot_id == BOOT);
    CHECK(log_rec_valid(&out.r[0]));
    CHECK(logstore_pending(&g.store) == 0);
    rig_close(&g);
    teardown();
}

static void test_events_alone_get_no_ack(void)
{
    setup();
    rig g;
    rig_open(&g);
    logsvc_replies out = {0};
    CHECK(feed(&g, mk(LOG_T_DEPOSIT, 1), &out) == 0);
    CHECK(feed(&g, mk(LOG_T_WEIGHT_DELTA, 2), &out) == 0);
    CHECK(logsvc_end_batch(&g.svc, &out) == 0);
    CHECK(out.n == 0);
    CHECK(g.svc.last_durable_seq == 0 && g.svc.last_written_seq == 2);
    rig_close(&g);
    teardown();
}

static void test_decision_is_acked_after_sync_and_is_on_disk(void)
{
    setup();
    rig g;
    rig_open(&g);
    logsvc_replies out = {0};
    CHECK(feed(&g, mk(LOG_T_DEPOSIT, 1), &out) == 0);
    CHECK(feed(&g, mk(LOG_T_PAID, 2), &out) == 0);
    CHECK(logsvc_end_batch(&g.svc, &out) == 0);
    CHECK(out.n == 1 && out.r[0].type == LOG_T_ACK && out.r[0].seq == 2);
    CHECK(g.svc.last_durable_seq == 2);
    /* durable now: visible in the file without closing the store */
    size_t n;
    log_record *d = on_disk(&n);
    CHECK(n == 2 && d[0].seq == 1 && d[1].seq == 2 && d[1].type == LOG_T_PAID);
    free(d);
    rig_close(&g);
    teardown();
}

static void test_one_cumulative_ack_per_batch(void)
{
    setup();
    rig g;
    rig_open(&g);
    logsvc_replies out = {0};
    CHECK(feed(&g, mk(LOG_T_DEPOSIT, 1), &out) == 0);
    CHECK(feed(&g, mk(LOG_T_UNPAID, 2), &out) == 0);
    CHECK(feed(&g, mk(LOG_T_WEIGHT_DELTA, 3), &out) == 0);
    CHECK(feed(&g, mk(LOG_T_PAID, 4), &out) == 0);
    CHECK(logsvc_end_batch(&g.svc, &out) == 0);
    CHECK(out.n == 1 && out.r[0].type == LOG_T_ACK && out.r[0].seq == 4);
    out.n = 0;
    CHECK(logsvc_end_batch(&g.svc, &out) == 0 && out.n == 0); /* nothing new */
    rig_close(&g);
    teardown();
}

static int sync_fails(int fd)
{
    (void)fd;
    return -1;
}

static void test_sync_failure_means_no_ack(void)
{
    setup();
    rig g;
    rig_open(&g);
    g.store.cfg.sync_fn = sync_fails;
    logsvc_replies out = {0};
    CHECK(feed(&g, mk(LOG_T_PAID, 1), &out) == 0);
    CHECK(logsvc_end_batch(&g.svc, &out) == LOGSTORE_ERR_SYNC);
    CHECK(out.n == 0);
    CHECK(g.svc.last_durable_seq == 0);
    rig_close(&g);
    teardown();
}

static void test_boot_id_is_stamped_and_senders_value_ignored(void)
{
    setup();
    rig g;
    rig_open(&g);
    logsvc_replies out = {0};
    log_record r = mk(LOG_T_PAID, 1);
    r.boot_id = 99;
    log_rec_seal(&r);
    CHECK(feed(&g, r, &out) == 0);
    CHECK(logsvc_end_batch(&g.svc, &out) == 0);
    size_t n;
    log_record *d = on_disk(&n);
    CHECK(n == 1 && d[0].boot_id == BOOT && log_rec_valid(&d[0]));
    free(d);
    rig_close(&g);
    teardown();
}

static void test_duplicates_are_dropped_but_decisions_still_acked(void)
{
    setup();
    rig g;
    rig_open(&g);
    logsvc_replies out = {0};
    CHECK(feed(&g, mk(LOG_T_DEPOSIT, 1), &out) == 0);
    CHECK(feed(&g, mk(LOG_T_PAID, 2), &out) == 0);
    CHECK(logsvc_end_batch(&g.svc, &out) == 0);

    out.n = 0;
    CHECK(feed(&g, mk(LOG_T_DEPOSIT, 1), &out) == 0); /* resend */
    CHECK(logsvc_end_batch(&g.svc, &out) == 0);
    CHECK(out.n == 0 && g.svc.dup_msgs == 1); /* event dup: no ack needed */

    CHECK(feed(&g, mk(LOG_T_PAID, 2), &out) == 0); /* decision resend */
    CHECK(logsvc_end_batch(&g.svc, &out) == 0);
    CHECK(out.n == 1 && out.r[0].type == LOG_T_ACK && out.r[0].seq == 2);

    CHECK(logsvc_sync(&g.svc) == 0);
    size_t n;
    log_record *d = on_disk(&n);
    CHECK(n == 2);
    free(d);
    rig_close(&g);
    teardown();
}

static void test_gap_is_logged_before_the_late_record(void)
{
    setup();
    rig g;
    rig_open(&g);
    logsvc_replies out = {0};
    CHECK(feed(&g, mk(LOG_T_DEPOSIT, 1), &out) == 0);
    CHECK(feed(&g, mk(LOG_T_DEPOSIT, 5), &out) == 0);
    CHECK(logsvc_sync(&g.svc) == 0);
    size_t n;
    log_record *d = on_disk(&n);
    CHECK(n == 3);
    CHECK(d[1].type == LOG_T_GAP && d[1].value == 3 && d[1].seq == 0);
    CHECK(d[2].seq == 5);
    CHECK(g.svc.gaps == 1);
    free(d);
    rig_close(&g);
    teardown();
}

static void test_bad_messages_are_counted_and_not_stored(void)
{
    setup();
    rig g;
    rig_open(&g);
    logsvc_replies out = {0};

    log_record bad_crc = mk(LOG_T_PAID, 1);
    bad_crc.crc32 ^= 1;
    CHECK(feed(&g, bad_crc, &out) == 0);

    log_record bad_magic = mk(LOG_T_PAID, 2);
    bad_magic.magic = 0;
    log_rec_seal(&bad_magic);
    CHECK(feed(&g, bad_magic, &out) == 0);

    CHECK(feed(&g, mk(LOG_T_ACK, 3), &out) == 0);       /* reply type */
    CHECK(feed(&g, mk(LOG_T_SHUTDOWN, 4), &out) == 0);  /* logd-only type */
    CHECK(feed(&g, mk(LOG_T_GAP, 5), &out) == 0);       /* logd-only type */
    CHECK(feed(&g, mk(LOG_T_PAID, 0), &out) == 0);      /* seq 0 is reserved */

    CHECK(g.svc.bad_msgs == 6);
    CHECK(logsvc_end_batch(&g.svc, &out) == 0);
    CHECK(out.n == 0 && logstore_pending(&g.store) == 0);
    CHECK(g.svc.last_written_seq == 0);
    rig_close(&g);
    teardown();
}

static void test_hello_makes_unsynced_events_durable_first(void)
{
    setup();
    rig g;
    rig_open(&g);
    logsvc_replies out = {0};
    CHECK(feed(&g, mk(LOG_T_DEPOSIT, 1), &out) == 0);
    CHECK(feed(&g, mk(LOG_T_DEPOSIT, 2), &out) == 0);
    CHECK(g.svc.last_durable_seq == 0);
    CHECK(feed(&g, mk(LOG_T_HELLO, 0), &out) == 0);
    CHECK(out.n == 1 && out.r[0].type == LOG_T_HELLO_ACK && out.r[0].seq == 2);
    size_t n;
    log_record *d = on_disk(&n);
    CHECK(n == 2);
    free(d);
    rig_close(&g);
    teardown();
}

/* logd dies with events unsynced; the restarted logd tells logicd where to resume. */
static void test_restart_resume_and_resend(void)
{
    setup();
    rig g;
    rig_open(&g);
    logsvc_replies out = {0};
    CHECK(feed(&g, mk(LOG_T_DEPOSIT, 1), &out) == 0);
    CHECK(feed(&g, mk(LOG_T_WEIGHT_DELTA, 2), &out) == 0);
    CHECK(feed(&g, mk(LOG_T_PAID, 3), &out) == 0);
    CHECK(logsvc_end_batch(&g.svc, &out) == 0);
    CHECK(out.r[0].seq == 3);
    CHECK(feed(&g, mk(LOG_T_DEPOSIT, 4), &out) == 0); /* buffered, never written */
    rig_close(&g);                                    /* "kill -9" */

    rig g2;
    rig_open(&g2);
    CHECK(logsvc_start(&g2.svc, 1, 0) == 0); /* previous run did not shut down */
    out.n = 0;
    CHECK(feed(&g2, mk(LOG_T_HELLO, 0), &out) == 0);
    CHECK(out.r[0].type == LOG_T_HELLO_ACK && out.r[0].seq == 3);

    /* logicd resends its unacked decision 4 and continues */
    out.n = 0;
    CHECK(feed(&g2, mk(LOG_T_UNPAID, 4), &out) == 0);
    CHECK(feed(&g2, mk(LOG_T_PAID, 3), &out) == 0); /* already durable: dup */
    CHECK(logsvc_end_batch(&g2.svc, &out) == 0);
    CHECK(out.n == 1 && out.r[0].seq == 4);
    CHECK(g2.svc.dup_msgs == 1);
    rig_close(&g2);
    teardown();
}

static void test_start_on_empty_or_clean_log_writes_nothing(void)
{
    setup();
    rig g;
    rig_open(&g);
    CHECK(logsvc_start(&g.svc, 1, 0) == 0);
    CHECK(file_size(seg1) == 0 && logstore_pending(&g.store) == 0);
    CHECK(feed(&g, mk(LOG_T_PAID, 1), &(logsvc_replies){0}) == 0);
    CHECK(logsvc_shutdown(&g.svc, 2, 0) == 0);
    rig_close(&g);

    rig g2;
    rig_open(&g2);
    CHECK(logsvc_start(&g2.svc, 3, 0) == 0);
    CHECK(file_size(seg1) == (long)(2 * REC)); /* PAID + SHUTDOWN, no RECOVERY */
    rig_close(&g2);
    teardown();
}

static void test_start_after_abrupt_end_writes_recovery(void)
{
    setup();
    rig g;
    rig_open(&g);
    logsvc_replies out = {0};
    CHECK(feed(&g, mk(LOG_T_PAID, 1), &out) == 0);
    CHECK(logsvc_end_batch(&g.svc, &out) == 0);
    rig_close(&g); /* no SHUTDOWN marker */

    rig g2;
    rig_open(&g2);
    CHECK(logsvc_start(&g2.svc, 77, 0) == 0);
    size_t n;
    log_record *d = on_disk(&n);
    CHECK(n == 2 && d[1].type == LOG_T_RECOVERY && d[1].value == 0);
    CHECK(d[1].mono_ns == 77 && d[1].boot_id == BOOT);
    free(d);
    rig_close(&g2);
    teardown();
}

static void test_start_reports_skipped_records_in_recovery(void)
{
    setup();
    rig g;
    rig_open(&g);
    logsvc_replies out = {0};
    for (uint32_t i = 1; i <= 4; i++)
        CHECK(feed(&g, mk(LOG_T_DEPOSIT, i), &out) == 0);
    CHECK(logsvc_shutdown(&g.svc, 9, 0) == 0);
    rig_close(&g);

    size_t n;
    unsigned char *b = read_file(seg1, &n);
    b[1 * REC + 10] ^= 0x04; /* corrupt record 2 */
    write_file(seg1, b, n);
    free(b);

    rig g2;
    rig_open(&g2);
    CHECK(g2.store.scan.skipped == 1);
    CHECK(logsvc_start(&g2.svc, 10, 0) == 0);
    log_record *d = on_disk(&n);
    CHECK(d[n - 1].type == LOG_T_RECOVERY && d[n - 1].value == 1);
    free(d);
    rig_close(&g2);
    teardown();
}

static void test_shutdown_marker_is_durable(void)
{
    setup();
    rig g;
    rig_open(&g);
    CHECK(logsvc_shutdown(&g.svc, 5, 0) == 0);
    size_t n;
    log_record *d = on_disk(&n);
    CHECK(n == 1 && d[0].type == LOG_T_SHUTDOWN && d[0].boot_id == BOOT);
    free(d);
    rig_close(&g);
    teardown();
}

int main(void)
{
    test_hello_on_fresh_log();
    test_events_alone_get_no_ack();
    test_decision_is_acked_after_sync_and_is_on_disk();
    test_one_cumulative_ack_per_batch();
    test_sync_failure_means_no_ack();
    test_boot_id_is_stamped_and_senders_value_ignored();
    test_duplicates_are_dropped_but_decisions_still_acked();
    test_gap_is_logged_before_the_late_record();
    test_bad_messages_are_counted_and_not_stored();
    test_hello_makes_unsynced_events_durable_first();
    test_restart_resume_and_resend();
    test_start_on_empty_or_clean_log_writes_nothing();
    test_start_after_abrupt_end_writes_recovery();
    test_start_reports_skipped_records_in_recovery();
    test_shutdown_marker_is_durable();

    if (failures) {
        fprintf(stderr, "%d check(s) failed\n", failures);
        return 1;
    }
    puts("all logsvc tests passed");
    return 0;
}
