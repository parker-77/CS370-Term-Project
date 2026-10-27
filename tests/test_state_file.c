/* state_file against real files in a temp directory: no hardware needed. */
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "check.h"
#include "../src/sensors/state_file.h"

#define MAGIC   0x54534554u
#define VERSION 1

struct payload {
	int32_t a;
	uint32_t b;
	double c;
};

static const struct payload sample = { -450, 7, 0.0025 };
static char dir[PATH_MAX];
static char path[PATH_MAX];
static char tmp_path[PATH_MAX];

#define FILE_SIZE (8 + sizeof(struct payload) + 4) /* header + payload + CRC */

static void write_sample(void)
{
	CHECK(state_file_write(path, MAGIC, VERSION, &sample, sizeof(sample)) == 0);
}

static enum state_status read_sample(struct payload *out)
{
	return state_file_read(path, MAGIC, VERSION, out, sizeof(*out));
}

/* Flips one bit, the way a bad card or a torn write might. */
static void flip_bit(off_t offset)
{
	unsigned char b;
	int fd = open(path, O_RDWR);

	CHECK(fd >= 0);
	if (fd < 0)
		return;
	CHECK(pread(fd, &b, 1, offset) == 1);
	b ^= 0x10;
	CHECK(pwrite(fd, &b, 1, offset) == 1);
	CHECK(close(fd) == 0);
}

static void test_crc32_known_vector(void)
{
	CHECK(state_crc32("123456789", 9) == 0xCBF43926u);
	CHECK(state_crc32("", 0) == 0);
}

static void test_roundtrip(void)
{
	struct payload out;

	memset(&out, 0, sizeof(out));
	write_sample();
	CHECK(read_sample(&out) == STATE_OK);
	CHECK(memcmp(&out, &sample, sizeof(out)) == 0);
	CHECK(access(tmp_path, F_OK) != 0); /* temp file renamed away */
}

static void test_missing_file(void)
{
	struct payload out;

	CHECK(unlink(path) == 0 || errno == ENOENT);
	CHECK(read_sample(&out) == STATE_MISSING);
}

/* Evaluation #8: damaged files are detected, never trusted. */
static void test_bit_flip_detected(void)
{
	struct payload out;

	write_sample();
	flip_bit(9); /* inside the payload */
	CHECK(read_sample(&out) == STATE_CORRUPT);
	write_sample();
	flip_bit(FILE_SIZE - 1); /* inside the CRC */
	CHECK(read_sample(&out) == STATE_CORRUPT);
}

static void test_truncated_file_detected(void)
{
	struct payload out;

	write_sample();
	CHECK(truncate(path, FILE_SIZE - 1) == 0);
	CHECK(read_sample(&out) == STATE_CORRUPT);
	CHECK(truncate(path, 0) == 0);
	CHECK(read_sample(&out) == STATE_CORRUPT);
}

static void test_longer_file_detected(void)
{
	struct payload out;
	int fd;

	write_sample();
	fd = open(path, O_WRONLY | O_APPEND);
	CHECK(fd >= 0);
	if (fd >= 0) {
		CHECK(write(fd, "x", 1) == 1);
		CHECK(close(fd) == 0);
	}
	CHECK(read_sample(&out) == STATE_CORRUPT);
}

static void test_wrong_magic_version_or_size(void)
{
	struct payload out;
	int32_t small;

	write_sample();
	CHECK(state_file_read(path, MAGIC + 1, VERSION, &out, sizeof(out)) == STATE_CORRUPT);
	CHECK(state_file_read(path, MAGIC, VERSION + 1, &out, sizeof(out)) == STATE_CORRUPT);
	CHECK(state_file_read(path, MAGIC, VERSION, &small, sizeof(small)) == STATE_CORRUPT);
}

static void test_overwrite_keeps_latest(void)
{
	struct payload next = sample, out;

	write_sample();
	next.a = 4550;
	CHECK(state_file_write(path, MAGIC, VERSION, &next, sizeof(next)) == 0);
	CHECK(read_sample(&out) == STATE_OK);
	CHECK(out.a == 4550);
}

static void test_missing_directory_fails(void)
{
	errno = 0;
	CHECK(state_file_write("/nonexistent-bq-test-dir/x.bin", MAGIC, VERSION,
			       &sample, sizeof(sample)) == -1);
	CHECK(errno == ENOENT);
}

int main(void)
{
	const char *base = getenv("TMPDIR");

	if (!base || !*base)
		base = "/tmp";
	if (snprintf(dir, sizeof(dir), "%s/bq-state-test-XXXXXX", base) >= (int)sizeof(dir) ||
	    !mkdtemp(dir)) {
		perror("mkdtemp");
		return 1;
	}
	if (snprintf(path, sizeof(path), "%s/state.bin", dir) >= (int)sizeof(path) ||
	    snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", path) >= (int)sizeof(tmp_path)) {
		fprintf(stderr, "temp path too long\n");
		return 1;
	}

	RUN(test_crc32_known_vector);
	RUN(test_roundtrip);
	RUN(test_missing_file);
	RUN(test_bit_flip_detected);
	RUN(test_truncated_file_detected);
	RUN(test_longer_file_detected);
	RUN(test_wrong_magic_version_or_size);
	RUN(test_overwrite_keeps_latest);
	RUN(test_missing_directory_fails);

	if ((unlink(path) < 0 && errno != ENOENT) || rmdir(dir) < 0)
		perror("cleanup");
	if (check_failures) {
		fprintf(stderr, "state_file: %d check(s) failed\n", check_failures);
		return 1;
	}
	printf("state_file: all tests passed\n");
	return 0;
}
