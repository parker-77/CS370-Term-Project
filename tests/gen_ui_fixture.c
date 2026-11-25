/*
 * gen_ui_fixture: writes a small event log with the real logd code (logrec.c,
 * logstore.c, logboot.c) for `make ui-crosscheck`, so the Python reader in ui/
 * is checked against the C record format instead of against itself. It also
 * writes constants.txt, the C values of every constant ui/ mirrors.
 * Synthetic data, for tests only.
 *
 *   gen_ui_fixture DIR      (DIR must not exist yet)
 *
 * Keep SCENARIO in step with ui/tests/test_crosscheck.py.
 */
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

#include "../src/ipc/msg.h"
#include "../src/log/logboot.h"
#include "../src/log/logrec.h"
#include "../src/log/logstore.h"
#include "../src/sensors/sensord_common.h"
#include "../src/sup/child.h"
#include "logicd_config.h"

#define FAKE_UUID "6a1b2c3d-0000-4000-8000-00000000c370"

static const struct {
    log_type type;
    uint32_t seq; /* 0 = a logd marker */
    int32_t  value;
} SCENARIO[] = {
    { LOG_T_SENSOR_OK,    1,  SM_SRC_PIRD },
    { LOG_T_SENSOR_OK,    2,  SM_SRC_SCALED },
    { LOG_T_DEPOSIT,      3,  0 },
    { LOG_T_WEIGHT_DELTA, 4,  -450 },
    { LOG_T_PAID,         5,  450 },
    { LOG_T_WEIGHT_DELTA, 6,  -300 },
    { LOG_T_UNPAID,       7,  300 },
    { LOG_T_GAP,          0,  2 },
    { LOG_T_SENSOR_FAULT, 10, BQ_FAULT_SCALE_NO_DATA },
    { LOG_T_SENSOR_FAULT, 11, LOGICD_FAULT_DISCONNECT },
    { LOG_T_DONATION,     12, 0 },
    { LOG_T_UNKNOWN,      13, 200 },
    { LOG_T_SHUTDOWN,     0,  0 },
};

static int write_constants(const char *path)
{
    FILE *f = fopen(path, "w");
    int ok;

    if (!f)
        return -1;
    ok = fprintf(f,
                 "LOG_MAGIC %u\nLOG_VERSION %u\nRECORD_SIZE %u\n"
                 "DEPOSIT %d\nWEIGHT_DELTA %d\nSENSOR_FAULT %d\nSENSOR_OK %d\n"
                 "PAID %d\nUNPAID %d\nUNKNOWN %d\nDONATION %d\n"
                 "GAP %d\nRECOVERY %d\nSHUTDOWN %d\n"
                 "SRC_PIRD %d\nSRC_SCALED %d\n"
                 "FAULT_DISCONNECT %d\nFAULT_PIR_STUCK %d\nFAULT_SCALE_NO_DATA %d\n"
                 "CH_COUNT %d\n",
                 (unsigned)LOG_MAGIC, (unsigned)LOG_VERSION, (unsigned)sizeof(log_record),
                 (int)LOG_T_DEPOSIT, (int)LOG_T_WEIGHT_DELTA, (int)LOG_T_SENSOR_FAULT,
                 (int)LOG_T_SENSOR_OK, (int)LOG_T_PAID, (int)LOG_T_UNPAID, (int)LOG_T_UNKNOWN,
                 (int)LOG_T_DONATION, (int)LOG_T_GAP, (int)LOG_T_RECOVERY, (int)LOG_T_SHUTDOWN,
                 (int)SM_SRC_PIRD, (int)SM_SRC_SCALED,
                 (int)LOGICD_FAULT_DISCONNECT, (int)BQ_FAULT_PIR_STUCK,
                 (int)BQ_FAULT_SCALE_NO_DATA, (int)CH_COUNT) > 0;
    if (fclose(f) != 0)
        ok = 0;
    return ok ? 0 : -1;
}

static int write_text(const char *path, const char *text)
{
    FILE *f = fopen(path, "w");
    int ok;

    if (!f)
        return -1;
    ok = fputs(text, f) >= 0;
    if (fclose(f) != 0)
        ok = 0;
    return ok ? 0 : -1;
}

int main(int argc, char **argv)
{
    char uuid_path[512], const_path[512];
    logstore store;
    logstore_cfg cfg;
    uint32_t boot = 0;
    size_t i;
    int rc = 1;

    if (argc != 2) {
        fprintf(stderr, "usage: %s DIR\n", argv[0]);
        return 3;
    }
    if (snprintf(uuid_path, sizeof uuid_path, "%s/fake_boot_id", argv[1]) >= (int)sizeof uuid_path ||
        snprintf(const_path, sizeof const_path, "%s/constants.txt", argv[1]) >= (int)sizeof const_path) {
        fprintf(stderr, "path too long\n");
        return 3;
    }
    if (mkdir(argv[1], 0755) != 0) {
        fprintf(stderr, "mkdir %s: %s\n", argv[1], strerror(errno));
        return 1;
    }
    /* logboot reads the kernel's boot id from a file: give it a fixed one */
    if (write_text(uuid_path, FAKE_UUID "\n") != 0) {
        fprintf(stderr, "write %s: %s\n", uuid_path, strerror(errno));
        return 1;
    }

    memset(&cfg, 0, sizeof cfg);
    cfg.dir = argv[1];
    cfg.segment_bytes = 5 * sizeof(log_record); /* tiny segments: the reader must cross files */
    cfg.max_total_bytes = 1024 * 1024;
    if (logstore_open(&store, &cfg) != 0) {
        fprintf(stderr, "logstore_open %s: %s\n", argv[1], strerror(errno));
        return 1;
    }
    if (logboot_get(argv[1], uuid_path, store.scan.max_boot_id, NULL, &boot) != 0) {
        fprintf(stderr, "logboot_get: %s\n", strerror(errno));
        goto out;
    }
    for (i = 0; i < sizeof SCENARIO / sizeof SCENARIO[0]; i++) {
        log_record r;

        /* distinct mono_ns and wall_s per record, so a field mix-up shows */
        log_rec_init(&r, SCENARIO[i].type, SCENARIO[i].seq, 1000000000ull * (i + 1) + 7,
                     SCENARIO[i].value, 1700000000u + (uint32_t)i);
        r.boot_id = boot;
        log_rec_seal(&r);
        if (logstore_append(&store, &r) != 0) {
            fprintf(stderr, "logstore_append: %s\n", strerror(errno));
            goto out;
        }
    }
    if (logstore_sync(&store) != 0) {
        fprintf(stderr, "logstore_sync: %s\n", strerror(errno));
        goto out;
    }
    if (write_constants(const_path) != 0) {
        fprintf(stderr, "write %s: %s\n", const_path, strerror(errno));
        goto out;
    }
    rc = 0;
out:
    logstore_close(&store);
    return rc;
}
