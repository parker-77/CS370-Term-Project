#include "uilog.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "../src/log/logrec.h"

#define RECORD_SIZE   ((uint64_t)sizeof(log_record))
#define READ_BLOCK    4096u /* records per read() */
#define BOOT_MAGIC    0xB007C0DEu
#define BOOT_SIZE     52u   /* boot_state in logboot.c */
#define BOOT_CRC_OFF  48u

static const struct {
    uint8_t     type;
    const char *name;
} TYPES[] = {
    { LOG_T_DEPOSIT, "DEPOSIT" },         { LOG_T_WEIGHT_DELTA, "WEIGHT_DELTA" },
    { LOG_T_SENSOR_FAULT, "SENSOR_FAULT" }, { LOG_T_SENSOR_OK, "SENSOR_OK" },
    { LOG_T_PAID, "PAID" },               { LOG_T_UNPAID, "UNPAID" },
    { LOG_T_UNKNOWN, "UNKNOWN" },         { LOG_T_DONATION, "DONATION" },
    { LOG_T_GAP, "GAP" },                 { LOG_T_RECOVERY, "RECOVERY" },
    { LOG_T_SHUTDOWN, "SHUTDOWN" },
};

const char *ui_type_name(uint8_t type)
{
    for (size_t i = 0; i < sizeof TYPES / sizeof TYPES[0]; i++)
        if (TYPES[i].type == type)
            return TYPES[i].name;
    return NULL;
}

bool ui_type_from_name(const char *name, uint8_t *type)
{
    for (size_t i = 0; i < sizeof TYPES / sizeof TYPES[0]; i++) {
        if (strcmp(TYPES[i].name, name) == 0) {
            *type = TYPES[i].type;
            return true;
        }
    }
    return false;
}

void ui_describe_errno(int err, const char *path, char *out, size_t len)
{
    if (err == EACCES || err == EPERM)
        snprintf(out, len, "permission denied: %s (run with sudo, or add the user to group bouquet)", path);
    else if (err == ENOENT)
        snprintf(out, len, "%s does not exist", path);
    else
        snprintf(out, len, "%s: %s", path, strerror(err));
}

/* "seg-" 8 digits ".log", nothing more. */
static bool segment_index(const char *name, uint32_t *idx)
{
    uint32_t v = 0;

    if (strncmp(name, "seg-", 4) != 0 || strlen(name) != 16 || strcmp(name + 12, ".log") != 0)
        return false;
    for (int i = 4; i < 12; i++) {
        if (name[i] < '0' || name[i] > '9')
            return false;
        v = v * 10u + (uint32_t)(name[i] - '0');
    }
    *idx = v;
    return true;
}

static int cmp_u32(const void *a, const void *b)
{
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return (x > y) - (x < y);
}

typedef struct {
    uint32_t idx;
    uint64_t size;
} seg_info;

typedef struct {
    ui_rec *recs;
    size_t  n;
} chunk;

/* Segment indexes, oldest first. Returns count, -1 with errno set, or -2 out of memory. */
static long list_segments(const char *dir, uint32_t **out)
{
    DIR *d = opendir(dir);
    struct dirent *e;
    uint32_t *v = NULL, idx;
    size_t n = 0, cap = 0;

    *out = NULL;
    if (!d)
        return -1;
    errno = 0;
    while ((e = readdir(d)) != NULL) {
        if (!segment_index(e->d_name, &idx))
            continue;
        if (n == cap) {
            size_t ncap = cap ? cap * 2 : 16;
            uint32_t *nv = realloc(v, ncap * sizeof *nv);
            if (!nv) {
                free(v);
                closedir(d);
                return -2;
            }
            v = nv;
            cap = ncap;
        }
        v[n++] = idx;
    }
    if (errno != 0) {
        int err = errno;
        free(v);
        closedir(d);
        errno = err;
        return -1;
    }
    closedir(d);
    if (n > 1)
        qsort(v, n, sizeof *v, cmp_u32);
    *out = v;
    return (long)n;
}

static void seg_path(char *buf, size_t len, const char *dir, uint32_t idx)
{
    snprintf(buf, len, "%s/seg-%08u.log", dir, (unsigned)idx);
}

/*
 * Decodes slots [first, first + want) of one segment into c. *end is the slot
 * (relative to first) just past the last good record; *pending the bad slots
 * after it. Returns 0, -1 with errno set, or -2 out of memory.
 */
static int read_segment(const char *path, uint64_t first, uint64_t want, chunk *c,
                        uint64_t *damaged, uint64_t *pending, uint64_t *end)
{
    log_record *buf = NULL;
    int fd, rc = -1;
    uint64_t done = 0;

    *pending = 0;
    *end = 0;
    c->recs = NULL;
    c->n = 0;
    if (want == 0)
        return 0;
    c->recs = malloc((size_t)want * sizeof *c->recs);
    buf = malloc(READ_BLOCK * sizeof *buf);
    if (!c->recs || !buf) {
        rc = -2;
        goto out_nofd;
    }
    fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        goto out_nofd;
    while (done < want) {
        uint64_t n = want - done < READ_BLOCK ? want - done : READ_BLOCK;
        size_t got = 0, slots;
        while (got < n * RECORD_SIZE) {
            ssize_t r = pread(fd, (char *)buf + got, (size_t)(n * RECORD_SIZE) - got,
                              (off_t)((first + done) * RECORD_SIZE + got));
            if (r < 0) {
                if (errno == EINTR)
                    continue;
                goto out;
            }
            if (r == 0)
                break; /* the file shrank since stat(): read what is there */
            got += (size_t)r;
        }
        slots = got / RECORD_SIZE;
        for (size_t i = 0; i < slots; i++) {
            const log_record *r = &buf[i];
            ui_rec *u;
            if (!log_rec_valid(r) || !log_type_is_stored(r->type)) {
                (*pending)++;
                continue;
            }
            *damaged += *pending;
            *pending = 0;
            u = &c->recs[c->n++];
            u->seq = r->seq;
            u->type = r->type;
            u->mono_ns = r->mono_ns;
            u->boot_id = r->boot_id;
            u->value = r->value;
            u->wall_s = r->wall_s;
            u->index = first + done + i;
            *end = done + i + 1;
        }
        done += slots;
        if (slots < n)
            break;
    }
    rc = 0;
out:
    if (close(fd) != 0 && rc == 0)
        rc = -1;
out_nofd:
    free(buf);
    if (rc != 0) {
        int err = errno;
        free(c->recs);
        c->recs = NULL;
        c->n = 0;
        errno = err;
    }
    return rc;
}

