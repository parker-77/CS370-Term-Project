/*
 * Test doubles for the ui/ tests. Everything here is SYNTHETIC data for the
 * tests, never live data.
 *
 * The record encoder writes each field at its byte offset from logrec.h, little
 * endian, with its own bit-by-bit CRC-32, on purpose independent of the
 * reader (which uses log_record and log_crc32()), so a layout mistake in the
 * reader cannot be repeated here and go unnoticed.
 */
#ifndef UI_FAKES_H
#define UI_FAKES_H

#include <dirent.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "../ui/uimodel.h"
#include "check.h"

/* log_type values from src/log/logrec.h, spelled out again on purpose */
enum {
    FK_HELLO = 1, FK_DEPOSIT = 2, FK_WEIGHT_DELTA = 3, FK_SENSOR_FAULT = 4, FK_SENSOR_OK = 5,
    FK_PAID = 16, FK_UNPAID = 17, FK_UNKNOWN = 18, FK_DONATION = 19,
    FK_GAP = 0x40, FK_RECOVERY = 0x41, FK_SHUTDOWN = 0x42,
};

#include <stdarg.h>

/* snprintf that stops the test on truncation: a cut-off path must never be used. */
#if defined(__GNUC__)
__attribute__((format(printf, 3, 4)))
#endif
static inline int fk_fmt(char *out, size_t len, const char *fmt, ...)
{
    va_list ap;
    int n;

    va_start(ap, fmt);
    n = vsnprintf(out, len, fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= len) {
        fprintf(stderr, "test helper: string too long for its buffer\n");
        exit(2);
    }
    return n;
}

#define FK_BOOT_UUID "6a1b2c3d-0000-4000-8000-00000000c370"
#define FK_S         1000000000ull /* ns per second */
#define FK_WALL0     1700000000u

/* CRC-32/IEEE, reflected, one bit at a time (zlib.crc32). */
static inline uint32_t fk_crc32(const unsigned char *p, size_t n)
{
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; i++) {
        crc ^= p[i];
        for (int k = 0; k < 8; k++)
            crc = crc & 1 ? (crc >> 1) ^ 0xEDB88320u : crc >> 1;
    }
    return ~crc;
}

static inline void fk_le(unsigned char *p, uint64_t v, int n)
{
    for (int i = 0; i < n; i++)
        p[i] = (unsigned char)(v >> (8 * i));
}

/* One 32-byte log_record, little-endian like the Pi. */
static inline void fk_encode_full(unsigned char b[32], uint8_t type, uint32_t seq, uint64_t mono_ns,
                                  uint32_t boot_id, int32_t value, uint32_t wall_s, uint16_t magic,
                                  uint8_t version)
{
    memset(b, 0, 32);
    fk_le(b, magic, 2);
    b[2] = version;
    b[3] = type;
    fk_le(b + 4, seq, 4);
    fk_le(b + 8, mono_ns, 8);
    fk_le(b + 16, boot_id, 4);
    fk_le(b + 20, (uint32_t)value, 4);
    fk_le(b + 24, wall_s, 4);
    fk_le(b + 28, fk_crc32(b, 28), 4);
}

static inline void fk_encode(unsigned char b[32], uint8_t type, uint32_t seq, uint64_t mono_ns, uint32_t boot_id,
                             int32_t value, uint32_t wall_s)
{
    fk_encode_full(b, type, seq, mono_ns, boot_id, value, wall_s, 0xB0C7, 1);
}

static inline void fk_write(const char *path, const void *p, size_t n)
{
    FILE *f = fopen(path, "wb");
    if (!f || (n && fwrite(p, 1, n, f) != n) || fclose(f) != 0) {
        perror(path);
        exit(2);
    }
}

static inline void fk_write_text(const char *path, const char *text)
{
    fk_write(path, text, strlen(text));
}

