/*
 * Small durable state files (calibration, saved scale baseline): a
 * header, a fixed-size payload and a CRC32. A write goes to a temp file
 * that is fsync'd and renamed over the old one, so a power cut leaves
 * either the old file or the new one, never a torn mix (failure row 18).
 */
#ifndef STATE_FILE_H
#define STATE_FILE_H

#include <stddef.h>
#include <stdint.h>

#define STATE_MAX_PAYLOAD 256

enum state_status {
	STATE_OK,
	STATE_MISSING, /* no file yet */
	STATE_CORRUPT, /* wrong size, magic, version or CRC */
	STATE_ERROR,   /* I/O error; errno set */
};

/* CRC-32 (IEEE 802.3), as used by zlib and Ethernet. */
uint32_t state_crc32(const void *data, size_t len);
/* 0, or -1 with errno set. */
int state_file_write(const char *path, uint32_t magic, uint16_t version,
		     const void *payload, uint16_t len);
enum state_status state_file_read(const char *path, uint32_t magic,
				  uint16_t version, void *payload, uint16_t len);

#endif
