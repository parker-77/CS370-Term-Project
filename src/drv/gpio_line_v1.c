/* libgpiod v1 backend (Raspberry Pi OS Bookworm, libgpiod 1.6). */
#include "gpio_line.h"

#include <errno.h>
#include <stdlib.h>

#include <gpiod.h>

#define EVENT_BUF_LEN 16

/* In v1 a line belongs to its chip handle, so both stay open while requested. */
struct gpio_in {
	struct gpiod_chip *chip;
	struct gpiod_line *line;
};

struct gpio_out {
	struct gpiod_chip *chip;
	struct gpiod_line *line;
};

static int bias_flags(enum gpio_bias bias)
{
	switch (bias) {
	case GPIO_BIAS_PULL_UP:
		return GPIOD_LINE_REQUEST_FLAG_BIAS_PULL_UP;
	case GPIO_BIAS_PULL_DOWN:
		return GPIOD_LINE_REQUEST_FLAG_BIAS_PULL_DOWN;
	case GPIO_BIAS_AS_IS:
		break;
	}
	return 0;
}

static int open_line(const char *chip_path, unsigned int offset,
		     struct gpiod_chip **chip, struct gpiod_line **line)
{
	*chip = gpiod_chip_open(chip_path);
	if (!*chip)
		return -1;
	*line = gpiod_chip_get_line(*chip, offset);
	return *line ? 0 : -1;
}

struct gpio_in *gpio_in_open(const char *chip, unsigned int offset,
			     bool active_low, enum gpio_bias bias,
			     enum gpio_edges edges, const char *consumer)
{
	struct gpio_in *in;
	int flags, rc, err;

	in = calloc(1, sizeof(*in));
	if (!in)
		return NULL;
	if (open_line(chip, offset, &in->chip, &in->line) < 0)
		goto fail;
	flags = bias_flags(bias);
	if (active_low)
		flags |= GPIOD_LINE_REQUEST_FLAG_ACTIVE_LOW;
	switch (edges) {
	case GPIO_EDGES_BOTH:
		rc = gpiod_line_request_both_edges_events_flags(in->line, consumer, flags);
		break;
	case GPIO_EDGES_FALLING:
		rc = gpiod_line_request_falling_edge_events_flags(in->line, consumer, flags);
		break;
	case GPIO_EDGES_NONE:
	default:
		rc = gpiod_line_request_input_flags(in->line, consumer, flags);
		break;
	}
	if (rc < 0)
		goto fail;
	return in;
fail:
	err = errno;
	gpio_in_close(in);
	errno = err;
	return NULL;
}

int gpio_in_fd(const struct gpio_in *in)
{
	return gpiod_line_event_get_fd(in->line);
}

int gpio_in_get(struct gpio_in *in)
{
	return gpiod_line_get_value(in->line);
}

int gpio_in_read_edges(struct gpio_in *in, struct gpio_edge *out, size_t max)
{
	struct gpiod_line_event ev[EVENT_BUF_LEN];
	int n;

	if (max > EVENT_BUF_LEN)
		max = EVENT_BUF_LEN;
	n = gpiod_line_event_read_multiple(in->line, ev, (unsigned int)max);
	if (n < 0)
		return -1;
	/* Kernel 5.7+ stamps v1 line events with CLOCK_MONOTONIC. */
	for (int i = 0; i < n; i++) {
		out[i].active = ev[i].event_type == GPIOD_LINE_EVENT_RISING_EDGE;
		out[i].ts_ns = (int64_t)ev[i].ts.tv_sec * 1000000000 + ev[i].ts.tv_nsec;
	}
	return n;
}

/* v1 events carry no sequence numbers, so overflows can't be seen. */
uint64_t gpio_in_lost(const struct gpio_in *in)
{
	(void)in;
	return 0;
}

void gpio_in_close(struct gpio_in *in)
{
	if (!in)
		return;
	/* Closing the chip also releases its requested lines. */
	if (in->chip)
		gpiod_chip_close(in->chip);
	free(in);
}

struct gpio_out *gpio_out_open(const char *chip, unsigned int offset,
			       int initial, const char *consumer)
{
	struct gpio_out *out;
	int err;

	out = calloc(1, sizeof(*out));
	if (!out)
		return NULL;
	if (open_line(chip, offset, &out->chip, &out->line) < 0)
		goto fail;
	if (gpiod_line_request_output(out->line, consumer, initial) < 0)
		goto fail;
	return out;
fail:
	err = errno;
	gpio_out_close(out);
	errno = err;
	return NULL;
}

int gpio_out_set(struct gpio_out *out, int value)
{
	return gpiod_line_set_value(out->line, value);
}

void gpio_out_close(struct gpio_out *out)
{
	if (!out)
		return;
	if (out->chip)
		gpiod_chip_close(out->chip);
	free(out);
}
