#ifndef BOUQUET_WEB_H
#define BOUQUET_WEB_H

/*
 * bouquet_web: the bouquet box's read-only LAN status page (bouquet_web.c is
 * the product's only networking code; see the comment at its top).
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "uimodel.h"

#define WEB_DEFAULT_PORT  8370
#define WEB_DEFAULT_ALLOW "127.0.0.0/8,::1/128,169.254.0.0/16,fe80::/10,10.0.0.0/8,172.16.0.0/12," \
                          "192.168.0.0/16,fc00::/7"
#define WEB_REFRESH_S     5
#define WEB_CACHE_S       2.0
#define WEB_HEARTBEAT_S   3600.0
#define WEB_CONN_TIMEOUT_MS 5000 /* a stalled client cannot hold the server longer */
#define WEB_MAX_NETS      32

typedef struct {
    int           family; /* 4 or 6 */
    unsigned char addr[16];
    int           prefix;
} web_net;

typedef void (*web_log_fn)(void *ctx, const char *line);
typedef int (*web_build_fn)(ui_snapshot *s, const char *data_dir, const char *unit, ui_machine *m,
                            size_t max_records, const char *live_dir);

typedef struct {
    int          fd; /* listening socket, -1 when closed */
    web_net      allow[WEB_MAX_NETS];
    int          n_allow;
    const char  *data_dir;
    const char  *unit;
    const char  *live_dir;
    ui_machine  *machine;
    int          refresh_s;
    double       cache_s;
    double       heartbeat_s;
    size_t       max_records;
    web_log_fn   log;
    void        *log_ctx;
    web_build_fn build; /* ui_snapshot_build; tests inject failures */
    uint64_t     requests, rejected, errors;
    double       started, next_beat; /* CLOCK_MONOTONIC seconds */
    ui_snapshot *snap;               /* the cached snapshot, or NULL */
    double       snap_at;
} web_server;

/* Comma-separated CIDR list. Returns how many, or -1 with err saying why. */
int web_parse_allow(const char *text, web_net *out, int max, char *err, size_t errlen);
/* True if the textual address (IPv4, IPv6, IPv4-mapped IPv6) is in one of the nets. */
bool web_allowed(const char *addr, const web_net *nets, int n);

/* Defaults: the live data dir, bouquetd.service, the real build, logging to stderr. */
void web_init(web_server *s, ui_machine *m);
/* Listens on an IPv4 address (numeric only: no name lookups). Port 0 picks one. */
int web_listen(web_server *s, const char *bind_addr, int port, char *err, size_t errlen);
int web_port(const web_server *s);
/* Waits up to timeout_ms for a client, serves at most one, then runs the heartbeat check. */
void web_step(web_server *s, int timeout_ms);
/* The hourly heartbeat line, when it is due. */
void web_service_actions(web_server *s);
/* One snapshot at start, so a permission or path problem shows in the journal at once. */
void web_self_test(web_server *s);
void web_close(web_server *s);

#endif
