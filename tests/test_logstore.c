#include <stdint.h>
#include <string.h>

#include "../src/log/logstore.h"
#include "testutil.h"

#define REC sizeof(log_record)

static char dir[64];
static char seg1[128];

static void setup(void)
{
    tmpdir_make(dir);
    snprintf(seg1, sizeof seg1, "%s/seg-00000001.log", dir);
}

static void teardown(void)
{
    tmpdir_remove(dir);
}

static logstore_cfg cfg_for(uint64_t seg_bytes, uint64_t total)
{
    logstore_cfg c;
    memset(&c, 0, sizeof c);
    c.dir = dir;
    c.segment_bytes = seg_bytes;
    c.max_total_bytes = total;
    return c;
}

static log_record rec(uint32_t seq, log_type type)
{
    log_record r;
    log_rec_init(&r, type, seq, 1000u + seq, (int32_t)seq, 0);
    r.boot_id = 1;
    log_rec_seal(&r);
    return r;
}

/* Writes seq 1..n (all events) and syncs. */
static void fill(logstore *s, uint32_t n)
{
    for (uint32_t i = 1; i <= n; i++) {
        log_record r = rec(i, LOG_T_DEPOSIT);
        CHECK(logstore_append(s, &r) == 0);
    }
    CHECK(logstore_sync(s) == 0);
}

static void test_empty_dir_creates_first_segment(void)
{
    setup();
    logstore s;
    logstore_cfg c = cfg_for(REC * 10, REC * 100);
    CHECK(logstore_open(&s, &c) == 0);
    CHECK(s.scan.empty && s.scan.records == 0);
    CHECK(file_size(seg1) == 0);
    logstore_close(&s);
    teardown();
}

static void test_reopen_finds_everything(void)
{
    setup();
    logstore s;
    logstore_cfg c = cfg_for(REC * 1000, REC * 10000);
    CHECK(logstore_open(&s, &c) == 0);
    fill(&s, 5);
    logstore_close(&s);

    CHECK(logstore_open(&s, &c) == 0);
    CHECK(!s.scan.empty && s.scan.records == 5 && s.scan.last_seq == 5);
    CHECK(s.scan.skipped == 0 && s.scan.truncated_bytes == 0);
    CHECK(s.scan.last_type == LOG_T_DEPOSIT && s.scan.max_boot_id == 1);
    /* appending after reopen continues the same file */
    log_record r = rec(6, LOG_T_PAID);
    CHECK(logstore_append(&s, &r) == 0 && logstore_sync(&s) == 0);
    CHECK(file_size(seg1) == (long)(6 * REC));
    logstore_close(&s);
    teardown();
}

static void test_rotation_across_segments(void)
{
    setup();
    logstore s;
    logstore_cfg c = cfg_for(REC * 10, REC * 1000);
    CHECK(logstore_open(&s, &c) == 0);
    fill(&s, 35);
    logstore_close(&s);

    char p[128];
    for (int i = 1; i <= 3; i++) {
        snprintf(p, sizeof p, "%s/seg-%08d.log", dir, i);
        CHECK(file_size(p) == (long)(10 * REC));
    }
    snprintf(p, sizeof p, "%s/seg-00000004.log", dir);
    CHECK(file_size(p) == (long)(5 * REC));

    CHECK(logstore_open(&s, &c) == 0);
    CHECK(s.scan.records == 35 && s.scan.last_seq == 35);
    logstore_close(&s);
    teardown();
}

static void test_prune_deletes_oldest_only(void)
{
    setup();
    logstore s;
    logstore_cfg c = cfg_for(REC * 10, REC * 30);
    CHECK(logstore_open(&s, &c) == 0);
    fill(&s, 100);
    logstore_close(&s);

    char p[128];
    snprintf(p, sizeof p, "%s/seg-00000001.log", dir);
    CHECK(file_size(p) < 0); /* oldest gone */
    snprintf(p, sizeof p, "%s/seg-00000010.log", dir);
    CHECK(file_size(p) >= 0); /* newest kept */

    CHECK(logstore_open(&s, &c) == 0);
    CHECK(s.scan.last_seq == 100);
    CHECK(s.scan.records <= 40 && s.scan.records >= 30);
    logstore_close(&s);
    teardown();
}

