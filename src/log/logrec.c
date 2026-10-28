#include "logrec.h"

#include <stddef.h>
#include <string.h>

/* CRC-32/IEEE (reflected, poly 0xEDB88320), one nibble at a time. */
uint32_t log_crc32(const void *data, size_t len)
{
    static const uint32_t tab[16] = {
        0x00000000u, 0x1DB71064u, 0x3B6E20C8u, 0x26D930ACu,
        0x76DC4190u, 0x6B6B51F4u, 0x4DB26158u, 0x5005713Cu,
        0xEDB88320u, 0xF00F9344u, 0xD6D6A3E8u, 0xCB61B38Cu,
        0x9B64C2B0u, 0x86D3D2D4u, 0xA00AE278u, 0xBDBDF21Cu,
    };
    const uint8_t *p = data;
    uint32_t crc = 0xFFFFFFFFu;

    for (size_t i = 0; i < len; i++) {
        crc ^= p[i];
        crc = (crc >> 4) ^ tab[crc & 0x0F];
        crc = (crc >> 4) ^ tab[crc & 0x0F];
    }
    return ~crc;
}

void log_rec_init(log_record *r, log_type type, uint32_t seq, uint64_t mono_ns,
                  int32_t value, uint32_t wall_s)
{
    memset(r, 0, sizeof *r);
    r->magic = LOG_MAGIC;
    r->version = LOG_VERSION;
    r->type = (uint8_t)type;
    r->seq = seq;
    r->mono_ns = mono_ns;
    r->value = value;
    r->wall_s = wall_s;
}

void log_rec_seal(log_record *r)
{
    r->crc32 = log_crc32(r, offsetof(log_record, crc32));
}

bool log_type_is_decision(uint8_t type)
{
    return type >= LOG_T_PAID && type <= LOG_T_DONATION;
}

bool log_type_is_client(uint8_t type)
{
    return type == LOG_T_HELLO ||
           (type >= LOG_T_DEPOSIT && type <= LOG_T_SENSOR_OK) ||
           log_type_is_decision(type);
}

bool log_type_is_stored(uint8_t type)
{
    return (log_type_is_client(type) && type != LOG_T_HELLO) ||
           (type >= LOG_T_GAP && type <= LOG_T_SHUTDOWN);
}

static bool type_known(uint8_t type)
{
    return log_type_is_client(type) ||
           (type >= LOG_T_GAP && type <= LOG_T_SHUTDOWN) ||
           type == LOG_T_HELLO_ACK || type == LOG_T_ACK;
}

bool log_rec_valid(const log_record *r)
{
    return r->magic == LOG_MAGIC && r->version == LOG_VERSION &&
           type_known(r->type) &&
           r->crc32 == log_crc32(r, offsetof(log_record, crc32));
}
