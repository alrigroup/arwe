/*
 * Copyright (c) ALRIGROUP and its affiliates.
 *
 * This code is licensed under the ARGLR - ALRI GROUP LICENSE RESERVED
 * found in the LICENSE file in the root directory of this source tree
 * and at: https://github.com/alrigroup/licenses/tree/main
 */

/* getuid() é POSIX; declarado explicitamente para manter -std=c11 estrito. */
#define _POSIX_C_SOURCE 200809L

#include "arwe_api.h"
#include "arwe_http.h"
#include "aros_hal.h"
#include "ar_ipc.h"

#include <sys/types.h>
#include <stdatomic.h>
#include <unistd.h>

#ifndef AROS_HAL_IO_ABI_VERSION
#define AROS_HAL_IO_ABI_VERSION 1U
typedef struct ar_iovec {
    const void *iov_base;
    size_t      iov_len;
} ar_iovec_t;
int     ar_cpu_online_count(void);
ssize_t ar_socket_writev(int fd, const ar_iovec_t *iov, int iovcnt);
int     ar_eventfd_create(void);
int     ar_eventfd_notify(int evfd);
#endif

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ARWE_API_MAX_ROUTES      128
#define ARWE_API_MAX_MIDDLEWARES 32
#define ARWE_API_MAX_PARAMS      16
#define ARWE_API_MAX_RESP_HDRS   16
#define ARWE_API_MAX_CONNS       512
#define ARWE_API_RING_SIZE       1024
#define ARWE_API_MAX_BIZ_WORKERS 32

typedef struct {
    char method[16];
    char pattern[256];
    arwe_api_handler_fn handler;
    void *user_data;
} arwe_api_route_entry_t;

typedef struct {
    char prefix[256];
    arwe_api_middleware_fn mw;
    void *user_data;
} arwe_api_mw_entry_t;

typedef struct {
    const char *name;
    size_t name_len;
    const char *val;
    size_t val_len;
} arwe_ctx_param_t;

typedef struct {
    char name[64];
    char value[256];
} arwe_resp_hdr_t;

struct arwe_ctx {
    arwe_http_req_t req;
    const uint8_t *body;
    size_t body_len;
    uint32_t peer_uid;
    char trace_id[64];

    arwe_ctx_param_t params[ARWE_API_MAX_PARAMS];
    int param_count;

    /* Resposta */
    int replied;
    int status;
    char content_type[128];
    arwe_resp_hdr_t resp_hdrs[ARWE_API_MAX_RESP_HDRS];
    int resp_hdr_count;
    uint8_t *resp_body;
    size_t resp_body_len;
    size_t resp_body_cap;
};

typedef struct {
    int fd;
    uint32_t peer_uid;
    char rbuf[ARWE_HTTP_MAX_REQUEST];
    size_t rlen;
    int in_flight;
    struct arwe_ctx ctx;
} arwe_api_conn_t;

typedef struct {
    arwe_app_t *app;
    arwe_api_options_t opts;
    arwe_api_route_entry_t routes[ARWE_API_MAX_ROUTES];
    int route_count;
    arwe_api_mw_entry_t mws[ARWE_API_MAX_MIDDLEWARES];
    int mw_count;

    atomic_int running;
    int listen_fd;
    int evfd;
    void *poll;

    arwe_api_conn_t conns[ARWE_API_MAX_CONNS];

    /* Ring buffer para biz_workers */
    void *ring_mutex;
    void *ring_cond;
    int ring[ARWE_API_RING_SIZE];
    int ring_head;
    int ring_tail;
    int ring_count;

    void *done_mutex;
    int done_ring[ARWE_API_RING_SIZE];
    int done_head;
    int done_tail;
    int done_count;

    void *workers[ARWE_API_MAX_BIZ_WORKERS];
    uint32_t worker_count;
    ar_ipc_acl_registry_t acl;
} arwe_api_state_t;

/* Estado global associado ao app (1 instância por processo ARWE Server) */
static arwe_api_state_t *g_api_state = NULL;