static inline void fk_write_segment(const char *dir, unsigned idx, const unsigned char *recs, size_t n,
                                    const unsigned char *extra, size_t nextra)
{
    char path[512];
    unsigned char *buf = malloc(n * 32 + nextra + 1);

    if (!buf)
        exit(2);
    if (n)
        memcpy(buf, recs, n * 32);
    if (nextra)
        memcpy(buf + n * 32, extra, nextra);
    fk_fmt(path, sizeof path, "%s/seg-%08u.log", dir, idx);
    fk_write(path, buf, n * 32 + nextra);
    free(buf);
}

static inline void fk_write_boot_state(const char *dir, uint32_t counter, const char *uuid, uint32_t magic)
{
    unsigned char b[52];
    char path[512];

    memset(b, 0, sizeof b);
    fk_le(b, magic, 4);
    fk_le(b + 4, counter, 4);
    memcpy(b + 8, uuid, strlen(uuid));
    fk_le(b + 48, fk_crc32(b, 48), 4);
    fk_fmt(path, sizeof path, "%s/boot.state", dir);
    fk_write(path, b, sizeof b);
}

/* Scratch directories live under build/ (gitignored), not /tmp. */
static inline void fk_tmpdir(char out[64])
{
    (void)mkdir("build", 0755);
    fk_fmt(out, 64, "build/uitmp-XXXXXX");
    if (!mkdtemp(out)) {
        perror("mkdtemp");
        exit(2);
    }
}

static inline void fk_rmtree(const char *path)
{
    struct stat st;
    DIR *d;
    struct dirent *e;
    char sub[1024];

    if (lstat(path, &st) != 0)
        return;
    if (S_ISDIR(st.st_mode)) {
        chmod(path, 0755);
        d = opendir(path);
        while (d && (e = readdir(d)) != NULL) {
            if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
                continue;
            fk_fmt(sub, sizeof sub, "%s/%s", path, e->d_name);
            fk_rmtree(sub);
        }
        if (d)
            closedir(d);
        rmdir(path);
    } else {
        unlink(path);
    }
}

/* ---- a fake /proc tree under a temp dir ---- */

static inline void fk_proc_init(const char *root, double uptime_s)
{
    char path[512], text[64];

    (void)mkdir(root, 0755);
    fk_fmt(path, sizeof path, "%s/uptime", root);
    fk_fmt(text, sizeof text, "%.2f 100.00\n", uptime_s);
    fk_write_text(path, text);
}

static inline void fk_proc_add(const char *root, int pid, const char *comm, int ppid, double start_s, long rss_kb,
                               int fds, int cpu_ticks)
{
    char d[512], path[600], text[1024];
    int n;

    fk_fmt(d, sizeof d, "%s/%d", root, pid);
    (void)mkdir(d, 0755);
    fk_fmt(path, sizeof path, "%s/fd", d);
    (void)mkdir(path, 0755);
    /* fields after comm: state ppid, 9 zeros, utime stime, 6 zeros, starttime, 30 zeros */
    n = fk_fmt(text, sizeof text, "%d (%s) S %d 0 0 0 0 0 0 0 0 0 %d 3 0 0 0 0 0 0 %ld", pid, comm, ppid,
                 cpu_ticks, (long)(start_s * 100 + 0.5));
    for (int i = 0; i < 30 && n > 0 && (size_t)n < sizeof text; i++)
        n += fk_fmt(text + n, sizeof text - (size_t)n, " 0");
    fk_fmt(path, sizeof path, "%s/stat", d);
    fk_write_text(path, strcat(text, "\n"));
    fk_fmt(text, sizeof text, "Name:\t%s\nState:\tS\nPPid:\t%d\nVmRSS:\t  %ld kB\nThreads:\t1\n", comm, ppid,
             rss_kb);
    fk_fmt(path, sizeof path, "%s/status", d);
    fk_write_text(path, text);
    for (int i = 0; i < fds; i++) {
        fk_fmt(path, sizeof path, "%s/fd/%d", d, i);
        fk_write_text(path, "");
    }
}

