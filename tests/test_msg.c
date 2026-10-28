#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "../src/ipc/msg.h"

static int failures;

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, \
                    #cond);                                                  \
            failures++;                                                      \
        }                                                                    \
    } while (0)

static sensor_msg make(sm_type t, int32_t value)
{
    sensor_msg m;
    sm_init(&m, t, 7, 123456789ULL, value);
    sm_seal(&m);
    return m;
}

static bool made_valid(sm_type t, int32_t value)
{
    sensor_msg m = make(t, value);
    return sm_valid(&m);
}

static void test_sealed_messages_are_valid(void)
{
    CHECK(made_valid(SM_HELLO, SM_SRC_PIRD));
    CHECK(made_valid(SM_HELLO, SM_SRC_SCALED));
    CHECK(made_valid(SM_DEPOSIT, 85));
    CHECK(made_valid(SM_WEIGHT_DELTA, -450));
    CHECK(made_valid(SM_SENSOR_FAULT, 3));
    CHECK(made_valid(SM_SENSOR_OK, 0));
}

static void test_every_single_bit_flip_is_detected(void)
{
    sensor_msg good = make(SM_WEIGHT_DELTA, -450);
    for (size_t bit = 0; bit < sizeof good * 8; bit++) {
        sensor_msg m = good;
        ((unsigned char *)&m)[bit / 8] ^= (unsigned char)(1u << (bit % 8));
        CHECK(!sm_valid(&m));
    }
}

static void test_bad_fields_rejected_even_when_resealed(void)
{
    sensor_msg m = make(SM_DEPOSIT, 85);
    m.version++;
    sm_seal(&m);
    CHECK(!sm_valid(&m));

    m = make(SM_DEPOSIT, 85);
    m.type = 0;
    sm_seal(&m);
    CHECK(!sm_valid(&m));
    m.type = SM_SENSOR_OK + 1;
    sm_seal(&m);
    CHECK(!sm_valid(&m));

    m = make(SM_DEPOSIT, 85);
    m.reserved[1] = 1;
    sm_seal(&m);
    CHECK(!sm_valid(&m));

    CHECK(!made_valid(SM_HELLO, SM_SRC_COUNT)); /* unknown sensor */
    CHECK(!made_valid(SM_HELLO, -1));
}

static void test_zero_and_garbage_are_invalid(void)
{
    sensor_msg m;
    memset(&m, 0, sizeof m);
    CHECK(!sm_valid(&m));
    memset(&m, 0xA5, sizeof m);
    CHECK(!sm_valid(&m));
}

int main(void)
{
    test_sealed_messages_are_valid();
    test_every_single_bit_flip_is_detected();
    test_bad_fields_rejected_even_when_resealed();
    test_zero_and_garbage_are_invalid();

    if (failures) {
        fprintf(stderr, "%d check(s) failed\n", failures);
        return 1;
    }
    puts("all msg tests passed");
    return 0;
}