static void test_open_rotates_when_last_segment_is_full(void)
{
    setup();
    logstore s;
    logstore_cfg c = cfg_for(REC * 10, REC * 1000);
    CHECK(logstore_open(&s, &c) == 0);
    fill(&s, 10);
    logstore_close(&s);

    CHECK(logstore_open(&s, &c) == 0);
    CHECK(s.active_idx == 2 && s.active_bytes == 0);
    logstore_close(&s);
    teardown();
}

/* A tail cut off at every byte offset inside the last record is truncated away. */
static void test_partial_last_record_every_offset(void)
{
    for (size_t cut = 1; cut < REC; cut++) {
        setup();
        logstore s;
        logstore_cfg c = cfg_for(REC * 1000, REC * 10000);
        CHECK(logstore_open(&s, &c) == 0);
        fill(&s, 5);
        logstore_close(&s);
        CHECK(truncate(seg1, (off_t)(5 * REC - cut)) == 0);

        CHECK(logstore_open(&s, &c) == 0);
        CHECK(s.scan.records == 4 && s.scan.last_seq == 4);
        CHECK(s.scan.truncated_bytes == REC - cut);
        CHECK(s.scan.skipped == 0);
        CHECK(file_size(seg1) == (long)(4 * REC));
        logstore_close(&s);
        teardown();
    }
}

static void flip_bit_in_slot(const char *path, size_t slot, size_t byte)
{
    size_t n;
    unsigned char *b = read_file(path, &n);
    b[slot * REC + byte] ^= 0x10;
    write_file(path, b, n);
    free(b);
}

static void test_bad_crc_in_last_slot_is_truncated(void)
{
    setup();
    logstore s;
    logstore_cfg c = cfg_for(REC * 1000, REC * 10000);
    CHECK(logstore_open(&s, &c) == 0);
    fill(&s, 5);
    logstore_close(&s);
    flip_bit_in_slot(seg1, 4, 20);

    CHECK(logstore_open(&s, &c) == 0);
    CHECK(s.scan.records == 4 && s.scan.truncated_bytes == REC && s.scan.skipped == 0);
    CHECK(file_size(seg1) == (long)(4 * REC));
    logstore_close(&s);
    teardown();
}

static void test_zero_filled_tail_is_truncated(void)
{
    setup();
    logstore s;
    logstore_cfg c = cfg_for(REC * 1000, REC * 10000);
    CHECK(logstore_open(&s, &c) == 0);
    fill(&s, 5);
    logstore_close(&s);

    unsigned char zeros[3 * 32] = {0};
    FILE *f = fopen(seg1, "ab");
    CHECK(f && fwrite(zeros, 1, sizeof zeros, f) == sizeof zeros);
    fclose(f);

    CHECK(logstore_open(&s, &c) == 0);
    CHECK(s.scan.records == 5 && s.scan.last_seq == 5);
    CHECK(s.scan.truncated_bytes == 3 * REC && s.scan.skipped == 0);
    CHECK(file_size(seg1) == (long)(5 * REC));
    logstore_close(&s);
    teardown();
}

static void test_mid_file_damage_is_skipped_not_truncated(void)
{
    setup();
    logstore s;
    logstore_cfg c = cfg_for(REC * 1000, REC * 10000);
    CHECK(logstore_open(&s, &c) == 0);
    fill(&s, 5);
    logstore_close(&s);
    flip_bit_in_slot(seg1, 1, 9);

    CHECK(logstore_open(&s, &c) == 0);
    CHECK(s.scan.records == 4 && s.scan.skipped == 1);
    CHECK(s.scan.truncated_bytes == 0 && s.scan.last_seq == 5);
    CHECK(file_size(seg1) == (long)(5 * REC)); /* untouched */
    logstore_close(&s);
    teardown();
}

