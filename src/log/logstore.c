#include "logstore.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define SEG_NAME_LEN 17 /* "seg-" + 8 digits + ".log" + NUL */
#define SCAN_CHUNK   (1024 * sizeof(log_record))

int logstore_default_sync(int fd)
{
#if defined(__APPLE__)
    return fsync(fd);
#else
    return fdatasync(fd);
#endif
}

static int do_sync(const logstore *s, int fd)
{
    int (*fn)(int) = s->cfg.sync_fn ? s->cfg.sync_fn : logstore_default_sync;
    return fn(fd) == 0 ? 0 : LOGSTORE_ERR_SYNC;
}

static void seg_name(char out[SEG_NAME_LEN], uint32_t idx)
{
    snprintf(out, SEG_NAME_LEN, "seg-%08u.log", (unsigned)idx);
}

static bool parse_seg_name(const char *name, uint32_t *idx)
{
    if (strlen(name) != SEG_NAME_LEN - 1 || strncmp(name, "seg-", 4) != 0 ||
        strcmp(name + 12, ".log") != 0)
        return false;
    for (int i = 4; i < 12; i++)
        if (!isdigit((unsigned char)name[i]))
            return false;
    *idx = (uint32_t)strtoul(name + 4, NULL, 10);
    return true;
}

static int cmp_u32(const void *a, const void *b)
{
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return (x > y) - (x < y);
}

/* Collects segment indices from an open directory. Frees its array on failure. */
static int read_names(DIR *d, uint32_t **out, size_t *n)
{
    uint32_t *arr = NULL;
    size_t len = 0, cap = 0;

    for (;;) {
        errno = 0;
        struct dirent *e = readdir(d);
        uint32_t idx;
        if (!e) {
            if (errno == 0)
                break;
            free(arr);
            return LOGSTORE_ERR_IO;
        }
        if (!parse_seg_name(e->d_name, &idx))
            continue;
        if (len == cap) {
            size_t ncap = cap ? cap * 2 : 16;
            uint32_t *t = realloc(arr, ncap * sizeof *arr);
            if (!t) {
                free(arr);
                return LOGSTORE_ERR_IO;
            }
            arr = t;
            cap = ncap;
        }
        arr[len++] = idx;
    }
    if (len > 1)
        qsort(arr, len, sizeof *arr, cmp_u32);
    *out = arr;
    *n = len;
    return 0;
}

/* Sorted segment indices. Caller frees *out. */
static int list_segments(const char *dir, uint32_t **out, size_t *n)
{
    DIR *d = opendir(dir);
    int rc;

    if (!d)
        return LOGSTORE_ERR_IO;
    rc = read_names(d, out, n);
    closedir(d);
    return rc;
}

static int pread_full(int fd, void *buf, size_t len, uint64_t off)
{
    unsigned char *p = buf;
    while (len > 0) {
        ssize_t r = pread(fd, p, len, (off_t)off);
        if (r < 0 && errno == EINTR)
            continue;
        if (r <= 0)
            return LOGSTORE_ERR_IO;
        p += r;
        off += (uint64_t)r;
        len -= (size_t)r;
    }
    return 0;
}

static void note_slot(logstore_scan *sc, const log_record *r, uint64_t *bad_run)
{
    if (!log_rec_valid(r) || !log_type_is_stored(r->type)) {
        (*bad_run)++;
        return;
    }
    sc->skipped += *bad_run;
    *bad_run = 0;
    sc->records++;
    sc->empty = false;
    sc->last_type = r->type;
    if (r->seq > sc->last_seq)
        sc->last_seq = r->seq;
    if (r->boot_id > sc->max_boot_id)
        sc->max_boot_id = r->boot_id;
}