/* What `systemctl show -p ...` prints. */
static inline void fk_show_text(char *out, size_t len, const char *active, const char *sub, const char *status,
                                const char *load)
{
    fk_fmt(out, len,
             "LoadState=%s\nActiveState=%s\nSubState=%s\nMainPID=812\nNRestarts=0\nStatusText=%s\n"
             "StateChangeTimestampMonotonic=100000000\n",
             load, active, sub, status);
}

/* ---- a fake machine: canned systemctl, fake /proc, fixed clocks ---- */

typedef struct {
    ui_machine m;
    char       show[2048];
    char       show_error[128]; /* non-empty: systemctl cannot be asked */
    uint64_t   mono;
    double     wall;
    int        show_calls;
    char       control_log[512];  /* "action unit\n" per systemd_control call, in order */
    char       control_fail[64];  /* this unit's control call fails */
    char       tool_log[512];     /* argv joined by spaces, one line per run_tool call */
    int        tool_rc;           /* what run_tool returns (-1: could not start it) */
} fk_machine;

static inline int fk_run_tool(ui_machine *m, char *const argv[], char *err, size_t errlen)
{
    fk_machine *f = m->ctx;
    size_t n = strlen(f->tool_log);

    for (int i = 0; argv[i]; i++) {
        fk_fmt(f->tool_log + n, sizeof f->tool_log - n, "%s%s", i ? " " : "", argv[i]);
        n = strlen(f->tool_log);
    }
    fk_fmt(f->tool_log + n, sizeof f->tool_log - n, "\n");
    if (f->tool_rc < 0)
        fk_fmt(err, errlen, "%s not found (install it, or point --bin-dir at it)", argv[0]);
    return f->tool_rc;
}

static inline int fk_control(ui_machine *m, const char *action, const char *unit, char *err, size_t errlen)
{
    fk_machine *f = m->ctx;
    size_t n = strlen(f->control_log);

    fk_fmt(f->control_log + n, sizeof f->control_log - n, "%s %s\n", action, unit);
    if (strcmp(unit, f->control_fail) == 0) {
        fk_fmt(err, errlen, "systemctl %s failed: Failed to %s %s: Access denied", action, action, unit);
        return -1;
    }
    return 0;
}

static inline int fk_show(ui_machine *m, const char *unit, ui_show *out, char *err, size_t errlen)
{
    fk_machine *f = m->ctx;
    (void)unit;
    f->show_calls++;
    if (f->show_error[0]) {
        fk_fmt(err, errlen, "%s", f->show_error);
        return -1;
    }
    ui_parse_show(f->show, out);
    return 0;
}

static inline uint64_t fk_mono(ui_machine *m)
{
    return ((fk_machine *)m->ctx)->mono;
}

static inline double fk_wall(ui_machine *m)
{
    return ((fk_machine *)m->ctx)->wall;
}

/* ---- a synthetic box: data dir, fake /proc, fake systemctl ---- */

#define BOX_BOOT        7u
#define LOGICD_START_S  100.2 /* logicd's process start, seconds since boot */
#define BOX_MAX_RECORDS 64

typedef struct {
    char          tmp[64];
    char          dir[128];
    char          boot_id[128];
    char          proc[128];
    fk_machine    fm;
    unsigned char recs[BOX_MAX_RECORDS * 32];
    int           n;
} box;

typedef struct {
    const char *status, *active, *sub, *show_error, *load;
    bool        no_boot_state, no_procs;
} box_opts;

#define BOX_HEALTHY "logd up, logicd up, scaled up, pird up"

