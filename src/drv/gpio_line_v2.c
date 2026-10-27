/* libgpiod v2 backend (Raspberry Pi OS Trixie, libgpiod 2.x). */
#include "gpio_line.h"

#include <errno.h>
#include <stdlib.h>

#include <gpiod.h>

#define EVENT_BUF_LEN 16

struct gpio_in {
	struct gpiod_line_request *req;
	struct gpiod_edge_event_buffer *buf; /* NULL without edge detection */
	unsigned int offset;
	unsigned long next_seqno;            /* 0 until the first event */
	uint64_t lost;
};

struct gpio_out {
	struct gpiod_line_request *req;
	unsigned int offset;
};

static enum gpiod_line_bias bias_v2(enum gpio_bias bias)
{
	switch (bias) {
	case GPIO_BIAS_PULL_UP:
		return GPIOD_LINE_BIAS_PULL_UP;
	case GPIO_BIAS_PULL_DOWN:
		return GPIOD_LINE_BIAS_PULL_DOWN;
	case GPIO_BIAS_AS_IS:
		break;
	}
	return GPIOD_LINE_BIAS_AS_IS;
}

static enum gpiod_line_edge edges_v2(enum gpio_edges edges)
{
	switch (edges) {
	case GPIO_EDGES_BOTH:
		return GPIOD_LINE_EDGE_BOTH;
	case GPIO_EDGES_FALLING:
		return GPIOD_LINE_EDGE_FALLING;
	case GPIO_EDGES_NONE:
		break;
	}
	return GPIOD_LINE_EDGE_NONE;
}

/* Requests one line. The chip handle is only needed while requesting. */
static struct gpiod_line_request *request_line(const char *chip_path,
					       unsigned int offset,
					       struct gpiod_line_settings *ls,
					       const char *consumer)
{
	struct gpiod_chip *chip;
	struct gpiod_line_config *lc = NULL;
	struct gpiod_request_config *rc = NULL;
	struct gpiod_line_request *req = NULL;
	int err;

	chip = gpiod_chip_open(chip_path);
	if (!chip)
		return NULL;
	lc = gpiod_line_config_new();
	rc = gpiod_request_config_new();
	if (!lc || !rc)
		goto out;
	if (gpiod_line_config_add_line_settings(lc, &offset, 1, ls) < 0)
		goto out;
	gpiod_request_config_set_consumer(rc, consumer);
	req = gpiod_chip_request_lines(chip, rc, lc);
out:
	err = errno;
	if (rc)
		gpiod_request_config_free(rc);
	if (lc)
		gpiod_line_config_free(lc);
	gpiod_chip_close(chip);
	errno = err;
	return req;
}

struct gpio_in *gpio_in_open(const char *chip, unsigned int offset,
			     bool active_low, enum gpio_bias bias,
			     enum gpio_edges edges, const char *consumer)
{
	struct gpio_in *in;
	struct gpiod_line_settings *ls;
	int err;

	in = calloc(1, sizeof(*in));
	if (!in)
		return NULL;
	in->offset = offset;
	ls = gpiod_line_settings_new();
	if (!ls)
		goto fail;
	gpiod_line_settings_set_active_low(ls, active_low);
	if (gpiod_line_settings_set_direction(ls, GPIOD_LINE_DIRECTION_INPUT) < 0 ||
	    gpiod_line_settings_set_bias(ls, bias_v2(bias)) < 0 ||
	    gpiod_line_settings_set_edge_detection(ls, edges_v2(edges)) < 0 ||
	    gpiod_line_settings_set_event_clock(ls, GPIOD_LINE_CLOCK_MONOTONIC) < 0)
		goto fail;
	in->req = request_line(chip, offset, ls, consumer);
	if (!in->req)
		goto fail;
	if (edges != GPIO_EDGES_NONE) {
		in->buf = gpiod_edge_event_buffer_new(EVENT_BUF_LEN);
		if (!in->buf)
			goto fail;
	}
	gpiod_line_settings_free(ls);
	return in;
fail:
	err = errno;
	if (ls)
		gpiod_line_settings_free(ls);
	gpio_in_close(in);
	errno = err;
	return NULL;
}

int gpio_in_fd(const struct gpio_in *in)
{
	return gpiod_line_request_get_fd(in->req);
}

int gpio_in_get(struct gpio_in *in)
{
	enum gpiod_line_value v = gpiod_line_request_get_value(in->req, in->offset);

	if (v == GPIOD_LINE_VALUE_ERROR)
		return -1;
	return v == GPIOD_LINE_VALUE_ACTIVE;
}

int gpio_in_read_edges(struct gpio_in *in, struct gpio_edge *out, size_t max)
{
	int n;

	if (!in->buf) {
		errno = EINVAL;
		return -1;
	}
	if (max > EVENT_BUF_LEN)
		max = EVENT_BUF_LEN;
	n = gpiod_line_request_read_edge_events(in->req, in->buf, max);
	if (n < 0)
		return -1;
	for (int i = 0; i < n; i++) {
		struct gpiod_edge_event *ev =
			gpiod_edge_event_buffer_get_event(in->buf, (unsigned long)i);
		unsigned long seqno = gpiod_edge_event_get_line_seqno(ev);

		/* The kernel numbers each line's events: a jump means its queue overflowed. */
		if (in->next_seqno != 0 && seqno > in->next_seqno)
			in->lost += seqno - in->next_seqno;
		in->next_seqno = seqno + 1;
		out[i].active = gpiod_edge_event_get_event_type(ev) ==
				GPIOD_EDGE_EVENT_RISING_EDGE;
		out[i].ts_ns = (int64_t)gpiod_edge_event_get_timestamp_ns(ev);
	}
	return n;
}

uint64_t gpio_in_lost(const struct gpio_in *in)
{
	return in->lost;
}

void gpio_in_close(struct gpio_in *in)
{
	if (!in)
		return;
	if (in->buf)
		gpiod_edge_event_buffer_free(in->buf);
	if (in->req)
		gpiod_line_request_release(in->req);
	free(in);
}

struct gpio_out *gpio_out_open(const char *chip, unsigned int offset,
			       int initial, const char *consumer)
{
	struct gpio_out *out;
	struct gpiod_line_settings *ls;
	int err;

	out = calloc(1, sizeof(*out));
	if (!out)
		return NULL;
	out->offset = offset;
	ls = gpiod_line_settings_new();
	if (!ls)
		goto fail;
	if (gpiod_line_settings_set_direction(ls, GPIOD_LINE_DIRECTION_OUTPUT) < 0 ||
	    gpiod_line_settings_set_output_value(ls, initial ? GPIOD_LINE_VALUE_ACTIVE
							     : GPIOD_LINE_VALUE_INACTIVE) < 0)
		goto fail;
	out->req = request_line(chip, offset, ls, consumer);
	if (!out->req)
		goto fail;
	gpiod_line_settings_free(ls);
	return out;
fail:
	err = errno;
	if (ls)
		gpiod_line_settings_free(ls);
	gpio_out_close(out);
	errno = err;
	return NULL;
}

int gpio_out_set(struct gpio_out *out, int value)
{
	return gpiod_line_request_set_value(out->req, out->offset,
					    value ? GPIOD_LINE_VALUE_ACTIVE
						  : GPIOD_LINE_VALUE_INACTIVE);
}

void gpio_out_close(struct gpio_out *out)
{
	if (!out)
		return;
	if (out->req)
		gpiod_line_request_release(out->req);
	free(out);
}
