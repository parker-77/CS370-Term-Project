#ifndef MSG_H
#define MSG_H

#include <stdbool.h>
#include <stdint.h>

/*
 * DRAFT, needs Jordan's review before pird/scaled depend on it.
 *
 * The message a sensor process (pird, scaled) sends to logicd over its
 * SOCK_SEQPACKET connection. One datagram is one message, so there is no
 * framing. Host byte order: sender and receiver are on the same machine.
 *
 * Protocol:
 *   1. connect, send SM_HELLO (value = which sensor, see sm_source)
 *   2. as soon as the sensor has checked itself (pird: line requested and the
 *      beam idle; scaled: first good HX711 sample), send SM_SENSOR_OK. Until
 *      then logicd treats the sensor as in doubt. This is required: both
 *      sensors are event-driven and may have nothing to report for hours.
 *   3. send readings, each with seq one higher than the last (any starting value)
 *   4. on an unplugged or failing sensor send SM_SENSOR_FAULT, then SM_SENSOR_OK
 *      when readings are trustworthy again; or just exit non-zero
 * A dropped connection is treated as a fault. logicd never treats a sensor
 * fault as theft: a take in the window of a sensor in doubt ends UNKNOWN.
 *
 * mono_ns is the CLOCK_MONOTONIC timestamp of the physical event (the GPIO
 * edge time from the kernel), not the time the message was sent.
 */

#define SM_MAGIC   0x5B0Cu
#define SM_VERSION 1u

typedef enum {
    SM_HELLO        = 1, /* value = sm_source; seq 0 */
    SM_DEPOSIT      = 2, /* value = how long the beam was broken, ms */
    SM_WEIGHT_DELTA = 3, /* value = grams, negative when weight left the shelf */
    SM_SENSOR_FAULT = 4, /* value = reason (sensor-defined, logged as is) */
    SM_SENSOR_OK    = 5, /* value = 0 */
} sm_type;

typedef enum {
    SM_SRC_PIRD   = 0, /* deposit sensor */
    SM_SRC_SCALED = 1, /* shelf scale */
    SM_SRC_COUNT  = 2,
} sm_source;

typedef struct {
    uint16_t magic;
    uint8_t  version;
    uint8_t  type;
    uint32_t seq;
    uint64_t mono_ns;
    int32_t  value;
    uint32_t reserved[2]; /* zero */
    uint32_t crc32;       /* over every byte before it */
} sensor_msg;

_Static_assert(sizeof(sensor_msg) == 32, "sensor_msg must be exactly 32 bytes");

/* Fills magic and version, zeroes the rest. */
void sm_init(sensor_msg *m, sm_type type, uint32_t seq, uint64_t mono_ns, int32_t value);

/* Computes the CRC. Call after the last field change. */
void sm_seal(sensor_msg *m);

/* True if magic, version, type, reserved bytes and CRC are all good. */
bool sm_valid(const sensor_msg *m);

#endif
