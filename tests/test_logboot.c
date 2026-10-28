#include <stdint.h>
#include <string.h>

#include "../src/log/logboot.h"
#include "../src/log/logstore.h"
#include "testutil.h"

static char dir[64];
static char uuid_path[128];
static char state_path[128];

static void setup(const char *uuid)
{
    tmpdir_make(dir);
    snprintf(uuid_path, sizeof uuid_path, "%s/fake_boot_id", dir);
    snprintf(state_path, sizeof state_path, "%s/boot.state", dir);
    write_file(uuid_path, uuid, strlen(uuid));
}

static void set_uuid(const char *uuid)
{
    write_file(uuid_path, uuid, strlen(uuid));
}

static void test_first_boot_is_one(void)
{
    setup("aaaa-1\n");
    uint32_t c = 0;
    CHECK(logboot_get(dir, uuid_path, 0, NULL, &c) == 0);
    CHECK(c == 1);
    CHECK(file_size(state_path) > 0);
    tmpdir_remove(dir);
}

static void test_same_boot_keeps_counter_and_state_file(void)
{
    setup("aaaa-1\n");
    uint32_t c = 0;
    CHECK(logboot_get(dir, uuid_path, 0, NULL, &c) == 0 && c == 1);
    size_t n1, n2;
    unsigned char *before = read_file(state_path, &n1);
    CHECK(logboot_get(dir, uuid_path, 0, NULL, &c) == 0 && c == 1);
    unsigned char *after = read_file(state_path, &n2);
    CHECK(n1 == n2 && memcmp(before, after, n1) == 0);
    free(before);
    free(after);
    tmpdir_remove(dir);
}

static void test_new_boot_increments(void)
{
    setup("aaaa-1\n");
    uint32_t c = 0;
    CHECK(logboot_get(dir, uuid_path, 0, NULL, &c) == 0 && c == 1);
    set_uuid("bbbb-2\n");
    CHECK(logboot_get(dir, uuid_path, 0, NULL, &c) == 0 && c == 2);
    set_uuid("cccc-3\n");
    CHECK(logboot_get(dir, uuid_path, 0, NULL, &c) == 0 && c == 3);
    CHECK(logboot_get(dir, uuid_path, 0, NULL, &c) == 0 && c == 3);
    tmpdir_remove(dir);
}

static void test_scan_maximum_wins_when_state_is_missing(void)
{
    setup("aaaa-1\n");
    uint32_t c = 0;
    CHECK(logboot_get(dir, uuid_path, 9, NULL, &c) == 0 && c == 10);
    tmpdir_remove(dir);
}

static void test_scan_maximum_wins_over_saved_counter(void)
{
    setup("aaaa-1\n");
    uint32_t c = 0;
    CHECK(logboot_get(dir, uuid_path, 0, NULL, &c) == 0 && c == 1);
    set_uuid("bbbb-2\n");
    CHECK(logboot_get(dir, uuid_path, 7, NULL, &c) == 0 && c == 8);
    tmpdir_remove(dir);
}

static void test_saved_counter_wins_over_lower_scan(void)
{
    setup("aaaa-1\n");
    uint32_t c = 0;
    for (int i = 0; i < 5; i++) {
        char u[32];
        snprintf(u, sizeof u, "uuid-%d\n", i);
        set_uuid(u);
        CHECK(logboot_get(dir, uuid_path, 0, NULL, &c) == 0);
    }
    CHECK(c == 5);
    set_uuid("uuid-new\n");
    CHECK(logboot_get(dir, uuid_path, 2, NULL, &c) == 0 && c == 6);
    tmpdir_remove(dir);
}

static void test_corrupt_state_falls_back_to_scan(void)
{
    setup("aaaa-1\n");
    uint32_t c = 0;
    CHECK(logboot_get(dir, uuid_path, 0, NULL, &c) == 0 && c == 1);
    size_t n;
    unsigned char *b = read_file(state_path, &n);
    b[5] ^= 0x01; /* inside the counter */
    write_file(state_path, b, n);
    free(b);
    CHECK(logboot_get(dir, uuid_path, 4, NULL, &c) == 0 && c == 5);
    tmpdir_remove(dir);
}

static void test_truncated_state_falls_back_to_scan(void)
{
    setup("aaaa-1\n");
    uint32_t c = 0;
    CHECK(logboot_get(dir, uuid_path, 0, NULL, &c) == 0 && c == 1);
    CHECK(truncate(state_path, 10) == 0);
    CHECK(logboot_get(dir, uuid_path, 3, NULL, &c) == 0 && c == 4);
    tmpdir_remove(dir);
}

static void test_stale_tmp_file_is_overwritten(void)
{
    setup("aaaa-1\n");
    char tmp[128];
    snprintf(tmp, sizeof tmp, "%s/boot.state.tmp", dir);
    write_file(tmp, "garbage", 7);
    uint32_t c = 0;
    CHECK(logboot_get(dir, uuid_path, 0, NULL, &c) == 0 && c == 1);
    CHECK(file_size(tmp) < 0); /* renamed into place */
    tmpdir_remove(dir);
}

static int sync_fails(int fd)
{
    (void)fd;
    return -1;
}

static void test_sync_failure_leaves_old_state_intact(void)
{
    setup("aaaa-1\n");
    uint32_t c = 0;
    CHECK(logboot_get(dir, uuid_path, 0, NULL, &c) == 0 && c == 1);
    size_t n1;
    unsigned char *before = read_file(state_path, &n1);

    set_uuid("bbbb-2\n");
    CHECK(logboot_get(dir, uuid_path, 0, sync_fails, &c) == LOGSTORE_ERR_SYNC);

    size_t n2;
    unsigned char *after = read_file(state_path, &n2);
    CHECK(n1 == n2 && memcmp(before, after, n1) == 0);
    free(before);
    free(after);
    CHECK(logboot_get(dir, uuid_path, 0, NULL, &c) == 0 && c == 2);
    tmpdir_remove(dir);
}

static void test_missing_or_empty_uuid_is_an_error(void)
{
    setup("");
    uint32_t c = 0;
    CHECK(logboot_get(dir, uuid_path, 0, NULL, &c) == LOGSTORE_ERR_IO);
    unlink(uuid_path);
    CHECK(logboot_get(dir, uuid_path, 0, NULL, &c) == LOGSTORE_ERR_IO);
    CHECK(file_size(state_path) < 0);
    tmpdir_remove(dir);
}

int main(void)
{
    test_first_boot_is_one();
    test_same_boot_keeps_counter_and_state_file();
    test_new_boot_increments();
    test_scan_maximum_wins_when_state_is_missing();
    test_scan_maximum_wins_over_saved_counter();
    test_saved_counter_wins_over_lower_scan();
    test_corrupt_state_falls_back_to_scan();
    test_truncated_state_falls_back_to_scan();
    test_stale_tmp_file_is_overwritten();
    test_sync_failure_leaves_old_state_intact();
    test_missing_or_empty_uuid_is_an_error();

    if (failures) {
        fprintf(stderr, "%d check(s) failed\n", failures);
        return 1;
    }
    puts("all logboot tests passed");
    return 0;
}