static arwe_api_state_t *get_or_create_state(arwe_app_t *app) {
    if (!app) return NULL;
    if (!g_api_state || g_api_state->app != app) {
        /* Nunca liberar estado de um servidor em execução (UAF). */
        if (g_api_state) {
            if (atomic_load(&g_api_state->running)) return NULL;
            free(g_api_state);
        }
        g_api_state = (arwe_api_state_t *)calloc(1, sizeof(arwe_api_state_t));
        if (!g_api_state) return NULL;
        g_api_state->app = app;
        g_api_state->listen_fd = -1;
        g_api_state->evfd = -1;
        atomic_init(&g_api_state->running, 0);
        g_api_state->opts.struct_version = ARWE_SERVER_API_ABI_VERSION;
        g_api_state->opts.struct_size = (uint32_t)sizeof(arwe_api_options_t);
        g_api_state->opts.max_body_bytes = ARWE_API_MAX_BODY_DEFAULT;
        g_api_state->opts.header_timeout_ms = 10000;
        for (int i = 0; i < ARWE_API_MAX_CONNS; i++) {
            g_api_state->conns[i].fd = -1;
        }
    }
    return g_api_state;
}

int arwe_api_configure(arwe_app_t *app, const arwe_api_options_t *opts) {
    if (!app || !opts) return -1;
    if (opts->struct_version != ARWE_SERVER_API_ABI_VERSION ||
        opts->struct_size != sizeof(arwe_api_options_t)) {
        return -1;
    }
    arwe_api_state_t *st = get_or_create_state(app);
    if (!st) return -1;
    st->opts = *opts;
    if (st->opts.max_body_bytes == 0) {
        st->opts.max_body_bytes = ARWE_API_MAX_BODY_DEFAULT;
    }
    return 0;
}

int arwe_api_use(arwe_app_t *app, const char *prefix, arwe_api_middleware_fn mw, void *user_data) {
    if (!app || !mw) return -1;
    const char *pfx = prefix ? prefix : "/";
    arwe_api_state_t *st = get_or_create_state(app);
    if (!st || st->mw_count >= ARWE_API_MAX_MIDDLEWARES) return -1;
    if (strlen(pfx) >= sizeof(st->mws[0].prefix)) return -1;
    arwe_api_mw_entry_t *e = &st->mws[st->mw_count++];
    snprintf(e->prefix, sizeof(e->prefix), "%s", pfx);
    e->mw = mw;
    e->user_data = user_data;
    return 0;
}

int arwe_api_route(arwe_app_t *app, const char *method, const char *pattern,
                   arwe_api_handler_fn handler, void *user_data) {
    if (!app || !method || !pattern || !handler) return -1;
    arwe_api_state_t *st = get_or_create_state(app);
    if (!st || st->route_count >= ARWE_API_MAX_ROUTES) return -1;
    if (strlen(method) >= sizeof(st->routes[0].method) ||
        strlen(pattern) >= sizeof(st->routes[0].pattern)) {
        return -1;
    }
    arwe_api_route_entry_t *r = &st->routes[st->route_count++];
    snprintf(r->method, sizeof(r->method), "%s", method);
    snprintf(r->pattern, sizeof(r->pattern), "%s", pattern);
    r->handler = handler;
    r->user_data = user_data;
    return 0;
}

int arwe_api_get(arwe_app_t *app, const char *pattern, arwe_api_handler_fn h, void *ud) {
    return arwe_api_route(app, "GET", pattern, h, ud);
}

int arwe_api_post(arwe_app_t *app, const char *pattern, arwe_api_handler_fn h, void *ud) {
    return arwe_api_route(app, "POST", pattern, h, ud);
}

int arwe_api_put(arwe_app_t *app, const char *pattern, arwe_api_handler_fn h, void *ud) {
    return arwe_api_route(app, "PUT", pattern, h, ud);
}

