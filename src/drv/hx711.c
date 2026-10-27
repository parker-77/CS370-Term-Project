#include "hx711.h"

#include <errno.h>
#include <poll.h>
#include <stdbool.h>
#include <stdlib.h>
#include <time.h>

/* The datasheet limit is 60 us; keep a margin for clock-read jitter. */
#define HX711_MAX_HIGH_NS 50000
/* 24 data bits, then 1 pulse to select channel A, gain 128. */
#define HX711_DATA_BITS 24
#define HX711_PULSES    25
/* Bounds draining, so a noisy DOUT line can't trap us in the loop. */
#define HX711_DRAIN_ROUNDS 8

static int64_t now_ns(void)
{
	struct timespec ts;

	/* Only fails for a bad clock id or pointer, i.e. a bug. */
	if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
		abort();
	return (int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

int hx711_open(struct hx711 *hx, const char *chip, unsigned int dout,
	       unsigned int sck, const char *consumer)
{
	int err;

	hx->dout = NULL;
	hx->max_high_ns = 0;
	/* PD_SCK low keeps the chip powered, and resets it if a crash left it high. */
	hx->sck = gpio_out_open(chip, sck, 0, consumer);
	if (!hx->sck)
		goto fail;
	/* Pull-up: an unplugged HX711 reads "not ready" instead of floating into fake samples. */
	hx->dout = gpio_in_open(chip, dout, false, GPIO_BIAS_PULL_UP,
				GPIO_EDGES_FALLING, consumer);
	if (!hx->dout)
		goto fail;
	return 0;
fail:
	err = errno;
	hx711_close(hx);
	errno = err;
	return -1;
}

int hx711_fd(const struct hx711 *hx)
{
	return gpio_in_fd(hx->dout);
}

int hx711_drain(struct hx711 *hx)
{
	struct gpio_edge ev[16];
	struct pollfd pfd = { .fd = gpio_in_fd(hx->dout), .events = POLLIN };

	for (int round = 0; round < HX711_DRAIN_ROUNDS; round++) {
		int n = poll(&pfd, 1, 0);

		if (n < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		if (n == 0)
			return 0;
		if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
			errno = EIO;
			return -1;
		}
		if (gpio_in_read_edges(hx->dout, ev, sizeof(ev) / sizeof(ev[0])) < 0)
			return -1;
	}
	return 0;
}

int hx711_is_ready(struct hx711 *hx)
{
	int v = gpio_in_get(hx->dout);

	return v < 0 ? -1 : v == 0;
}

enum hx711_status hx711_read(struct hx711 *hx, int32_t *raw)
{
	uint32_t data = 0;
	int64_t max_high = 0;

	for (int i = 0; i < HX711_PULSES; i++) {
		int64_t t0 = now_ns(), high;
		int bit = 0;

		if (gpio_out_set(hx->sck, 1) < 0)
			return HX711_ERR;
		if (i < HX711_DATA_BITS)
			bit = gpio_in_get(hx->dout);
		if (gpio_out_set(hx->sck, 0) < 0 || bit < 0) {
			int err = errno;

			/* Best effort: leave PD_SCK low so the chip stays powered. */
			(void)gpio_out_set(hx->sck, 0);
			errno = err;
			return HX711_ERR;
		}
		/* Upper bound on the high time: includes the DOUT read. */
		high = now_ns() - t0;
		if (high > max_high)
			max_high = high;
		if (i < HX711_DATA_BITS)
			data = (data << 1) | (uint32_t)bit;
	}
	hx->max_high_ns = max_high > UINT32_MAX ? UINT32_MAX : (uint32_t)max_high;
	/* Clocking toggled DOUT; those edges are not data-ready signals. */
	if (hx711_drain(hx) < 0)
		return HX711_ERR;
	*raw = (data & 0x800000) ? (int32_t)data - 0x1000000 : (int32_t)data;
	if (max_high > HX711_MAX_HIGH_NS)
		return HX711_OVERRUN;
	if (data == 0x7FFFFF || data == 0x800000)
		return HX711_SATURATED;
	return HX711_OK;
}

void hx711_close(struct hx711 *hx)
{
	gpio_in_close(hx->dout);
	gpio_out_close(hx->sck);
	hx->dout = NULL;
	hx->sck = NULL;
}
