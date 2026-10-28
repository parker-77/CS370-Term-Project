#include <stdio.h>
#include <string.h>

#include "../src/log/logrec.h"

static int failures;

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, \
                    #cond);                                                  \
            failures++;                                                      \
        }                                                                    \
    } while (0)

static log_record sample(log_type type)
{
    log_record r;
    log_rec_init(&r, type, 7, 123456789ULL, -450, 1700000000u);
    r.boot_id = 3;
    log_rec_seal(&r);
    return r;
}

static void test_crc32_known_vectors(void)
{
    CHECK(log_crc32("123456789", 9) == 0xCBF43926u);
    CHECK(log_crc32("", 0) == 0u);
    CHECK(log_crc32("a", 1) == 0xE8B7BE43u);
}

static void test_record_size_and_layout(void)
{
    CHECK(sizeof(log_record) == 32);
    CHECK(LOG_SEGMENT_BYTES % sizeof(log_record) == 0);
}

static void test_sealed_record_is_valid(void)
{
    log_record r = sample(LOG_T_WEIGHT_DELTA);
    CHECK(log_rec_valid(&r));
    CHECK(r.seq == 7 && r.value == -450 && r.boot_id == 3);
}

static void test_every_single_bit_flip_is_detected(void)
{
    log_record good = sample(LOG_T_PAID);
    for (size_t bit = 0; bit < sizeof good * 8; bit++) {
        log_record r = good;
        ((unsigned char *)&r)[bit / 8] ^= (unsigned char)(1u << (bit % 8));
        CHECK(!log_rec_valid(&r));
    }
}

static void test_zeroed_slot_is_invalid(void)
{
    log_record r;
    memset(&r, 0, sizeof r);
    CHECK(!log_rec_valid(&r));
}

static void test_bad_header_fields_rejected_even_when_resealed(void)
{
    log_record r = sample(LOG_T_DEPOSIT);
    r.magic ^= 1;
    log_rec_seal(&r);
    CHECK(!log_rec_valid(&r));

    r = sample(LOG_T_DEPOSIT);
    r.version = LOG_VERSION + 1;
    log_rec_seal(&r);
    CHECK(!log_rec_valid(&r));

    r = sample(LOG_T_DEPOSIT);
    r.type = 0x7F;
    log_rec_seal(&r);
    CHECK(!log_rec_valid(&r));
}

static void test_type_classification(void)
{
    CHECK(log_type_is_decision(LOG_T_PAID));
    CHECK(log_type_is_decision(LOG_T_UNPAID));
    CHECK(log_type_is_decision(LOG_T_UNKNOWN));
    CHECK(log_type_is_decision(LOG_T_DONATION));
    CHECK(!log_type_is_decision(LOG_T_DEPOSIT));
    CHECK(!log_type_is_decision(LOG_T_ACK));

    CHECK(log_type_is_client(LOG_T_HELLO));
    CHECK(log_type_is_client(LOG_T_DEPOSIT));
    CHECK(log_type_is_client(LOG_T_SENSOR_OK));
    CHECK(log_type_is_client(LOG_T_DONATION));
    /* logd-written and reply types must never be accepted from a client */
    CHECK(!log_type_is_client(LOG_T_GAP));
    CHECK(!log_type_is_client(LOG_T_RECOVERY));
    CHECK(!log_type_is_client(LOG_T_SHUTDOWN));
    CHECK(!log_type_is_client(LOG_T_HELLO_ACK));
    CHECK(!log_type_is_client(LOG_T_ACK));
    CHECK(!log_type_is_client(0));
}

static void test_stored_types(void)
{
    CHECK(log_type_is_stored(LOG_T_DEPOSIT));
    CHECK(log_type_is_stored(LOG_T_PAID));
    CHECK(log_type_is_stored(LOG_T_GAP));
    CHECK(log_type_is_stored(LOG_T_RECOVERY));
    CHECK(log_type_is_stored(LOG_T_SHUTDOWN));
    CHECK(!log_type_is_stored(LOG_T_HELLO));
    CHECK(!log_type_is_stored(LOG_T_HELLO_ACK));
    CHECK(!log_type_is_stored(LOG_T_ACK));
    CHECK(!log_type_is_stored(0));
}

static void test_reply_and_logd_types_are_valid_records(void)
{
    log_record r = sample(LOG_T_ACK);
    CHECK(log_rec_valid(&r));
    r = sample(LOG_T_SHUTDOWN);
    CHECK(log_rec_valid(&r));
}

int main(void)
{
    test_crc32_known_vectors();
    test_record_size_and_layout();
    test_sealed_record_is_valid();
    test_every_single_bit_flip_is_detected();
    test_zeroed_slot_is_invalid();
    test_bad_header_fields_rejected_even_when_resealed();
    test_type_classification();
    test_stored_types();
    test_reply_and_logd_types_are_valid_records();

    if (failures) {
        fprintf(stderr, "%d check(s) failed\n", failures);
        return 1;
    }
    puts("all logrec tests passed");
    return 0;
}
