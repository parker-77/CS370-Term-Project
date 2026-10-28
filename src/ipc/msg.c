#include "msg.h"

#include <stddef.h>
#include <string.h>

#include "../log/logrec.h"

void sm_init(sensor_msg *m, sm_type type, uint32_t seq, uint64_t mono_ns, int32_t value)
{
    memset(m, 0, sizeof *m);
    m->magic = SM_MAGIC;
    m->version = SM_VERSION;
    m->type = (uint8_t)type;
    m->seq = seq;
    m->mono_ns = mono_ns;
    m->value = value;
}

void sm_seal(sensor_msg *m)
{
    m->crc32 = log_crc32(m, offsetof(sensor_msg, crc32));
}

bool sm_valid(const sensor_msg *m)
{
    if (m->magic != SM_MAGIC || m->version != SM_VERSION)
        return false;
    if (m->type < SM_HELLO || m->type > SM_SENSOR_OK)
        return false;
    if (m->reserved[0] != 0 || m->reserved[1] != 0)
        return false;
    if (m->type == SM_HELLO && (m->value < 0 || m->value >= SM_SRC_COUNT))
        return false;
    return m->crc32 == log_crc32(m, offsetof(sensor_msg, crc32));
}
