#ifndef LOGBOOT_H
#define LOGBOOT_H

#include <stdint.h>

/*
 * Boot counter for log records. The Pi has no RTC, so CLOCK_MONOTONIC restarts
 * every boot; (boot counter, mono_ns) is what makes a timestamp meaningful.
 *
 * State lives in <dir>/boot.state: the counter plus the kernel's boot UUID.
 * Same UUID as last time means logd restarted within one boot (counter kept);
 * a different UUID means a new boot (counter + 1). The new state is durable
 * (write-temp, sync, rename, sync dir) before this returns, so no record is
 * ever stamped with a counter that could be lost.
 */

#define LOGBOOT_UUID_PATH "/proc/sys/kernel/random/boot_id"

/*
 * scan_max_boot: highest boot_id the log scan saw; guards against a missing or
 * corrupt state file. sync_fn NULL = default. Returns 0, LOGSTORE_ERR_IO or
 * LOGSTORE_ERR_SYNC.
 */
int logboot_get(const char *dir, const char *uuid_path, uint32_t scan_max_boot,
                int (*sync_fn)(int fd), uint32_t *counter);

#endif
