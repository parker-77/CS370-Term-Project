#ifndef SENSOR_CONFIG_H
#define SENSOR_CONFIG_H

/*
 * Tunables for pird and scaled (src/sensors/). Override at build time with -D.
 * Pin assignments are in pins.h. Tare, grams per count and the smallest
 * reported weight change (half a bouquet) come from calibration.bin.
 */

/* Heartbeat to bouquetd, which declares a hang after SUP_HB_TIMEOUT_MS. */
#ifndef SENSOR_HEARTBEAT_MS
#define SENSOR_HEARTBEAT_MS 1000
#endif

/* Edges closer than this merge into one level change (failure row 7). */
#ifndef PIR_DEBOUNCE_MS
#define PIR_DEBOUNCE_MS 50
#endif

/*
 * PIR active this long = stuck line (row 5). A PIR holds its output for
 * seconds after any motion, so this stays well above the measured hold time
 * plus the longest plausible visit at the slot.
 */
#ifndef PIR_STUCK_MS
#define PIR_STUCK_MS 30000
#endif

/* pird --poll: sampling interval for the evaluation #4 comparison build. */
#ifndef PIR_POLL_DEFAULT_MS
#define PIR_POLL_DEFAULT_MS 10
#endif

/* Max spread of a steady reading, and how long it must hold (row 2). */
#ifndef SCALE_STEADY_BAND_G
#define SCALE_STEADY_BAND_G 20
#endif
#ifndef SCALE_STEADY_MS
#define SCALE_STEADY_MS 2000
#endif

/* Idle drift at least this big, after this long without a change, is re-zeroed (row 3). */
#ifndef SCALE_DRIFT_MIN_G
#define SCALE_DRIFT_MIN_G 5
#endif
#ifndef SCALE_DRIFT_IDLE_MS
#define SCALE_DRIFT_IDLE_MS (30 * 60 * 1000)
#endif

/* No valid HX711 sample this long (3 x 500 ms) is a sensor fault (row 1). */
#ifndef SCALE_NO_DATA_MS
#define SCALE_NO_DATA_MS 1500
#endif

/* Check DOUT at least this often, even if a data-ready edge was missed. */
#ifndef SCALE_READY_POLL_MS
#define SCALE_READY_POLL_MS 200
#endif

/* SCHED_FIFO priority, keeps HX711 clock pulses short. */
#ifndef SCALED_RT_PRIORITY
#define SCALED_RT_PRIORITY 10
#endif

/* Readings averaged per calibration step. */
#ifndef SCALE_CAL_SAMPLES
#define SCALE_CAL_SAMPLES 20
#endif

/* calibration.bin and scale_baseline.bin; matches bouquetd's --datadir default. */
#ifndef SCALED_STATE_DIR
#define SCALED_STATE_DIR "/var/lib/bouquet"
#endif

/* pir_calibration.bin, next to scaled's files. */
#ifndef PIRD_STATE_DIR
#define PIRD_STATE_DIR SCALED_STATE_DIR
#endif

#endif
