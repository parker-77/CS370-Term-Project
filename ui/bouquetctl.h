#ifndef BOUQUETCTL_H
#define BOUQUETCTL_H

#include <stdio.h>

#include "uisys.h"

enum {
    BQCTL_EXIT_OK       = 0, /* status: core up, every supervised daemon up, both sensors OK */
    BQCTL_EXIT_DEGRADED = 1, /* status: degraded or unknown */
    BQCTL_EXIT_CORE_DOWN = 2,
    BQCTL_EXIT_USAGE    = 3, /* the daemons use 3 too */
    BQCTL_EXIT_NO_LOG   = 4, /* the event log could not be read (events, health) */
    BQCTL_EXIT_CONTROL  = 5, /* start/stop/restart, tare/calibrate: systemd refused or failed,
                                or the sensor is still held by another process */
    BQCTL_EXIT_TOOL     = 6, /* tare/calibrate: the tool failed or was aborted, nothing saved */
};

/* bouquetctl's main, with the machine and streams injectable (m NULL = the real Pi). */
int bouquetctl_main(int argc, char **argv, ui_machine *m, FILE *out, FILE *err);

#endif