static inline void box_init(box *b, box_opts o)
{
    memset(b, 0, sizeof *b);
    fk_tmpdir(b->tmp);
    fk_fmt(b->dir, sizeof b->dir, "%s/data", b->tmp);
    (void)mkdir(b->dir, 0755);
    if (!o.no_boot_state)
        fk_write_boot_state(b->dir, BOX_BOOT, FK_BOOT_UUID, 0xB007C0DEu);
    fk_fmt(b->boot_id, sizeof b->boot_id, "%s/boot_id", b->tmp);
    fk_write_text(b->boot_id, FK_BOOT_UUID "\n");
    fk_fmt(b->proc, sizeof b->proc, "%s/proc", b->tmp);
    fk_proc_init(b->proc, 1000.0);
    if (!o.no_procs) {
        fk_proc_add(b->proc, 812, "bouquetd", 1, 100.0, 1100, 5, 12);
        fk_proc_add(b->proc, 815, "logd", 812, 100.1, 900, 5, 12);
        fk_proc_add(b->proc, 816, "logicd", 812, LOGICD_START_S, 900, 5, 12);
        fk_proc_add(b->proc, 817, "scaled", 812, 100.3, 900, 5, 12);
        fk_proc_add(b->proc, 818, "pird", 812, 100.4, 900, 5, 12);
    }
    fk_show_text(b->fm.show, sizeof b->fm.show, o.active ? o.active : "active", o.sub ? o.sub : "running",
                 o.status ? o.status : BOX_HEALTHY, o.load ? o.load : "loaded");
    if (o.show_error)
        fk_fmt(b->fm.show_error, sizeof b->fm.show_error, "%s", o.show_error);
    b->fm.mono = 1000 * FK_S;
    b->fm.wall = 1700001000.0;
    b->fm.m.proc_root = b->proc;
    b->fm.m.boot_id_path = b->boot_id;
    b->fm.m.systemctl = "/nonexistent/systemctl";
    b->fm.m.clk_tck = 100;
    b->fm.m.systemd_show = fk_show;
    b->fm.m.systemd_control = fk_control;
    b->fm.m.run_tool = fk_run_tool;
    b->fm.m.mono_ns = fk_mono;
    b->fm.m.wall_s = fk_wall;
    b->fm.m.ctx = &b->fm;
}

/* seq 0 = the next one (1, 2, ...); boot 0 = BOX_BOOT */
static inline box *box_add_full(box *b, uint8_t type, int32_t value, double t_s, uint32_t boot, uint32_t seq,
                                bool explicit_seq)
{
    if (b->n == BOX_MAX_RECORDS)
        exit(2);
    fk_encode(b->recs + 32 * b->n, type, explicit_seq ? seq : (uint32_t)b->n + 1, (uint64_t)(t_s * 1e9),
              boot ? boot : BOX_BOOT, value, FK_WALL0 + (uint32_t)t_s);
    b->n++;
    return b;
}

static inline box *box_add(box *b, uint8_t type, int32_t value, double t_s)
{
    return box_add_full(b, type, value, t_s, 0, 0, false);
}

static inline box *both_ok(box *b)
{
    box_add(b, FK_SENSOR_OK, 0, 200.0);
    return box_add(b, FK_SENSOR_OK, 1, 201.0);
}

static inline void box_write(box *b)
{
    fk_write_segment(b->dir, 1, b->recs, (size_t)b->n, NULL, 0);
}

/* live_dir NULL: the box's own dir counts as the live one. */
static inline void box_snap(box *b, ui_snapshot *s, const char *live_dir)
{
    box_write(b);
    if (ui_snapshot_build(s, b->dir, "bouquetd.service", &b->fm.m, UI_DEFAULT_MAX_RECORDS,
                          live_dir ? live_dir : b->dir) != 0) {
        fprintf(stderr, "ui_snapshot_build: out of memory\n");
        exit(2);
    }
}

static inline void box_free(box *b)
{
    fk_rmtree(b->tmp);
}

static inline const ui_sensor_row *sensor(const ui_snapshot *s, const char *name)
{
    for (int i = 0; i < UI_N_SENSORS; i++)
        if (strcmp(s->sensors[i].name, name) == 0)
            return &s->sensors[i];
    fprintf(stderr, "no sensor %s\n", name);
    exit(2);
}

static inline const ui_proc_row *daemon_row(const ui_snapshot *s, const char *name)
{
    for (int i = 0; i < UI_N_DAEMONS; i++)
        if (strcmp(s->daemons[i].name, name) == 0)
            return &s->daemons[i];
    fprintf(stderr, "no daemon %s\n", name);
    exit(2);
}

