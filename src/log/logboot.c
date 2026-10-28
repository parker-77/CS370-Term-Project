#include "logboot.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "logrec.h"
#include "logstore.h"

#define BOOT_MAGIC 0xB007C0DEu
#define UUID_MAX   40

typedef struct {
    uint32_t magic;
    uint32_t counter;
    char     uuid[UUID_MAX];
    uint32_t crc32;
} boot_state;

_Static_assert(sizeof(boot_state) == 52, "boot_state layout");

static int read_uuid(const char *path, char out[UUID_MAX])
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    ssize_t n;

    if (fd < 0)
        return LOGSTORE_ERR_IO;
    do {
        n = read(fd, out, UUID_MAX - 1);
    } while (n < 0 && errno == EINTR);
    close(fd);
    if (n <= 0)
        return LOGSTORE_ERR_IO;
    out[n] = '\0';
    out[strcspn(out, "\r\n")] = '\0';
    if (out[0] == '\0') {
        errno = EINVAL;
        return LOGSTORE_ERR_IO;
    }
    return 0;
}

/* True if the file holds an intact state. A missing or damaged file is "no state". */
static bool load_state(const char *path, boot_state *st)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    ssize_t n;

    if (fd < 0)
        return false;
    do {
        n = read(fd, st, sizeof *st);
    } while (n < 0 && errno == EINTR);
    close(fd);
    return n == (ssize_t)sizeof *st && st->magic == BOOT_MAGIC &&
           st->crc32 == log_crc32(st, offsetof(boot_state, crc32)) &&
           memchr(st->uuid, '\0', UUID_MAX) != NULL;
}

static int write_state(const char *dir, const char *tmp, const char *final,
                       const boot_state *st, int (*sync_fn)(int))
{
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0640);
    int dirfd;
    ssize_t w;

    if (fd < 0)
        return LOGSTORE_ERR_IO;
    do {
        w = write(fd, st, sizeof *st);
    } while (w < 0 && errno == EINTR);
    if (w != (ssize_t)sizeof *st) {
        if (w >= 0)
            errno = EIO;
        close(fd);
        return LOGSTORE_ERR_IO;
    }
    if (sync_fn(fd) != 0) {
        close(fd);
        return LOGSTORE_ERR_SYNC;
    }
    close(fd);
    if (rename(tmp, final) != 0)
        return LOGSTORE_ERR_IO;
    dirfd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dirfd < 0)
        return LOGSTORE_ERR_IO;
    if (sync_fn(dirfd) != 0) {
        close(dirfd);
        return LOGSTORE_ERR_SYNC;
    }
    close(dirfd);
    return 0;
}

int logboot_get(const char *dir, const char *uuid_path, uint32_t scan_max_boot,
                int (*sync_fn)(int fd), uint32_t *counter)
{
    char final[512], tmp[512];
    char uuid[UUID_MAX];
    boot_state old, next;
    bool have_old;
    uint32_t base;
    int rc;

    if (!sync_fn)
        sync_fn = logstore_default_sync;
    if (snprintf(final, sizeof final, "%s/boot.state", dir) >= (int)sizeof final ||
        snprintf(tmp, sizeof tmp, "%s/boot.state.tmp", dir) >= (int)sizeof tmp) {
        errno = ENAMETOOLONG;
        return LOGSTORE_ERR_IO;
    }
    rc = read_uuid(uuid_path, uuid);
    if (rc != 0)
        return rc;

    memset(&old, 0, sizeof old);
    have_old = load_state(final, &old);
    if (have_old && strcmp(old.uuid, uuid) == 0) {
        *counter = old.counter;
        return 0;
    }

    base = have_old && old.counter > scan_max_boot ? old.counter : scan_max_boot;
    if (base == UINT32_MAX) {
        errno = EOVERFLOW;
        return LOGSTORE_ERR_IO;
    }
    memset(&next, 0, sizeof next);
    next.magic = BOOT_MAGIC;
    next.counter = base + 1;
    memcpy(next.uuid, uuid, strlen(uuid) + 1);
    next.crc32 = log_crc32(&next, offsetof(boot_state, crc32));

    rc = write_state(dir, tmp, final, &next, sync_fn);
    if (rc != 0)
        return rc;
    *counter = next.counter;
    return 0;
}