static void test_sealed_segment_damage_is_never_truncated(void)
{
    setup();
    logstore s;
    logstore_cfg c = cfg_for(REC * 10, REC * 1000);
    CHECK(logstore_open(&s, &c) == 0);
    fill(&s, 25);
    logstore_close(&s);
    flip_bit_in_slot(seg1, 9, 3); /* last slot of a sealed segment */

    CHECK(logstore_open(&s, &c) == 0);
    CHECK(s.scan.records == 24 && s.scan.skipped == 1 && s.scan.truncated_bytes == 0);
    CHECK(file_size(seg1) == (long)(10 * REC));
    logstore_close(&s);
    teardown();
}

static void test_stray_hello_on_disk_is_rejected(void)
{
    setup();
    logstore s;
    logstore_cfg c = cfg_for(REC * 1000, REC * 10000);
    CHECK(logstore_open(&s, &c) == 0);
    fill(&s, 2);
    log_record bad = rec(3, LOG_T_HELLO); /* valid CRC, wrong place */
    CHECK(logstore_append(&s, &bad) == 0 && logstore_sync(&s) == 0);
    logstore_close(&s);

    CHECK(logstore_open(&s, &c) == 0);
    CHECK(s.scan.records == 2 && s.scan.truncated_bytes == REC);
    logstore_close(&s);
    teardown();
}

static int sync_fails(int fd)
{
    (void)fd;
    return -1;
}

static void test_sync_failure_is_reported_as_such(void)
{
    setup();
    logstore s;
    logstore_cfg c = cfg_for(REC * 1000, REC * 10000);
    CHECK(logstore_open(&s, &c) == 0);
    s.cfg.sync_fn = sync_fails; /* fail only after a clean open */
    log_record r = rec(1, LOG_T_PAID);
    CHECK(logstore_append(&s, &r) == 0);
    CHECK(logstore_sync(&s) == LOGSTORE_ERR_SYNC);
    logstore_close(&s);
    teardown();
}

static void test_sync_failure_during_rotation_is_reported(void)
{
    setup();
    logstore s;
    logstore_cfg c = cfg_for(REC * 4, REC * 1000);
    CHECK(logstore_open(&s, &c) == 0);
    s.cfg.sync_fn = sync_fails;
    int rc = 0;
    for (uint32_t i = 1; i <= 6 && rc == 0; i++) {
        log_record r = rec(i, LOG_T_DEPOSIT);
        rc = logstore_append(&s, &r);
        if (rc == 0)
            rc = logstore_flush(&s);
    }
    CHECK(rc == LOGSTORE_ERR_SYNC);
    logstore_close(&s);
    teardown();
}

static void test_open_fails_when_sync_fails_on_create(void)
{
    setup();
    logstore s;
    logstore_cfg c = cfg_for(REC * 10, REC * 100);
    c.sync_fn = sync_fails;
    CHECK(logstore_open(&s, &c) == LOGSTORE_ERR_SYNC);
    teardown();
}

static void test_bad_config_rejected(void)
{
    setup();
    logstore s;
    logstore_cfg c = cfg_for(REC * 10 + 1, REC * 100);
    CHECK(logstore_open(&s, &c) == LOGSTORE_ERR_IO);
    c = cfg_for(0, REC * 100);
    CHECK(logstore_open(&s, &c) == LOGSTORE_ERR_IO);
    c = cfg_for(REC * 10, REC * 100);
    c.dir = "build/does-not-exist";
    CHECK(logstore_open(&s, &c) == LOGSTORE_ERR_IO);
    teardown();
}

static int beats;
static void beat(void *arg)
{
    (void)arg;
    beats++;
}

static void test_heartbeat_called_per_segment(void)
{
    setup();
    logstore s;
    logstore_cfg c = cfg_for(REC * 10, REC * 1000);
    CHECK(logstore_open(&s, &c) == 0);
    fill(&s, 35); /* 4 segments */
    logstore_close(&s);

    c.heartbeat = beat;
    beats = 0;
    CHECK(logstore_open(&s, &c) == 0);
    CHECK(beats == 4);
    logstore_close(&s);
    teardown();
}

