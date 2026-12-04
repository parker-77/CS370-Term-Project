/*
 * ui/uilog.c, the read-only segment reader, against synthetic segment files
 * (encoded independently in ui_fakes.h) and against a log written by the real
 * logd code (logrec.c, logstore.c, logboot.c). Synthetic data only.
 */
#include <fcntl.h>
#include <sys/stat.h>
#include <time.h>

#include "../src/log/logboot.h"
#include "../src/log/logrec.h"
#include "../src/log/logstore.h"
#include "../src/ipc/msg.h"
#include "../src/sensors/sensord_common.h"
#include "../src/sup/child.h"
#include "../ui/uilog.h"
#include "logicd_config.h"
#include "ui_fakes.h"

_Static_assert(UI_N_DAEMONS == CH_COUNT, "ui/uisys.c UI_DAEMONS must list every child bouquetd supervises");

static unsigned char R[64][32];

static void test_bitwise_crc32_is_logd_crc32(void)
{
    unsigned char data[1000];
    static const size_t lens[] = { 0, 1, 27, 28, 48, 1000 };
    unsigned seed = 370;

    for (size_t i = 0; i < sizeof data; i++) {
        seed = seed * 1103515245u + 12345u;
        data[i] = (unsigned char)(seed >> 16);
    }
    for (size_t i = 0; i < sizeof lens / sizeof lens[0]; i++)
        CHECK(fk_crc32(data, lens[i]) == log_crc32(data, lens[i]));
    CHECK(log_crc32("123456789", 9) == 0xCBF43926u); /* the CRC-32/IEEE check value (zlib.crc32) */
}

static void test_fields_decode_at_logrec_offsets(void)
{
    char d[64];
    ui_scan s;

    fk_tmpdir(d);
    fk_encode(R[0], FK_WEIGHT_DELTA, 7, 123456789012ull, 3, -450, 1700000123u);
    fk_write_segment(d, 1, R[0], 1, NULL, 0);
    CHECK(ui_read_log(d, UI_DEFAULT_MAX_RECORDS, &s) == 0);
    CHECK(s.error[0] == '\0');
    CHECK(s.n == 1);
    if (s.n == 1) {
        const ui_rec *r = &s.recs[0];
        CHECK(r->type == FK_WEIGHT_DELTA && r->seq == 7 && r->mono_ns == 123456789012ull);
        CHECK(r->boot_id == 3 && r->value == -450 && r->wall_s == 1700000123u);
        CHECK(r->segment == 1 && r->index == 0);
        CHECK(strcmp(ui_type_name(r->type), "WEIGHT_DELTA") == 0);
    }
    ui_scan_free(&s);
    fk_rmtree(d);
}

static void test_segments_read_in_index_order_oldest_first(void)
{
    static const char *const junk[] = { "seg-1.log", "seg-0000000x.log", "seg-00000003.log.tmp", "boot.state" };
    char d[64], path[256];
    ui_scan s;

    fk_tmpdir(d);
    fk_encode(R[0], FK_PAID, 3, 0, 1, 0, FK_WALL0);
    fk_write_segment(d, 10, R[0], 1, NULL, 0);
    fk_encode(R[0], FK_DEPOSIT, 1, 0, 1, 0, FK_WALL0);
    fk_encode(R[1], FK_WEIGHT_DELTA, 2, 0, 1, 0, FK_WALL0);
    fk_write_segment(d, 2, R[0], 2, NULL, 0);
    fk_encode(R[2], FK_UNPAID, 99, 0, 1, 0, FK_WALL0);
    for (size_t i = 0; i < sizeof junk / sizeof junk[0]; i++) {
        snprintf(path, sizeof path, "%s/%s", d, junk[i]);
        fk_write(path, R[2], 32);
    }
    CHECK(ui_read_log(d, UI_DEFAULT_MAX_RECORDS, &s) == 0);
    CHECK(s.n == 3);
    if (s.n == 3)
        CHECK(s.recs[0].seq == 1 && s.recs[1].seq == 2 && s.recs[2].seq == 3);
    CHECK(s.segments == 2);
    CHECK(s.bytes == 3 * 32);
    CHECK(!s.limited);
    ui_scan_free(&s);
    fk_rmtree(d);
}