int arwe_api_delete(arwe_app_t *app, const char *pattern, arwe_api_handler_fn h, void *ud) {
    return arwe_api_route(app, "DELETE", pattern, h, ud);
}

/* ------------------------------------------------------------------ */
/* Contexto (Zero-Copy Slices)                                        */
/* ------------------------------------------------------------------ */

const char *arwe_ctx_method(const arwe_ctx_t *ctx, size_t *out_len) {
    if (!ctx) { if (out_len) *out_len = 0; return NULL; }
    if (out_len) *out_len = ctx->req.method_len;
    return ctx->req.method;
}

const char *arwe_ctx_path(const arwe_ctx_t *ctx, size_t *out_len) {
    if (!ctx) { if (out_len) *out_len = 0; return NULL; }
    if (out_len) *out_len = ctx->req.path_len;
    return ctx->req.path;
}

const char *arwe_ctx_param(const arwe_ctx_t *ctx, const char *name, size_t *out_len) {
    if (!ctx || !name) { if (out_len) *out_len = 0; return NULL; }
    size_t nlen = strlen(name);
    for (int i = 0; i < ctx->param_count; i++) {
        if (ctx->params[i].name_len == nlen &&
            memcmp(ctx->params[i].name, name, nlen) == 0) {
            if (out_len) *out_len = ctx->params[i].val_len;
            return ctx->params[i].val;
        }
    }
    if (out_len) *out_len = 0;
    return NULL;
}

const char *arwe_ctx_query(const arwe_ctx_t *ctx, const char *key, size_t *out_len) {
    if (!ctx || !key || !ctx->req.query || ctx->req.query_len == 0) {
        if (out_len) *out_len = 0;
        return NULL;
    }
    size_t klen = strlen(key);
    const char *q = ctx->req.query;
    size_t qlen = ctx->req.query_len;
    size_t i = 0;
    while (i < qlen) {
        size_t amp = i;
        while (amp < qlen && q[amp] != '&') amp++;
        size_t eq = i;
        while (eq < amp && q[eq] != '=') eq++;
        if (eq - i == klen && memcmp(q + i, key, klen) == 0) {
            if (eq < amp) {
                if (out_len) *out_len = amp - (eq + 1);
                return q + eq + 1;
            } else {
                if (out_len) *out_len = 0;
                return q + eq;
            }
        }
        i = amp + 1;
    }
    if (out_len) *out_len = 0;
    return NULL;
}

static int ascii_eq_ci(const char *a, size_t alen, const char *b, size_t blen) {
    if (alen != blen) return 0;
    for (size_t i = 0; i < alen; i++) {
        char ca = a[i];
        char cb = b[i];
        if (ca >= 'A' && ca <= 'Z') ca = (char)(ca + ('a' - 'A'));
        if (cb >= 'A' && cb <= 'Z') cb = (char)(cb + ('a' - 'A'));
        if (ca != cb) return 0;
    }
    return 1;
}

const char *arwe_ctx_header(const arwe_ctx_t *ctx, const char *name, size_t *out_len) {
    if (!ctx || !name) { if (out_len) *out_len = 0; return NULL; }
    size_t nlen = strlen(name);
    for (int i = 0; i < ctx->req.header_count; i++) {
        if (ascii_eq_ci(ctx->req.headers[i].name, ctx->req.headers[i].name_len, name, nlen)) {
            if (out_len) *out_len = ctx->req.headers[i].value_len;
            return ctx->req.headers[i].value;
        }
    }
    if (out_len) *out_len = 0;
    return NULL;
}

const uint8_t *arwe_ctx_body(const arwe_ctx_t *ctx, size_t *out_len) {
    if (!ctx) { if (out_len) *out_len = 0; return NULL; }
    if (out_len) *out_len = ctx->body_len;
    return ctx->body;
}

const char *arwe_ctx_trace_id(const arwe_ctx_t *ctx) {
    return ctx ? ctx->trace_id : "";
}

uint32_t arwe_ctx_peer_uid(const arwe_ctx_t *ctx) {
    return ctx ? ctx->peer_uid : (uint32_t)-1;
}