/*
 * Simulated power cut. Remember the file length and last seq at every
 * successful sync, then cut the finished file at each of those lengths
 * followed by a junk tail. Everything synced before the cut must survive.
 */
#define MAX_SYNCS 64
static struct { long size; uint32_t seq; } synced[MAX_SYNCS];
static int n_synced;
static uint32_t current_seq;

static int recording_sync(int fd)
{
    struct stat st;
    if (fstat(fd, &st) == 0 && n_synced < MAX_SYNCS && S_ISREG(st.st_mode)) {
        synced[n_synced].size = (long)st.st_size;
        synced[n_synced].seq = current_seq;
        n_synced++;
    }
    return logstore_default_sync(fd);
}

static void test_power_cut_loses_nothing_that_was_synced(void)
{
    setup();
    logstore s;
    logstore_cfg c = cfg_for(REC * 100000, REC * 1000000);
    c.sync_fn = recording_sync;
    n_synced = 0;
    CHECK(logstore_open(&s, &c) == 0);
    n_synced = 0; /* ignore the sync from creating the segment */
    for (uint32_t i = 1; i <= 90; i++) {
        log_record r = rec(i, i % 3 == 0 ? LOG_T_PAID : LOG_T_DEPOSIT);
        current_seq = i;
        CHECK(logstore_append(&s, &r) == 0);
        if (i % 3 == 0)
            CHECK(logstore_sync(&s) == 0);
    }
    logstore_close(&s);
    CHECK(n_synced == 30);

    size_t total;
    unsigned char *full = read_file(seg1, &total);
    const size_t junk_len[] = {0, 1, 7, 31, 32, 64};
    char cut_dir[64];

    for (int i = 0; i < n_synced; i++) {
        for (size_t j = 0; j < sizeof junk_len / sizeof junk_len[0]; j++) {
            size_t keep = (size_t)synced[i].size;
            unsigned char *img = malloc(keep + junk_len[j]);
            CHECK(img != NULL);
            memcpy(img, full, keep);
            memset(img + keep, 0xA5, junk_len[j]);

            tmpdir_make(cut_dir);
            char p[128];
            snprintf(p, sizeof p, "%s/seg-00000001.log", cut_dir);
            write_file(p, img, keep + junk_len[j]);
            free(img);

            logstore s2;
            logstore_cfg c2 = cfg_for(REC * 100000, REC * 1000000);
            c2.dir = cut_dir;
            CHECK(logstore_open(&s2, &c2) == 0);
            CHECK(s2.scan.records == synced[i].seq);
            CHECK(s2.scan.last_seq == synced[i].seq);
            CHECK(s2.scan.truncated_bytes == junk_len[j]);
            CHECK(s2.scan.skipped == 0);
            logstore_close(&s2);
            tmpdir_remove(cut_dir);
        }
    }
    free(full);
    teardown();
}

int main(void)
{
    test_empty_dir_creates_first_segment();
    test_reopen_finds_everything();
    test_rotation_across_segments();
    test_prune_deletes_oldest_only();
    test_open_rotates_when_last_segment_is_full();
    test_partial_last_record_every_offset();
    test_bad_crc_in_last_slot_is_truncated();
    test_zero_filled_tail_is_truncated();
    test_mid_file_damage_is_skipped_not_truncated();
    test_sealed_segment_damage_is_never_truncated();
    test_stray_hello_on_disk_is_rejected();
    test_sync_failure_is_reported_as_such();
    test_sync_failure_during_rotation_is_reported();
    test_open_fails_when_sync_fails_on_create();
    test_bad_config_rejected();
    test_heartbeat_called_per_segment();
    test_power_cut_loses_nothing_that_was_synced();

    if (failures) {
        fprintf(stderr, "%d check(s) failed\n", failures);
        return 1;
    }
    puts("all logstore tests passed");
    return 0;
}
