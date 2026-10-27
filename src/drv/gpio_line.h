/*
 * Thin wrapper over libgpiod so the drivers build against either API:
 * v1 (Raspberry Pi OS Bookworm, libgpiod 1.6) or v2 (Trixie, libgpiod 2.x).
 * The Makefile compiles gpio_line_v1.c or gpio_line_v2.c from pkg-config.
 *
 * Values are logical (1 = active, after active_low). Functions that fail
 * return NULL or -1 with errno set.
 */
#ifndef GPIO_LINE_H
#define GPIO_LINE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum gpio_bias {
	GPIO_BIAS_AS_IS,
	GPIO_BIAS_PULL_UP,
	GPIO_BIAS_PULL_DOWN,
};

enum gpio_edges {
	GPIO_EDGES_NONE,
	GPIO_EDGES_BOTH,
	GPIO_EDGES_FALLING, /* active -> inactive only */
};

struct gpio_edge {
	bool active;   /* the line became active */
	int64_t ts_ns; /* kernel timestamp, CLOCK_MONOTONIC */
};

struct gpio_in;
struct gpio_out;

struct gpio_in *gpio_in_open(const char *chip, unsigned int offset,
			     bool active_low, enum gpio_bias bias,
			     enum gpio_edges edges, const char *consumer);
/* Pollable for POLLIN while edge events are queued. */
int gpio_in_fd(const struct gpio_in *in);
int gpio_in_get(struct gpio_in *in);
/* Reads up to max queued edges; call only when gpio_in_fd() is readable. */
int gpio_in_read_edges(struct gpio_in *in, struct gpio_edge *out, size_t max);
/* Edge events the kernel dropped from a full queue (always 0 on v1). */
uint64_t gpio_in_lost(const struct gpio_in *in);
void gpio_in_close(struct gpio_in *in);

struct gpio_out *gpio_out_open(const char *chip, unsigned int offset,
			       int initial, const char *consumer);
int gpio_out_set(struct gpio_out *out, int value);
void gpio_out_close(struct gpio_out *out);

#endif