/* ------------------------------------------------------------------ */
/* Resposta Blindada (Anti-CRLF Injection)                            */
/* ------------------------------------------------------------------ */

static int has_crlf(const char *s) {
    if (!s) return 0;
    for (const char *p = s; *p; p++) {
        if (*p == '\r' || *p == '\n') return 1;
    }
    return 0;
}

int arwe_ctx_set_header(arwe_ctx_t *ctx, const char *name, const char *value) {
    if (!ctx || !name || !value) return -1;
    if (has_crlf(name) || has_crlf(value)) return -1;
    if (ctx->resp_hdr_count >= ARWE_API_MAX_RESP_HDRS) return -1;
    arwe_resp_hdr_t *h = &ctx->resp_hdrs[ctx->resp_hdr_count++];
    snprintf(h->name, sizeof(h->name), "%s", name);
    snprintf(h->value, sizeof(h->value), "%s", value);
    return 0;
}

int arwe_ctx_reply_bytes(arwe_ctx_t *ctx, int status, const char *content_type,
                         const void *body, size_t body_len) {
    if (!ctx || status < 100 || status > 599) return -1;
    if (content_type && has_crlf(content_type)) return -1;
    ctx->status = status;
    snprintf(ctx->content_type, sizeof(ctx->content_type), "%s",
             content_type ? content_type : "application/octet-stream");
    if (body && body_len > 0) {
        if (body_len > ctx->resp_body_cap) {
            uint8_t *nb = (uint8_t *)realloc(ctx->resp_body, body_len);
            if (!nb) return -1;
            ctx->resp_body = nb;
            ctx->resp_body_cap = body_len;
        }
        memcpy(ctx->resp_body, body, body_len);
        ctx->resp_body_len = body_len;
    } else {
        ctx->resp_body_len = 0;
    }
    ctx->replied = 1;
    return 0;
}

int arwe_ctx_reply_json(arwe_ctx_t *ctx, int status, const char *json_utf8, size_t json_len) {
    return arwe_ctx_reply_bytes(ctx, status, "application/json; charset=utf-8",
                                json_utf8, json_len);
}

int arwe_ctx_reply_error(arwe_ctx_t *ctx, int status, const char *code, const char *message) {
    char buf[512];
    int n = snprintf(buf, sizeof(buf), "{\"error\":\"%s\",\"message\":\"%s\"}",
                     code ? code : "error", message ? message : "request failed");
    if (n < 0) n = 0;
    if ((size_t)n >= sizeof(buf)) n = (int)sizeof(buf) - 1;
    return arwe_ctx_reply_json(ctx, status, buf, (size_t)n);
}

/* ------------------------------------------------------------------ */
/* Route Matching & Dispatch                                          */
/* ------------------------------------------------------------------ */

static int match_route_pattern(const char *pattern, const char *path, size_t path_len,
                               arwe_ctx_t *ctx) {
    const char *p = pattern;
    const char *s = path;
    const char *s_end = path + path_len;
    ctx->param_count = 0;

    while (*p && s < s_end) {
        if (*p == ':') {
            p++;
            const char *pname = p;
            while (*p && *p != '/') p++;
            size_t pname_len = (size_t)(p - pname);

            const char *sval = s;
            while (s < s_end && *s != '/') s++;
            size_t sval_len = (size_t)(s - sval);
            if (sval_len == 0) return 0;

            if (ctx->param_count < ARWE_API_MAX_PARAMS) {
                arwe_ctx_param_t *pm = &ctx->params[ctx->param_count++];
                pm->name = pname;
                pm->name_len = pname_len;
                pm->val = sval;
                pm->val_len = sval_len;
            }
        } else {
            if (*p != *s) return 0;
            p++;
            s++;
        }
    }
    return (*p == '\0' && s == s_end);
}