static void test_damaged_records_are_counted_not_returned(void)
{
    char d[64];
    ui_scan s;

    fk_tmpdir(d);
    fk_encode(R[0], FK_DEPOSIT, 1, 0, 1, 0, FK_WALL0);
    fk_encode(R[1], FK_DEPOSIT, 2, 0, 1, 0, FK_WALL0);
    R[1][20] ^= 0x01;                                                 /* bad CRC */
    fk_encode_full(R[2], FK_DEPOSIT, 3, 0, 1, 0, FK_WALL0, 0x1234, 1); /* bad magic */
    fk_encode_full(R[3], FK_DEPOSIT, 4, 0, 1, 0, FK_WALL0, 0xB0C7, 2); /* bad version */
    fk_encode(R[4], FK_HELLO, 0, 0, 1, 0, FK_WALL0);                  /* never stored (log_type_is_stored) */
    fk_encode(R[5], FK_DEPOSIT, 5, 0, 1, 0, FK_WALL0);
    fk_write_segment(d, 1, R[0], 6, NULL, 0);
    CHECK(ui_read_log(d, UI_DEFAULT_MAX_RECORDS, &s) == 0);
    CHECK(s.n == 2);
    if (s.n == 2)
        CHECK(s.recs[0].seq == 1 && s.recs[1].seq == 5);
    CHECK(s.damaged == 4);
    CHECK(s.tail_bytes == 0);
    ui_scan_free(&s);
    fk_rmtree(d);
}

static void test_torn_tail_of_newest_segment_is_ignored_and_reported(void)
{
    unsigned char extra[10];
    char d[64];
    ui_scan s;

    fk_tmpdir(d);
    memset(extra, 1, sizeof extra);
    fk_encode(R[0], FK_DEPOSIT, 1, 0, 1, 0, FK_WALL0);
    fk_write_segment(d, 1, R[0], 1, NULL, 0);
    fk_encode(R[0], FK_DEPOSIT, 2, 0, 1, 0, FK_WALL0);
    fk_encode(R[1], FK_PAID, 2, 0, 1, 0, FK_WALL0);
    R[1][5] ^= 0xFF;
    fk_write_segment(d, 2, R[0], 2, extra, sizeof extra);
    CHECK(ui_read_log(d, UI_DEFAULT_MAX_RECORDS, &s) == 0);
    CHECK(s.n == 2);
    if (s.n == 2)
        CHECK(s.recs[0].seq == 1 && s.recs[1].seq == 2);
    CHECK(s.damaged == 0);
    CHECK(s.tail_bytes == 32 + 10);
    ui_scan_free(&s);
    fk_rmtree(d);
}

static void test_read_is_bounded_to_the_newest_records(void)
{
    char d[64];
    ui_scan s;
    bool ok;

    fk_tmpdir(d);
    for (int i = 0; i < 10; i++)
        fk_encode(R[i], FK_DEPOSIT, (uint32_t)i + 1, 0, 1, 0, FK_WALL0);
    fk_write_segment(d, 1, R[0], 10, NULL, 0);
    for (int i = 0; i < 5; i++)
        fk_encode(R[i], FK_DEPOSIT, (uint32_t)i + 11, 0, 1, 0, FK_WALL0);
    fk_write_segment(d, 2, R[0], 5, NULL, 0);

    CHECK(ui_read_log(d, 7, &s) == 0);
    ok = s.n == 7;
    for (size_t i = 0; ok && i < 7; i++)
        ok = s.recs[i].seq == 9 + i;
    CHECK(ok);
    CHECK(s.limited);
    ui_scan_free(&s);

    CHECK(ui_read_log(d, 5, &s) == 0);
    ok = s.n == 5;
    for (size_t i = 0; ok && i < 5; i++)
        ok = s.recs[i].seq == 11 + i;
    CHECK(ok);
    CHECK(s.limited);
    ui_scan_free(&s);
    fk_rmtree(d);
}

static void test_empty_and_missing_directories(void)
{
    char d[64], missing[128];
    ui_scan s;

    fk_tmpdir(d);
    CHECK(ui_read_log(d, UI_DEFAULT_MAX_RECORDS, &s) == 0);
    CHECK(s.n == 0 && s.segments == 0 && s.error[0] == '\0');
    ui_scan_free(&s);
    snprintf(missing, sizeof missing, "%s/nope", d);
    CHECK(ui_read_log(missing, UI_DEFAULT_MAX_RECORDS, &s) == 0);
    CHECK(s.error[0] != '\0');
    CHECK(contains(s.error, "nope"));
    CHECK(contains(s.error, "does not exist"));
    ui_scan_free(&s);
    fk_rmtree(d);
}