/* Scans one open segment. buf is a SCAN_CHUNK scratch buffer. */
static int scan_fd(logstore *s, int fd, bool is_last, unsigned char *buf)
{
    logstore_scan *sc = &s->scan;
    struct stat st;
    uint64_t slots, partial, bad_run = 0;

    if (fstat(fd, &st) != 0)
        return LOGSTORE_ERR_IO;
    slots = (uint64_t)st.st_size / sizeof(log_record);
    partial = (uint64_t)st.st_size % sizeof(log_record);

    for (uint64_t done = 0; done < slots;) {
        uint64_t left = (slots - done) * sizeof(log_record);
        size_t want = left < SCAN_CHUNK ? (size_t)left : SCAN_CHUNK;
        if (pread_full(fd, buf, want, done * sizeof(log_record)) != 0)
            return LOGSTORE_ERR_IO;
        for (size_t o = 0; o < want; o += sizeof(log_record)) {
            log_record r;
            memcpy(&r, buf + o, sizeof r);
            note_slot(sc, &r, &bad_run);
        }
        done += want / sizeof(log_record);
    }

    if (is_last && (bad_run > 0 || partial > 0)) {
        /* Interrupted write at the tail: drop it. */
        uint64_t keep = (slots - bad_run) * sizeof(log_record);
        sc->truncated_bytes += (uint64_t)st.st_size - keep;
        if (ftruncate(fd, (off_t)keep) != 0)
            return LOGSTORE_ERR_IO;
        if (do_sync(s, fd) != 0)
            return LOGSTORE_ERR_SYNC;
    } else {
        /* Sealed segment: damage here is corruption, not an interrupted write. */
        sc->skipped += bad_run + (partial ? 1 : 0);
    }
    return 0;
}

static int scan_segment(logstore *s, uint32_t idx, bool is_last)
{
    unsigned char *buf = malloc(SCAN_CHUNK);
    char name[SEG_NAME_LEN];
    int fd, rc;

    if (!buf)
        return LOGSTORE_ERR_IO;
    if (s->cfg.heartbeat)
        s->cfg.heartbeat(s->cfg.heartbeat_arg);
    seg_name(name, idx);
    fd = openat(s->dirfd, name, (is_last ? O_RDWR : O_RDONLY) | O_CLOEXEC);
    if (fd < 0) {
        free(buf);
        return LOGSTORE_ERR_IO;
    }
    rc = scan_fd(s, fd, is_last, buf);
    close(fd);
    free(buf);
    return rc;
}

static int open_segment(logstore *s, uint32_t idx, bool create)
{
    char name[SEG_NAME_LEN];
    struct stat st;
    int flags = O_WRONLY | O_APPEND | O_CLOEXEC | (create ? O_CREAT | O_EXCL : 0);
    int fd;

    seg_name(name, idx);
    fd = openat(s->dirfd, name, flags, 0640);
    if (fd < 0)
        return LOGSTORE_ERR_IO;
    if (fstat(fd, &st) != 0) {
        close(fd);
        return LOGSTORE_ERR_IO;
    }
    if (create && do_sync(s, s->dirfd) != 0) {
        close(fd);
        return LOGSTORE_ERR_SYNC;
    }
    s->fd = fd;
    s->active_idx = idx;
    s->active_bytes = (uint64_t)st.st_size;
    return 0;
}

static int prune_list(logstore *s, const uint32_t *idx, size_t n)
{
    size_t first = 0;
    uint64_t total = 0;
    bool removed = false;

    for (size_t i = 0; i < n; i++) {
        char name[SEG_NAME_LEN];
        struct stat st;
        seg_name(name, idx[i]);
        if (fstatat(s->dirfd, name, &st, 0) != 0)
            return LOGSTORE_ERR_IO;
        total += (uint64_t)st.st_size;
    }
    while (n - first > 1 && total > s->cfg.max_total_bytes) {
        char name[SEG_NAME_LEN];
        struct stat st;
        seg_name(name, idx[first]);
        if (fstatat(s->dirfd, name, &st, 0) != 0 ||
            unlinkat(s->dirfd, name, 0) != 0)
            return LOGSTORE_ERR_IO;
        total -= (uint64_t)st.st_size;
        first++;
        removed = true;
    }
    if (removed && do_sync(s, s->dirfd) != 0)
        return LOGSTORE_ERR_SYNC;
    return 0;
}

