#include "state_file.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

struct state_header {
	uint32_t magic;
	uint16_t version;
	uint16_t len; /* payload bytes */
};

#define STATE_MAX_FILE \
	(sizeof(struct state_header) + STATE_MAX_PAYLOAD + sizeof(uint32_t))

uint32_t state_crc32(const void *data, size_t len)
{
	const unsigned char *p = data;
	uint32_t crc = 0xFFFFFFFFu;

	/* Bitwise: the files are tiny, so a lookup table isn't worth it. */
	while (len--) {
		crc ^= *p++;
		for (int k = 0; k < 8; k++)
			crc = (crc >> 1) ^ (0xEDB88320u & -(crc & 1u));
	}
	return ~crc;
}

static int write_all(int fd, const unsigned char *buf, size_t len)
{
	while (len > 0) {
		ssize_t n = write(fd, buf, len);

		if (n < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		buf += n;
		len -= (size_t)n;
	}
	return 0;
}

/* fsyncs the directory holding path, so the rename itself survives a power cut. */
static int fsync_dir(const char *path)
{
	char dir[PATH_MAX];
	const char *slash = strrchr(path, '/');
	int fd, rc, err;

	if (!slash) {
		strcpy(dir, ".");
	} else {
		size_t n = slash == path ? 1 : (size_t)(slash - path);

		if (n >= sizeof(dir)) {
			errno = ENAMETOOLONG;
			return -1;
		}
		memcpy(dir, path, n);
		dir[n] = '\0';
	}
	fd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (fd < 0)
		return -1;
	rc = fsync(fd);
	err = errno;
	if (close(fd) < 0 && rc == 0)
		return -1;
	errno = err;
	return rc;
}

int state_file_write(const char *path, uint32_t magic, uint16_t version,
		     const void *payload, uint16_t len)
{
	unsigned char buf[STATE_MAX_FILE];
	struct state_header hdr;
	char tmp[PATH_MAX];
	uint32_t crc;
	size_t n;
	int fd, err;

	if (len > STATE_MAX_PAYLOAD) {
		errno = EINVAL;
		return -1;
	}
	if (snprintf(tmp, sizeof(tmp), "%s.tmp", path) >= (int)sizeof(tmp)) {
		errno = ENAMETOOLONG;
		return -1;
	}
	memset(&hdr, 0, sizeof(hdr));
	hdr.magic = magic;
	hdr.version = version;
	hdr.len = len;
	memcpy(buf, &hdr, sizeof(hdr));
	memcpy(buf + sizeof(hdr), payload, len);
	n = sizeof(hdr) + len;
	crc = state_crc32(buf, n);
	memcpy(buf + n, &crc, sizeof(crc));
	n += sizeof(crc);

	fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
	if (fd < 0)
		return -1;
	if (write_all(fd, buf, n) < 0 || fsync(fd) < 0)
		goto fail;
	if (close(fd) < 0) {
		fd = -1;
		goto fail;
	}
	fd = -1;
	if (rename(tmp, path) < 0)
		goto fail;
	return fsync_dir(path);
fail:
	err = errno;
	/* Already failing: these are best-effort cleanup. */
	if (fd >= 0)
		(void)close(fd);
	(void)unlink(tmp);
	errno = err;
	return -1;
}

enum state_status state_file_read(const char *path, uint32_t magic,
				  uint16_t version, void *payload, uint16_t len)
{
	unsigned char buf[STATE_MAX_FILE + 1];
	struct state_header hdr;
	size_t want = sizeof(hdr) + (size_t)len + sizeof(uint32_t);
	size_t got = 0;
	uint32_t crc;
	int fd, err;

	if (len > STATE_MAX_PAYLOAD) {
		errno = EINVAL;
		return STATE_ERROR;
	}
	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return errno == ENOENT ? STATE_MISSING : STATE_ERROR;
	/* Ask for one byte more than expected, so a longer file is caught too. */
	while (got < want + 1) {
		ssize_t n = read(fd, buf + got, want + 1 - got);

		if (n < 0) {
			if (errno == EINTR)
				continue;
			err = errno;
			(void)close(fd);
			errno = err;
			return STATE_ERROR;
		}
		if (n == 0)
			break;
		got += (size_t)n;
	}
	if (close(fd) < 0)
		return STATE_ERROR;
	if (got != want)
		return STATE_CORRUPT;
	memcpy(&hdr, buf, sizeof(hdr));
	if (hdr.magic != magic || hdr.version != version || hdr.len != len)
		return STATE_CORRUPT;
	memcpy(&crc, buf + sizeof(hdr) + len, sizeof(crc));
	if (crc != state_crc32(buf, sizeof(hdr) + len))
		return STATE_CORRUPT;
	memcpy(payload, buf + sizeof(hdr), len);
	return STATE_OK;
}