static inline bool contains(const char *hay, const char *needle)
{
    return hay && strstr(hay, needle) != NULL;
}

static inline bool near(double a, double b)
{
    return a - b < 1e-6 && b - a < 1e-6;
}

/* ---- a strict JSON validator (RFC 8259), so the tests know the output parses ---- */

static const char *fk_json_value(const char *p, int depth);

static inline const char *fk_ws(const char *p)
{
    while (*p == ' ' || *p == '\n' || *p == '\r' || *p == '\t')
        p++;
    return p;
}

static inline const char *fk_json_string(const char *p)
{
    if (*p++ != '"')
        return NULL;
    while (*p != '"') {
        if ((unsigned char)*p < 0x20)
            return NULL;
        if (*p == '\\') {
            p++;
            if (*p == 'u') {
                for (int i = 1; i <= 4; i++)
                    if (!strchr("0123456789abcdefABCDEF", p[i]) || p[i] == '\0')
                        return NULL;
                p += 4;
            } else if (!strchr("\"\\/bfnrt", *p) || *p == '\0') {
                return NULL;
            }
        }
        p++;
    }
    return p + 1;
}

static inline const char *fk_json_number(const char *p)
{
    if (*p == '-')
        p++;
    if (*p == '0')
        p++;
    else if (*p >= '1' && *p <= '9')
        while (*p >= '0' && *p <= '9')
            p++;
    else
        return NULL;
    if (*p == '.') {
        p++;
        if (*p < '0' || *p > '9')
            return NULL;
        while (*p >= '0' && *p <= '9')
            p++;
    }
    if (*p == 'e' || *p == 'E') {
        p++;
        if (*p == '+' || *p == '-')
            p++;
        if (*p < '0' || *p > '9')
            return NULL;
        while (*p >= '0' && *p <= '9')
            p++;
    }
    return p;
}

static const char *fk_json_value(const char *p, int depth)
{
    p = fk_ws(p);
    if (depth > 32)
        return NULL;
    if (*p == '{' || *p == '[') {
        char close = *p == '{' ? '}' : ']';
        bool obj = *p == '{';
        p = fk_ws(p + 1);
        if (*p == close)
            return p + 1;
        for (;;) {
            if (obj) {
                p = fk_json_string(fk_ws(p));
                if (!p)
                    return NULL;
                p = fk_ws(p);
                if (*p++ != ':')
                    return NULL;
            }
            p = fk_json_value(p, depth + 1);
            if (!p)
                return NULL;
            p = fk_ws(p);
            if (*p == close)
                return p + 1;
            if (*p++ != ',')
                return NULL;
        }
    }
    if (*p == '"')
        return fk_json_string(p);
    if (strncmp(p, "true", 4) == 0)
        return p + 4;
    if (strncmp(p, "false", 5) == 0)
        return p + 5;
    if (strncmp(p, "null", 4) == 0)
        return p + 4;
    return fk_json_number(p);
}

static inline bool fk_json_valid(const char *text)
{
    const char *end = text ? fk_json_value(text, 0) : NULL;
    return end && *fk_ws(end) == '\0';
}

/* The values of every "key": "..." in order, written into out (one per line). */
static inline void fk_json_strings(const char *text, const char *key, char *out, size_t len)
{
    char pat[64];
    size_t n = 0;

    fk_fmt(pat, sizeof pat, "\"%s\": \"", key);
    out[0] = '\0';
    for (const char *p = strstr(text, pat); p; p = strstr(p, pat)) {
        const char *v = p + strlen(pat), *e = strchr(v, '"');
        if (!e || n + (size_t)(e - v) + 2 >= len)
            break;
        memcpy(out + n, v, (size_t)(e - v));
        n += (size_t)(e - v);
        out[n++] = '\n';
        out[n] = '\0';
        p = e;
    }
}

static inline int fk_count(const char *hay, const char *needle)
{
    int n = 0;
    for (const char *p = strstr(hay, needle); p; p = strstr(p + 1, needle))
        n++;
    return n;
}

#endif