static void dispatch_ctx(arwe_api_state_t *st, arwe_ctx_t *ctx) {
    ctx->replied = 0;
    ctx->resp_hdr_count = 0;
    ctx->resp_body_len = 0;

    /* Extract X-ALRI-Trace-ID if present */
    size_t tid_len = 0;
    const char *tid = arwe_ctx_header(ctx, "X-ALRI-Trace-ID", &tid_len);
    if (tid && tid_len > 0) {
        size_t cp = tid_len < sizeof(ctx->trace_id) - 1 ? tid_len : sizeof(ctx->trace_id) - 1;
        memcpy(ctx->trace_id, tid, cp);
        ctx->trace_id[cp] = '\0';
    } else {
        ctx->trace_id[0] = '\0';
    }

    /* Middlewares */
    for (int i = 0; i < st->mw_count; i++) {
        size_t plen = strlen(st->mws[i].prefix);
        if (ctx->req.path_len >= plen &&
            memcmp(ctx->req.path, st->mws[i].prefix, plen) == 0) {
            if (st->mws[i].mw(ctx, st->mws[i].user_data) != 0) {
                if (!ctx->replied) {
                    arwe_ctx_reply_error(ctx, 403, "forbidden", "blocked by middleware");
                }
                return;
            }
        }
    }

    /* Routes */
    for (int i = 0; i < st->route_count; i++) {
        arwe_api_route_entry_t *r = &st->routes[i];
        if (ctx->req.method_len == strlen(r->method) &&
            memcmp(ctx->req.method, r->method, ctx->req.method_len) == 0 &&
            match_route_pattern(r->pattern, ctx->req.path, ctx->req.path_len, ctx)) {
            r->handler(ctx, r->user_data);
            if (!ctx->replied) {
                arwe_ctx_reply_bytes(ctx, 204, "text/plain", NULL, 0);
            }
            return;
        }
    }

    arwe_ctx_reply_error(ctx, 404, "not_found", "route not found");
}

/* ------------------------------------------------------------------ */
/* Business Worker Pool + ArPoll AF_UNIX                              */
/* ------------------------------------------------------------------ */

static void *biz_worker_fn(void *arg) {
    arwe_api_state_t *st = (arwe_api_state_t *)arg;
    while (atomic_load(&st->running)) {
        ar_mutex_lock(st->ring_mutex);
        while (st->ring_count == 0 && atomic_load(&st->running)) {
            ar_cond_wait(st->ring_cond, st->ring_mutex);
        }
        if (!atomic_load(&st->running)) {
            ar_mutex_unlock(st->ring_mutex);
            break;
        }
        int slot = st->ring[st->ring_head];
        st->ring_head = (st->ring_head + 1) % ARWE_API_RING_SIZE;
        st->ring_count--;
        ar_mutex_unlock(st->ring_mutex);

        dispatch_ctx(st, &st->conns[slot].ctx);

        ar_mutex_lock(st->done_mutex);
        if (st->done_count < ARWE_API_RING_SIZE) {
            st->done_ring[st->done_tail] = slot;
            st->done_tail = (st->done_tail + 1) % ARWE_API_RING_SIZE;
            st->done_count++;
        }
        ar_mutex_unlock(st->done_mutex);

        ar_eventfd_notify(st->evfd);
    }
    return NULL;
}

static const char *status_text(int status) {
    switch (status) {
        case 200: return "OK";
        case 201: return "Created";
        case 202: return "Accepted";
        case 204: return "No Content";
        case 301: return "Moved Permanently";
        case 302: return "Found";
        case 304: return "Not Modified";
        case 400: return "Bad Request";
        case 401: return "Unauthorized";
        case 403: return "Forbidden";
        case 404: return "Not Found";
        case 405: return "Method Not Allowed";
        case 409: return "Conflict";
        case 413: return "Payload Too Large";
        case 422: return "Unprocessable Entity";
        case 429: return "Too Many Requests";
        case 500: return "Internal Server Error";
        case 503: return "Service Unavailable";
        default: return (status >= 200 && status < 300) ? "OK" : "Error";
    }
}

