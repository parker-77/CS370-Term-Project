/*
 * HX711 load-cell ADC, bit-banged through libgpiod. DOUT falls when a
 * conversion is ready; the reading is then clocked out on PD_SCK. Any
 * PD_SCK pulse high for more than 60 us powers the chip down, so each
 * pulse is timed and a sample with a slow pulse is discarded.
 */
#ifndef HX711_H
#define HX711_H

#include <stdint.h>

#include "gpio_line.h"

struct hx711 {
	struct gpio_in *dout;
	struct gpio_out *sck;
	uint32_t max_high_ns; /* longest PD_SCK high time in the last read */
};

enum hx711_status {
	HX711_OK,
	HX711_OVERRUN,   /* a PD_SCK pulse stayed high too long; sample discarded */
	HX711_SATURATED, /* ADC at full scale: overload or a broken bridge wire */
	HX711_ERR,       /* a GPIO call failed; errno set */
};

int hx711_open(struct hx711 *hx, const char *chip, unsigned int dout,
	       unsigned int sck, const char *consumer);
/* Pollable: readable after a data-ready (falling) edge on DOUT. */
int hx711_fd(const struct hx711 *hx);
/* Discards queued DOUT edges. 0, or -1 on error. */
int hx711_drain(struct hx711 *hx);
/* 1 if a conversion is waiting (DOUT low), 0 if not, -1 on error. */
int hx711_is_ready(struct hx711 *hx);
/*
 * Clocks out one 24-bit reading and selects channel A, gain 128, for the
 * next. *raw is set for OK, OVERRUN and SATURATED; only OK is trustworthy.
 */
enum hx711_status hx711_read(struct hx711 *hx, int32_t *raw);
void hx711_close(struct hx711 *hx);

#endif