/* Reading leaves the log byte for byte as it was, and the reader has no way to write. */
static void test_never_opens_for_writing(void)
{
    static const char *const forbidden[] = { "O_WRONLY", "O_RDWR", "O_CREAT", "O_TRUNC", "O_APPEND", "fopen",
                                             "unlink", "rename", "ftruncate", "write(", "pwrite", "mkdir" };
    char d[64], path[256];
    struct stat before, after;
    unsigned char back[32];
    ui_scan s;
    FILE *f;
    char *src;
    long len;

    fk_tmpdir(d);
    fk_encode(R[0], FK_DEPOSIT, 1, 0, 1, 0, FK_WALL0);
    fk_write_segment(d, 1, R[0], 1, R[0], 7); /* with a torn tail logd would truncate */
    snprintf(path, sizeof path, "%s/seg-00000001.log", d);
    CHECK(stat(path, &before) == 0);
    CHECK(ui_read_log(d, UI_DEFAULT_MAX_RECORDS, &s) == 0);
    CHECK(s.n == 1 && s.tail_bytes == 7);
    ui_scan_free(&s);
    CHECK(stat(path, &after) == 0);
    CHECK(after.st_size == 39 && after.st_mtime == before.st_mtime);
    f = fopen(path, "rb");
    CHECK(f && fread(back, 1, 32, f) == 32 && memcmp(back, R[0], 32) == 0);
    if (f)
        fclose(f);
    fk_rmtree(d);

    f = fopen("ui/uilog.c", "rb");
    CHECK(f != NULL);
    if (!f)
        return;
    fseek(f, 0, SEEK_END);
    len = ftell(f);
    fseek(f, 0, SEEK_SET);
    src = calloc((size_t)len + 1, 1);
    CHECK(src && fread(src, 1, (size_t)len, f) == (size_t)len);
    fclose(f);
    for (size_t i = 0; src && i < sizeof forbidden / sizeof forbidden[0]; i++) {
        if (strstr(src, forbidden[i])) {
            fprintf(stderr, "ui/uilog.c uses %s\n", forbidden[i]);
            CHECK(!"ui/uilog.c must only read");
        }
    }
    free(src);
}

static void test_boot_state_reads_counter_and_uuid(void)
{
    char d[64], p[128], uuid[UI_UUID_MAX];
    uint32_t counter = 0;

    fk_tmpdir(d);
    snprintf(p, sizeof p, "%s/boot.state", d);
    fk_write_boot_state(d, 7, FK_BOOT_UUID, 0xB007C0DEu);
    CHECK(ui_read_boot_state(p, &counter, uuid));
    CHECK(counter == 7 && strcmp(uuid, FK_BOOT_UUID) == 0);
    fk_rmtree(d);
}

static void test_boot_state_damaged_or_missing_is_false(void)
{
    char d[64], p[128], uuid[UI_UUID_MAX];
    unsigned char b[52];
    uint32_t counter;
    FILE *f;

    fk_tmpdir(d);
    snprintf(p, sizeof p, "%s/boot.state", d);
    CHECK(!ui_read_boot_state(p, &counter, uuid));
    fk_write_boot_state(d, 7, FK_BOOT_UUID, 0xDEADBEEFu);
    CHECK(!ui_read_boot_state(p, &counter, uuid));
    fk_write_boot_state(d, 7, FK_BOOT_UUID, 0xB007C0DEu);
    f = fopen(p, "rb");
    CHECK(f && fread(b, 1, sizeof b, f) == sizeof b);
    if (f)
        fclose(f);
    b[4] ^= 1;
    fk_write(p, b, sizeof b);
    CHECK(!ui_read_boot_state(p, &counter, uuid));
    fk_rmtree(d);
}

/* ---- against the real logd code (was make ui-crosscheck) ---- */

