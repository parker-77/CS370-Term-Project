/*
 * Hardware wiring for the bouquet box. Pin assignments live here and
 * nowhere else, so a change to the physical build is a one-file edit.
 */
#ifndef BQ_PINS_H
#define BQ_PINS_H

/*
 * GPIO character device for the 40-pin header: gpiochip0 on a Pi 1-4.
 * On a Pi 5 confirm with `gpiodetect` (some kernels expose it as gpiochip4).
 */
#define PINS_GPIOCHIP "/dev/gpiochip0"

/* Line offsets below are BCM GPIO numbers, not physical header pin numbers. */

/*
 * PIR inside the deposit box: an S-V-G module on one 3-pin plug at physical
 * pins 15-17-19. S = GPIO22 (pin 15), V = 3.3 V (pin 17), G = GPIO10
 * (pin 19). GPIO10 is the sensor's ground: it must be driven low from boot by
 * `gpio=10=op,dl` in /boot/firmware/config.txt. Without it the PIR goes quiet.
 */
#define PINS_PIR_LINE       22u
/* 1 if the PIR output is low while it sees motion (HC-SR501/AM312 are active high). */
#define PINS_PIR_ACTIVE_LOW 0

/*
 * HX711 under the produce shelf: VCC = 3.3 V (pin 1), GND = pin 6,
 * DT/DOUT = GPIO5 (pin 29), SCK/PD_SCK = GPIO6 (pin 31). Powered from 3.3 V so
 * DOUT never drives the Pi's 3.3 V-only GPIO above 3.3 V.
 */
#define PINS_HX711_DOUT     5u
#define PINS_HX711_SCK      6u
/*
 * Bench only (make pollbench, evaluation #4), never used by the box: GPIO27
 * (pin 13) drives the PIR input through a jumper from pin 13 to pin 15. The
 * PIR's plug must be out while it is fitted, or the two outputs fight.
 */
#define PINS_BENCH_STIM_LINE 27u

#endif