/* Delete oldest segments while over the size cap. The active one is never deleted. */
static int prune(logstore *s)
{
    uint32_t *idx = NULL;
    size_t n = 0;
    int rc;

    if (list_segments(s->cfg.dir, &idx, &n) != 0)
        return LOGSTORE_ERR_IO;
    rc = prune_list(s, idx, n);
    free(idx);
    return rc;
}

static int rotate(logstore *s)
{
    int rc = do_sync(s, s->fd); /* seal the full segment */
    if (rc != 0)
        return rc;
    close(s->fd);
    s->fd = -1;
    rc = open_segment(s, s->active_idx + 1, true);
    if (rc != 0)
        return rc;
    return prune(s);
}

/* Scans every segment in order; only the last may be truncated. */
static int scan_all(logstore *s, const uint32_t *idx, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        int rc = scan_segment(s, idx[i], i == n - 1);
        if (rc != 0)
            return rc;
    }
    return 0;
}

/* Opens the segment to append to: the last one, or a new one if there is none. */
static int activate(logstore *s, const uint32_t *idx, size_t n)
{
    int rc;

    if (n == 0)
        return open_segment(s, 1, true);
    rc = open_segment(s, idx[n - 1], false);
    if (rc == 0 && s->active_bytes >= s->cfg.segment_bytes)
        rc = rotate(s);
    return rc;
}

static int startup(logstore *s)
{
    uint32_t *idx = NULL;
    size_t n = 0;
    int rc;

    if (list_segments(s->cfg.dir, &idx, &n) != 0)
        return LOGSTORE_ERR_IO;
    rc = scan_all(s, idx, n);
    if (rc == 0)
        rc = activate(s, idx, n);
    free(idx);
    return rc;
}

int logstore_open(logstore *s, const logstore_cfg *cfg)
{
    int rc;

    memset(s, 0, sizeof *s);
    s->cfg = *cfg;
    s->dirfd = -1;
    s->fd = -1;
    s->scan.empty = true;
    if (cfg->segment_bytes == 0 || cfg->segment_bytes % sizeof(log_record) != 0) {
        errno = EINVAL;
        return LOGSTORE_ERR_IO;
    }
    s->dirfd = open(cfg->dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (s->dirfd < 0)
        return LOGSTORE_ERR_IO;
    rc = startup(s);
    if (rc != 0)
        logstore_close(s);
    return rc;
}

int logstore_flush(logstore *s)
{
    const unsigned char *p = (const unsigned char *)s->buf;
    size_t total = (size_t)s->n_buf * sizeof(log_record), off = 0;

    while (off < total) {
        uint64_t space = s->cfg.segment_bytes - s->active_bytes;
        if (space == 0) {
            int rc = rotate(s);
            if (rc != 0)
                return rc;
            continue;
        }
        size_t chunk = total - off < space ? total - off : (size_t)space;
        ssize_t w = write(s->fd, p + off, chunk);
        if (w < 0 && errno == EINTR)
            continue;
        if (w <= 0) {
            if (w == 0)
                errno = EIO;
            return LOGSTORE_ERR_IO;
        }
        off += (size_t)w;
        s->active_bytes += (uint64_t)w;
    }
    s->n_buf = 0;
    return 0;
}

int logstore_append(logstore *s, const log_record *r)
{
    if (s->n_buf == LOG_WRITE_BUF_RECORDS) {
        int rc = logstore_flush(s);
        if (rc != 0)
            return rc;
    }
    s->buf[s->n_buf++] = *r;
    return 0;
}

int logstore_sync(logstore *s)
{
    int rc = logstore_flush(s);
    return rc != 0 ? rc : do_sync(s, s->fd);
}

int logstore_pending(const logstore *s)
{
    return s->n_buf;
}

void logstore_close(logstore *s)
{
    if (s->fd >= 0)
        close(s->fd);
    if (s->dirfd >= 0)
        close(s->dirfd);
    s->fd = -1;
    s->dirfd = -1;
}