static int send_ctx_response(int fd, const arwe_ctx_t *ctx) {
    char hbuf[2048];
    int pos = snprintf(hbuf, sizeof(hbuf),
                       "HTTP/1.1 %d %s\r\n"
                       "Content-Type: %s\r\n"
                       "Content-Length: %zu\r\n"
                       "Connection: keep-alive\r\n",
                       ctx->status, status_text(ctx->status),
                       ctx->content_type, ctx->resp_body_len);
    if (pos < 0) pos = 0;
    if ((size_t)pos >= sizeof(hbuf)) pos = (int)sizeof(hbuf) - 1;
    for (int i = 0; i < ctx->resp_hdr_count && (size_t)pos < sizeof(hbuf) - 4; i++) {
        int n = snprintf(hbuf + pos, sizeof(hbuf) - (size_t)pos, "%s: %s\r\n",
                         ctx->resp_hdrs[i].name, ctx->resp_hdrs[i].value);
        if (n > 0) pos += n;
        if ((size_t)pos >= sizeof(hbuf)) pos = (int)sizeof(hbuf) - 1;
    }
    if ((size_t)pos < sizeof(hbuf) - 2) {
        hbuf[pos++] = '\r';
        hbuf[pos++] = '\n';
    }
    ar_iovec_t iov[2];
    int iovcnt = 1;
    size_t total = (size_t)pos;
    iov[0].iov_base = hbuf;
    iov[0].iov_len = (size_t)pos;
    if (ctx->resp_body && ctx->resp_body_len > 0) {
        iov[1].iov_base = ctx->resp_body;
        iov[1].iov_len = ctx->resp_body_len;
        iovcnt = 2;
        total += ctx->resp_body_len;
    }
    ssize_t n = ar_socket_writev(fd, iov, iovcnt);
    /* Short write/EAGAIN (SO_SNDTIMEO) = cliente não drena: fail-closed. */
    if (n < 0 || (size_t)n != total) return -1;
    return 0;
}

/* Path AF_UNIX default: /run/alrios/arws/<app>.sock, com o nome da app
 * sanitizado (nunca permite '/', '..' ou separadores vindos do config). */