static const struct {
    log_type type;
    uint32_t seq;
    int32_t  value;
} SCENARIO[] = {
    { LOG_T_SENSOR_OK, 1, SM_SRC_PIRD },         { LOG_T_SENSOR_OK, 2, SM_SRC_SCALED },
    { LOG_T_DEPOSIT, 3, 0 },                     { LOG_T_WEIGHT_DELTA, 4, -450 },
    { LOG_T_PAID, 5, 450 },                      { LOG_T_WEIGHT_DELTA, 6, -300 },
    { LOG_T_UNPAID, 7, 300 },                    { LOG_T_GAP, 0, 2 },
    { LOG_T_SENSOR_FAULT, 10, BQ_FAULT_SCALE_NO_DATA }, { LOG_T_SENSOR_FAULT, 11, LOGICD_FAULT_DISCONNECT },
    { LOG_T_DONATION, 12, 0 },                   { LOG_T_UNKNOWN, 13, 200 },
    { LOG_T_SHUTDOWN, 0, 0 },
};
#define N_SCENARIO (sizeof SCENARIO / sizeof SCENARIO[0])

static void test_type_names_are_the_stored_types(void)
{
    for (int t = 0; t < 256; t++) {
        const char *name = ui_type_name((uint8_t)t);
        uint8_t back;
        CHECK((name != NULL) == log_type_is_stored((uint8_t)t));
        if (name)
            CHECK(ui_type_from_name(name, &back) && back == t);
    }
}

static void test_reads_the_log_logd_code_wrote(void)
{
    char d[64], uuid_path[128], state[128], uuid[UI_UUID_MAX];
    logstore store;
    logstore_cfg cfg;
    uint32_t boot = 0, counter = 0;
    ui_scan s;
    bool ok;

    fk_tmpdir(d);
    snprintf(uuid_path, sizeof uuid_path, "%s/fake_boot_id", d);
    fk_write_text(uuid_path, FK_BOOT_UUID "\n");
    memset(&cfg, 0, sizeof cfg);
    cfg.dir = d;
    cfg.segment_bytes = 5 * sizeof(log_record); /* tiny segments: the reader must cross files */
    cfg.max_total_bytes = 1024 * 1024;
    CHECK(logstore_open(&store, &cfg) == 0);
    CHECK(logboot_get(d, uuid_path, store.scan.max_boot_id, NULL, &boot) == 0);
    for (size_t i = 0; i < N_SCENARIO; i++) {
        log_record r;
        /* distinct mono_ns and wall_s per record, so a field mix-up shows */
        log_rec_init(&r, SCENARIO[i].type, SCENARIO[i].seq, 1000000000ull * (i + 1) + 7, SCENARIO[i].value,
                     1700000000u + (uint32_t)i);
        r.boot_id = boot;
        log_rec_seal(&r);
        CHECK(logstore_append(&store, &r) == 0);
    }
    CHECK(logstore_sync(&store) == 0);
    logstore_close(&store);

    CHECK(ui_read_log(d, UI_DEFAULT_MAX_RECORDS, &s) == 0);
    CHECK(s.error[0] == '\0');
    CHECK(s.segments == 3);
    CHECK(s.damaged == 0 && s.tail_bytes == 0);
    ok = s.n == N_SCENARIO;
    for (size_t i = 0; ok && i < N_SCENARIO; i++) {
        const ui_rec *r = &s.recs[i];
        ok = r->type == SCENARIO[i].type && r->seq == SCENARIO[i].seq && r->value == SCENARIO[i].value &&
             r->boot_id == 1 && r->mono_ns == 1000000000ull * (i + 1) + 7 && r->wall_s == 1700000000u + i;
    }
    CHECK(ok);
    ui_scan_free(&s);

    snprintf(state, sizeof state, "%s/boot.state", d);
    CHECK(ui_read_boot_state(state, &counter, uuid));
    CHECK(counter == 1 && strcmp(uuid, FK_BOOT_UUID) == 0);
    fk_rmtree(d);
}

int main(void)
{
    RUN(test_bitwise_crc32_is_logd_crc32);
    RUN(test_fields_decode_at_logrec_offsets);
    RUN(test_segments_read_in_index_order_oldest_first);
    RUN(test_damaged_records_are_counted_not_returned);
    RUN(test_torn_tail_of_newest_segment_is_ignored_and_reported);
    RUN(test_read_is_bounded_to_the_newest_records);
    RUN(test_empty_and_missing_directories);
    RUN(test_never_opens_for_writing);
    RUN(test_boot_state_reads_counter_and_uuid);
    RUN(test_boot_state_damaged_or_missing_is_false);
    RUN(test_type_names_are_the_stored_types);
    RUN(test_reads_the_log_logd_code_wrote);
    if (check_failures) {
        fprintf(stderr, "ui_log: %d check(s) failed\n", check_failures);
        return 1;
    }
    return 0;
}