int ui_read_log(const char *dir, size_t max_records, ui_scan *scan)
{
    uint32_t *idx = NULL;
    seg_info *segs = NULL;
    chunk *chunks = NULL;
    size_t nseg = 0, nchunks = 0, total = 0;
    uint64_t remaining = max_records;
    char path[1024];
    long listed;
    int rc = 0;

    memset(scan, 0, sizeof *scan);
    listed = list_segments(dir, &idx);
    if (listed == -2)
        return -1;
    if (listed < 0) {
        ui_describe_errno(errno, dir, scan->error, sizeof scan->error);
        return 0;
    }
    segs = calloc((size_t)listed + 1, sizeof *segs);
    chunks = calloc((size_t)listed + 1, sizeof *chunks);
    if (!segs || !chunks) {
        rc = -1;
        goto out;
    }
    for (long i = 0; i < listed; i++) {
        struct stat st;
        seg_path(path, sizeof path, dir, idx[i]);
        if (stat(path, &st) != 0) {
            if (errno == ENOENT)
                continue; /* deleted by logd's size cap between readdir and stat */
            ui_describe_errno(errno, path, scan->error, sizeof scan->error);
            goto out;
        }
        segs[nseg].idx = idx[i];
        segs[nseg].size = (uint64_t)st.st_size;
        scan->bytes += segs[nseg].size;
        nseg++;
    }
    scan->segments = (unsigned)nseg;

    for (size_t k = 0; k < nseg; k++) {
        const seg_info *s = &segs[nseg - 1 - k]; /* newest first */
        uint64_t slots = s->size / RECORD_SIZE, first, pending, end;
        chunk *c = &chunks[nchunks];
        int r;

        if (remaining == 0) {
            scan->limited = true;
            break;
        }
        first = slots > remaining ? slots - remaining : 0;
        if (first > 0)
            scan->limited = true;
        seg_path(path, sizeof path, dir, s->idx);
        r = read_segment(path, first, slots - first, c, &scan->damaged, &pending, &end);
        if (r == -2) {
            rc = -1;
            goto out;
        }
        if (r != 0) {
            ui_describe_errno(errno, path, scan->error, sizeof scan->error);
            goto out;
        }
        for (size_t j = 0; j < c->n; j++)
            c->recs[j].segment = s->idx;
        nchunks++;
        if (k == 0)
            scan->tail_bytes = s->size - (first + end) * RECORD_SIZE; /* logd truncates it at its next start */
        else
            scan->damaged += pending;
        total += c->n;
        remaining -= slots - first;
    }

    if (total > 0) {
        scan->recs = malloc(total * sizeof *scan->recs);
        if (!scan->recs) {
            rc = -1;
            goto out;
        }
        for (size_t k = nchunks; k-- > 0;) { /* oldest first */
            memcpy(scan->recs + scan->n, chunks[k].recs, chunks[k].n * sizeof *scan->recs);
            scan->n += chunks[k].n;
        }
    }
out:
    if (scan->error[0] != '\0' || rc != 0) {
        free(scan->recs);
        scan->recs = NULL;
        scan->n = 0;
    }
    if (chunks)
        for (size_t k = 0; k < nchunks; k++)
            free(chunks[k].recs);
    free(chunks);
    free(segs);
    free(idx);
    return rc;
}

void ui_scan_free(ui_scan *scan)
{
    free(scan->recs);
    scan->recs = NULL;
    scan->n = 0;
}

static uint32_t le32(const unsigned char *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

bool ui_read_boot_state(const char *path, uint32_t *counter, char uuid[UI_UUID_MAX])
{
    unsigned char b[BOOT_SIZE + 1];
    size_t got = 0;
    int fd = open(path, O_RDONLY | O_CLOEXEC);

    if (fd < 0)
        return false;
    while (got < sizeof b) {
        ssize_t r = read(fd, b + got, sizeof b - got);
        if (r < 0 && errno == EINTR)
            continue;
        if (r <= 0)
            break;
        got += (size_t)r;
    }
    (void)close(fd); /* read-only: nothing to lose on a failed close */
    if (got != BOOT_SIZE || le32(b) != BOOT_MAGIC ||
        le32(b + BOOT_CRC_OFF) != log_crc32(b, BOOT_CRC_OFF) || !memchr(b + 8, '\0', UI_UUID_MAX))
        return false;
    *counter = le32(b + 4);
    memcpy(uuid, b + 8, UI_UUID_MAX);
    return true;
}