static void api_default_sock_path(char *out, size_t cap, const char *app_name) {
    if (!out || cap == 0) return;
    int w = snprintf(out, cap, "/run/alrios/arws/");
    if (w < 0 || (size_t)w >= cap) { out[cap - 1] = '\0'; return; }
    const char *p = (app_name && app_name[0]) ? app_name : "arwe";
    for (; *p; p++) {
        if ((size_t)w + 6 >= cap) break;
        char c = *p;
        int ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                 (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
        out[w++] = ok ? c : '_';
    }
    if ((size_t)w + 6 <= cap) {
        memcpy(out + w, ".sock", 6);
    } else {
        out[cap - 1] = '\0';
    }
}

int arwe_api_start(arwe_app_t *app) {
    arwe_api_state_t *st = get_or_create_state(app);
    if (!st) return -1;

    char default_sock[128];
    const char *sock_path = st->opts.unix_sock_path;
    if (!sock_path || !sock_path[0]) {
        api_default_sock_path(default_sock, sizeof(default_sock), arwe_app_name(app));
        sock_path = default_sock;
    }

    st->listen_fd = ar_ipc_unix_server_start(sock_path);
    if (st->listen_fd < 0) return -1;

    st->evfd = ar_eventfd_create();
    st->poll = ar_poll_create();
    if (st->evfd < 0 || !st->poll) {
        ar_socket_close(st->listen_fd);
        st->listen_fd = -1;
        return -1;
    }

    if (ar_poll_add(st->poll, st->listen_fd, 1, NULL) < 0 ||
        ar_poll_add(st->poll, st->evfd, 1, NULL) < 0) {
        ar_poll_destroy(st->poll);
        st->poll = NULL;
        ar_socket_close(st->evfd);
        ar_socket_close(st->listen_fd);
        st->evfd = -1;
        st->listen_fd = -1;
        return -1;
    }

    st->ring_mutex = ar_mutex_create();
    st->ring_cond = ar_cond_create();
    st->done_mutex = ar_mutex_create();
    ar_ipc_acl_init(&st->acl);
    static const char *const k_api_svcs[1] = { "arwe-api" };
    int acl_ok = (ar_ipc_acl_register_app(&st->acl, (uint32_t)getuid(), "arwe",
                                          k_api_svcs, 1) == 0);
    if (!st->ring_mutex || !st->ring_cond || !st->done_mutex || !acl_ok) {
        if (st->ring_mutex) ar_mutex_destroy(st->ring_mutex);
        if (st->ring_cond) ar_cond_destroy(st->ring_cond);
        if (st->done_mutex) ar_mutex_destroy(st->done_mutex);
        st->ring_mutex = st->ring_cond = st->done_mutex = NULL;
        ar_poll_destroy(st->poll);
        st->poll = NULL;
        ar_socket_close(st->evfd);
        ar_socket_close(st->listen_fd);
        st->evfd = -1;
        st->listen_fd = -1;
        return -1;
    }

    atomic_store(&st->running, 1);

    uint32_t nw = st->opts.biz_workers;
    if (nw == 0) {
        int cpus = ar_cpu_online_count();
        nw = (uint32_t)(cpus > 0 ? cpus * 2 : 4);
    }
    if (nw > ARWE_API_MAX_BIZ_WORKERS) nw = ARWE_API_MAX_BIZ_WORKERS;
    st->worker_count = nw;
    for (uint32_t i = 0; i < nw; i++) {
        st->workers[i] = ar_thread_create(biz_worker_fn, st);
    }

    ArPollEvent evs[64];
    while (atomic_load(&st->running)) {
        int n = ar_poll_wait(st->poll, evs, 64, 100);
        for (int i = 0; i < n; i++) {
            if (evs[i].fd == st->listen_fd) {
                uint32_t uid = 0, pid = 0;
                int cfd = ar_ipc_unix_accept_authenticated(st->listen_fd, "arwe-api",
                                                           &st->acl, &uid, &pid);
                if (cfd >= 0) {
                    int slot = -1;
                    for (int k = 0; k < ARWE_API_MAX_CONNS; k++) {
                        if (st->conns[k].fd < 0) { slot = k; break; }
                    }
                    if (slot < 0) {
                        ar_socket_close(cfd);
                    } else {
                        int tsec = (int)(st->opts.header_timeout_ms / 1000);
                        if (tsec <= 0) tsec = 1;
                        ar_socket_set_timeouts(cfd, tsec);
                        st->conns[slot].fd = cfd;
                        st->conns[slot].peer_uid = uid;
                        st->conns[slot].rlen = 0;
                        st->conns[slot].in_flight = 0;
                        if (ar_poll_add(st->poll, cfd, 1, NULL) < 0) {
                            ar_socket_close(cfd);
                            st->conns[slot].fd = -1;
                        }
                    }
                }
            } else if (evs[i].fd == st->evfd) {
                uint64_t ev_val = 0;
                (void)ar_socket_recv(st->evfd, &ev_val, sizeof(ev_val));
                ar_mutex_lock(st->done_mutex);
                while (st->done_count > 0) {
                    int slot = st->done_ring[st->done_head];
                    st->done_head = (st->done_head + 1) % ARWE_API_RING_SIZE;
                    st->done_count--;
                    ar_mutex_unlock(st->done_mutex);

                    if (st->conns[slot].fd >= 0) {
                        if (send_ctx_response(st->conns[slot].fd, &st->conns[slot].ctx) < 0) {
                            ar_poll_remove(st->poll, st->conns[slot].fd);
                            ar_socket_close(st->conns[slot].fd);
                            st->conns[slot].fd = -1;
                        }
                        st->conns[slot].rlen = 0;
                        st->conns[slot].in_flight = 0;
                    }
                    ar_mutex_lock(st->done_mutex);
                }
                ar_mutex_unlock(st->done_mutex);
            } else {
                int cfd = evs[i].fd;
                int slot = -1;
                for (int k = 0; k < ARWE_API_MAX_CONNS; k++) {
                    if (st->conns[k].fd == cfd) { slot = k; break; }
                }
                if (slot < 0) continue;
                arwe_api_conn_t *c = &st->conns[slot];
                int r = ar_socket_recv(cfd, c->rbuf + c->rlen, sizeof(c->rbuf) - c->rlen);
                if (r <= 0) {
                    ar_poll_remove(st->poll, cfd);
                    ar_socket_close(cfd);
                    c->fd = -1;
                    continue;
                }
                c->rlen += (size_t)r;
                int pst = arwe_http_parse(&c->ctx.req, c->rbuf, c->rlen);
                if (pst == 1 && !c->in_flight) {
                    c->ctx.peer_uid = c->peer_uid;
                    c->ctx.body = (const uint8_t *)(c->rbuf + c->ctx.req.header_end);
                    c->ctx.body_len = c->rlen - c->ctx.req.header_end;
                    c->in_flight = 1;
                    int overloaded = 0;
                    ar_mutex_lock(st->ring_mutex);
                    if (st->ring_count < ARWE_API_RING_SIZE) {
                        st->ring[st->ring_tail] = slot;
                        st->ring_tail = (st->ring_tail + 1) % ARWE_API_RING_SIZE;
                        st->ring_count++;
                        ar_cond_signal(st->ring_cond);
                    } else {
                        overloaded = 1; /* fail-closed: sem fila, sem handoff */
                    }
                    ar_mutex_unlock(st->ring_mutex);
                    if (overloaded) {
                        ar_poll_remove(st->poll, cfd);
                        ar_socket_close(cfd);
                        c->fd = -1;
                        c->in_flight = 0;
                        c->rlen = 0;
                    }
                }
            }
        }
    }

    /* Shutdown: nenhum worker pode tocar no estado depois do join. */
    for (uint32_t i = 0; i < st->worker_count; i++) {
        if (st->workers[i]) {
            ar_thread_join(st->workers[i]);
            st->workers[i] = NULL;
        }
    }
    st->worker_count = 0;

    for (int i = 0; i < ARWE_API_MAX_CONNS; i++) {
        if (st->conns[i].fd >= 0) {
            ar_poll_remove(st->poll, st->conns[i].fd);
            ar_socket_close(st->conns[i].fd);
            st->conns[i].fd = -1;
        }
        free(st->conns[i].ctx.resp_body);
        st->conns[i].ctx.resp_body = NULL;
        st->conns[i].ctx.resp_body_cap = 0;
        st->conns[i].ctx.resp_body_len = 0;
    }

    if (st->poll) ar_poll_destroy(st->poll);
    if (st->listen_fd >= 0) ar_socket_close(st->listen_fd);
    if (st->evfd >= 0) ar_socket_close(st->evfd);
    if (st->ring_mutex) ar_mutex_destroy(st->ring_mutex);
    if (st->ring_cond) ar_cond_destroy(st->ring_cond);
    if (st->done_mutex) ar_mutex_destroy(st->done_mutex);
    free(st);
    g_api_state = NULL;
    return 0;
}

void arwe_api_stop(arwe_app_t *app) {
    arwe_api_state_t *st = g_api_state;
    if (!st || (app && st->app != app)) return;
    atomic_store(&st->running, 0);
    if (st->ring_cond) {
        for (uint32_t i = 0; i < st->worker_count; i++) {
            ar_cond_signal(st->ring_cond);
        }
    }
    if (st->evfd >= 0) ar_eventfd_notify(st->evfd);
    /* Sem event loop ativo (nunca iniciado ou já encerrado): libera aqui.
     * Se estiver rodando, o epílogo de arwe_api_start() faz a limpeza. */
    if (!st->poll && st->listen_fd < 0) {
        free(st);
        g_api_state = NULL;
    }
}
