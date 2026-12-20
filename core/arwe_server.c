/*
 * Copyright (c) ALRIGROUP and its affiliates.
 *
 * This code is licensed under the ARGLR - ALRI GROUP LICENSE RESERVED
 * found in the LICENSE file in the root directory of this source tree
 * and at: https://github.com/alrigroup/licenses/tree/main
 */

#include "arwe_server.h"

#include <errno.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <unistd.h>

#include "arwe_http.h"
#include "arwe_pack.h"
#include "aros_hal.h"
#include "ar_ipc.h"
#include "alrios/fd_pass.h"

#ifndef AROS_HAL_IO_ABI_VERSION
#define AROS_HAL_IO_ABI_VERSION 1U
#define AR_MEMFD_SEAL_ALL_IMMUTABLE 0x01U
typedef struct ar_iovec {
    const void *iov_base;
    size_t      iov_len;
} ar_iovec_t;
ssize_t ar_socket_writev(int fd, const ar_iovec_t *iov, int iovcnt);
int     ar_memfd_create_sealed(const char *name, const void *data, size_t len);
#endif

#ifndef AR_IPC_MEMFD_ABI_VERSION
#define IPC_REGISTER_MEMFD       0x28
#define AR_IPC_MEMFD_ABI_VERSION 1U
#define AR_IPC_MEMFD_MAX_SLICES  128U
#define AR_MEMFD_CACHE_NO_STORE  0U
#define AR_MEMFD_CACHE_NO_CACHE  1U
#define AR_MEMFD_CACHE_IMMUTABLE 2U
#pragma pack(push, 1)
typedef struct ar_ipc_memfd_slice {
    char     route_path[128];
    char     content_type[64];
    uint64_t offset;
    uint64_t size;
    uint32_t crc32;
    uint8_t  cache_policy;
    uint8_t  is_notfound_fallback;
    uint16_t reserved;
} ar_ipc_memfd_slice_t;
typedef struct ar_ipc_memfd_manifest {
    uint32_t struct_version;
    uint32_t struct_size;
    char     app_name[64];
    char     route_host[128];
    char     route_mode[16];
    char     rate_limit[32];
    uint64_t total_memfd_size;
    uint32_t slice_count;
    uint32_t flags;
    ar_ipc_memfd_slice_t slices[AR_IPC_MEMFD_MAX_SLICES];
} ar_ipc_memfd_manifest_t;
#pragma pack(pop)
#endif

#define ARWE_HTTP_MAX_REQUEST  (64 * 1024)

/* Estados de uma conexão. */
typedef enum {
    CONN_READING,   /* lendo request (headers+body) */
    CONN_RESPONDING /* enviando resposta */
} arwe_conn_state_t;

typedef struct arwe_conn {
    int   fd;
    arwe_conn_state_t state;
    unsigned char rbuf[ARWE_SERVER_RECV_BUF];
    size_t rlen;
    uint64_t last_active_ms;
    int keep_alive;
    /* estado da resposta em curso */
    const unsigned char *resp_body;
    size_t resp_body_len;
    size_t resp_body_sent;
    char resp_head[1024];
    size_t resp_head_len;
    size_t resp_head_sent;
    struct arwe_conn *next;
} arwe_conn_t;

#define ARWE_SERVER_WORKERS 28
#define ARWE_SERVER_QUEUE_SIZE 16384

typedef struct {
    int fd;
} arwe_work_item_t;

struct arwe_server {
    int listening_fd;
    atomic_int running;
    atomic_int accepting;
    atomic_int stop_requested;
    uint16_t port;
    arwe_route_t routes[ARWE_SERVER_MAX_ROUTES];
    int route_count;
    int route_buckets[256];
    int route_next[ARWE_SERVER_MAX_ROUTES];
    arwe_route_t notfound_route;
    int has_notfound_route;
    void *queue_mutex;
    void *queue_cond;
    arwe_work_item_t queue[ARWE_SERVER_QUEUE_SIZE];
    int queue_head;
    int queue_tail;
    int queue_count;
    void *workers[ARWE_SERVER_WORKERS];
    int cache_busting;
    char **owned_paths;
    int owned_path_count;
    int owned_path_cap;
    uint8_t *owned_htmls[16];
    int owned_html_count;
    char spa_prefixes[16][64];
    int spa_prefix_count;
    int spa_html_route_idx;
    /* Privilege-segmented asset gate (06-privilege-segmented-code-delivery.md) */
    char arauth_host[128];
    int  arauth_port;
    char arauth_token_file[512];
    char auth_login_url[256];
    char auth_public_origin[256];
};

static const char *cache_header(arwe_cache_t c) {
    switch (c) {
        case ARWE_CACHE_IMMUTABLE:
            return "public, max-age=31536000, immutable";
        case ARWE_CACHE_NO_CACHE:
            return "no-cache";
        case ARWE_CACHE_PRIVATE_NO_STORE:
            return "private, no-store";
        default:
            return "no-store";
    }
}

static uint32_t fnv1a_hash(const char *s, size_t len) {
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < len; i++) {
        h ^= (uint8_t)s[i];
        h *= 16777619u;
    }
    return h;
}

/* Equivalente C11 de strdup (POSIX não faz parte do padrão C11 estrito). */
static char *arwe_strdup(const char *src) {
    if (!src) return NULL;
    size_t n = strlen(src) + 1;
    char *p = (char *)malloc(n);
    if (p) memcpy(p, src, n);
    return p;
}

/* Copia `src` para uma área de vida igual à do servidor. Usado por
 * arwe_server_load_arweb() para rotas montadas a partir de nomes de unit,
 * já que arwe_server_add_route() não copia o path. */
static const char *server_own_path(arwe_server_t *s, const char *src) {
    if (!s || !src) return NULL;
    if (s->owned_path_count >= s->owned_path_cap) {
        int ncap = s->owned_path_cap ? s->owned_path_cap * 2 : 32;
        char **np = (char **)realloc(s->owned_paths, (size_t)ncap * sizeof(*np));
        if (!np) return NULL;
        s->owned_paths = np;
        s->owned_path_cap = ncap;
    }
    char *dup = arwe_strdup(src);
    if (!dup) return NULL;
    s->owned_paths[s->owned_path_count++] = dup;
    return dup;
}

arwe_server_t *arwe_server_create(void) {
    arwe_server_t *s = (arwe_server_t *)calloc(1, sizeof(*s));
    if (!s) return NULL;
    atomic_init(&s->running, 0);
    atomic_init(&s->accepting, 0);
    atomic_init(&s->stop_requested, 0);
    s->listening_fd = -1;
    s->spa_html_route_idx = -1;
    s->queue_mutex = ar_mutex_create();
    s->queue_cond = ar_cond_create();
    if (!s->queue_mutex || !s->queue_cond) {
        if (s->queue_mutex) ar_mutex_destroy(s->queue_mutex);
        if (s->queue_cond) ar_cond_destroy(s->queue_cond);
        free(s);
        return NULL;
    }
    for (int i = 0; i < 256; i++) s->route_buckets[i] = -1;
    for (int i = 0; i < ARWE_SERVER_MAX_ROUTES; i++) s->route_next[i] = -1;
    return s;
}

void arwe_server_set_cache_busting(arwe_server_t *s, int enabled) {
    if (s) s->cache_busting = enabled ? 1 : 0;
}

void arwe_server_configure_auth(arwe_server_t *s, const char *arauth_host,
                                int arauth_port, const char *token_file,
                                const char *login_url, const char *public_origin) {
    if (!s) return;
    snprintf(s->arauth_host, sizeof(s->arauth_host), "%s",
             (arauth_host && arauth_host[0]) ? arauth_host : "127.0.0.1");
    s->arauth_port = (arauth_port > 0) ? arauth_port : 9550;
    snprintf(s->arauth_token_file, sizeof(s->arauth_token_file), "%s",
             (token_file && token_file[0]) ? token_file : "/opt/alrios/arcore/data/arapiauth/service-token.key");
    snprintf(s->auth_login_url, sizeof(s->auth_login_url), "%s",
             (login_url && login_url[0]) ? login_url : "https://auth.alrigroup.com/login");
    snprintf(s->auth_public_origin, sizeof(s->auth_public_origin), "%s",
             (public_origin && public_origin[0]) ? public_origin : "");
}

int arwe_server_set_notfound_route(arwe_server_t *s, const arwe_route_t *route) {
    if (!s || !route) return -1;
    s->notfound_route = *route;
    s->has_notfound_route = 1;
    return 0;
}

int arwe_server_add_route(arwe_server_t *s, const char *path,
                          const uint8_t *data, size_t size,
                          const char *content_type, arwe_cache_t cache) {
    if (!s || !path || !data || size == 0) return -1;
    size_t plen = strlen(path);
    uint32_t bucket = fnv1a_hash(path, plen) & 255u;

    /* Evita registrar rotas duplicadas com mesmo path exato */
    for (int idx = s->route_buckets[bucket]; idx >= 0; idx = s->route_next[idx]) {
        if (s->routes[idx].path && strcmp(s->routes[idx].path, path) == 0) {
            s->routes[idx].data = data;
            s->routes[idx].size = size;
            s->routes[idx].content_type = content_type;
            s->routes[idx].cache = cache;
            s->routes[idx].crc32 = arwe_crc32(data, size);
            snprintf(s->routes[idx].etag, sizeof(s->routes[idx].etag), "\"%08x\"", s->routes[idx].crc32);
            return 0;
        }
    }
    if (s->route_count >= ARWE_SERVER_MAX_ROUTES) return -1;
    int new_idx = s->route_count++;
    arwe_route_t *r = &s->routes[new_idx];
    r->path = path;
    r->data = data;
    r->size = size;
    r->content_type = content_type;
    r->cache = cache;
    r->crc32 = arwe_crc32(data, size);
    snprintf(r->etag, sizeof(r->etag), "\"%08x\"", r->crc32);
    s->route_next[new_idx] = s->route_buckets[bucket];
    s->route_buckets[bucket] = new_idx;
    return 0;
}

static uint8_t *rewrite_html_cache_bust(const uint8_t *html, size_t html_len,
                                        const arwe_server_t *s,
                                        size_t *out_len) {
    if (!html || html_len == 0 || !s || !s->cache_busting) return NULL;
    size_t cap = html_len + 1024;
    uint8_t *out = (uint8_t *)malloc(cap);
    if (!out) return NULL;

    size_t pos = 0;
    size_t i = 0;
    while (i < html_len) {
        if ((html[i] == '"' || html[i] == '\'') && i + 2 < html_len && html[i + 1] == '/') {
            char quote = (char)html[i];
            size_t start = i + 1;
            size_t end = start;
            while (end < html_len && html[end] != quote && html[end] != '?' &&
                   html[end] != '#' && html[end] != '\n' && html[end] != '\r') {
                end++;
            }
            size_t plen = end - start;
            const arwe_route_t *matched = NULL;
            if (plen > 1 && end < html_len && html[end] == quote) {
                for (int r = 0; r < s->route_count; r++) {
                    const char *rp = s->routes[r].path;
                    if (!rp) continue;
                    if (s->routes[r].content_type &&
                        strstr(s->routes[r].content_type, "text/html") != NULL) {
                        continue;
                    }
                    if (strlen(rp) == plen && memcmp(rp, html + start, plen) == 0) {
                        matched = &s->routes[r];
                        break;
                    }
                }
            }
            if (matched) {
                char ver[16];
                uint32_t crc = matched->crc32;
                int vlen = snprintf(ver, sizeof(ver), "?v=%08x", crc);
                size_t needed = pos + 1 + plen + (size_t)vlen + 1;
                if (needed > cap) {
                    cap = needed * 2;
                    uint8_t *nb = (uint8_t *)realloc(out, cap);
                    if (!nb) { free(out); return NULL; }
                    out = nb;
                }
                out[pos++] = (uint8_t)quote;
                memcpy(out + pos, html + start, plen);
                pos += plen;
                memcpy(out + pos, ver, (size_t)vlen);
                pos += (size_t)vlen;
                out[pos++] = (uint8_t)quote;
                i = end + 1;
                continue;
            }
        }
        if (pos + 2 > cap) {
            cap *= 2;
            uint8_t *nb = (uint8_t *)realloc(out, cap);
            if (!nb) { free(out); return NULL; }
            out = nb;
        }
        out[pos++] = html[i++];
    }
    *out_len = pos;
    return out;
}

int arwe_server_load_arweb(arwe_server_t *s, const arwe_unit_t *unit,
                           const uint8_t *arweb, size_t arweb_len) {
    if (!s || !unit || !arweb) return -1;
    arwe_pack_section_t views[ARWE_ARWEB_MAX_SECTIONS];
    int n = arwe_pack_index(arweb, arweb_len, views, ARWE_ARWEB_MAX_SECTIONS);
    if (n <= 0) return -1;

    int pre_route_count = s->route_count;
    arwe_cache_t asset_cache = (unit->auth_tier >= 1) ? ARWE_CACHE_PRIVATE_NO_STORE : ARWE_CACHE_IMMUTABLE;
    arwe_cache_t html_cache = (unit->auth_tier >= 1) ? ARWE_CACHE_PRIVATE_NO_STORE : ARWE_CACHE_NO_CACHE;

    char wasm_route[80];
    const char *route = unit->route[0] ? unit->route : "/";
    int is_404_unit = (strcmp(unit->name, "notfound") == 0 ||
                       strcmp(route, "/notfound") == 0 ||
                       strcmp(route, "/404") == 0 ||
                       strcmp(route, "404") == 0);
    const uint8_t *app_html_data = NULL;
    size_t app_html_size = 0;

    for (int i = 0; i < n; i++) {
        if (strcmp(views[i].name, "app.html") == 0) {
            app_html_data = views[i].data;
            app_html_size = views[i].size;
        } else if (strcmp(views[i].name, "mod/main.wasm") == 0) {
            snprintf(wasm_route, sizeof(wasm_route), "/mod/%s.wasm", unit->name);
            arwe_server_add_route(s, "/mod/main.wasm", views[i].data,
                                  views[i].size, "application/wasm",
                                  ARWE_CACHE_IMMUTABLE);
            arwe_server_add_route(s, server_own_path(s, wasm_route), views[i].data, views[i].size,
                                  "application/wasm", ARWE_CACHE_IMMUTABLE);
        } else if (strcmp(views[i].name, "bundle.js") == 0 || strcmp(views[i].name, "main.js") == 0) {
            if (strcmp(route, "/") == 0) {
                char unit_js[128];
                snprintf(unit_js, sizeof(unit_js), "/%s.js", unit->name);
                arwe_server_add_route(s, server_own_path(s, unit_js), views[i].data, views[i].size,
                                      "application/javascript; charset=utf-8", ARWE_CACHE_IMMUTABLE);
                arwe_server_add_route(s, "/bundle.js", views[i].data, views[i].size,
                                      "application/javascript; charset=utf-8", ARWE_CACHE_IMMUTABLE);
                arwe_server_add_route(s, "/main.js", views[i].data, views[i].size,
                                      "application/javascript; charset=utf-8", ARWE_CACHE_IMMUTABLE);
            } else {
                char scoped_js[384];
                snprintf(scoped_js, sizeof(scoped_js), "%s/main.js", route);
                arwe_server_add_route(s, server_own_path(s, scoped_js), views[i].data, views[i].size,
                                      "application/javascript; charset=utf-8", ARWE_CACHE_IMMUTABLE);
                snprintf(scoped_js, sizeof(scoped_js), "%s/%s.js", route, unit->name);
                arwe_server_add_route(s, server_own_path(s, scoped_js), views[i].data, views[i].size,
                                      "application/javascript; charset=utf-8", ARWE_CACHE_IMMUTABLE);
                snprintf(scoped_js, sizeof(scoped_js), "%s/bundle.js", route);
                arwe_server_add_route(s, server_own_path(s, scoped_js), views[i].data, views[i].size,
                                      "application/javascript; charset=utf-8", ARWE_CACHE_IMMUTABLE);
            }
        } else if (strcmp(views[i].name, "main.css") == 0 || strcmp(views[i].name, "style.css") == 0) {
            if (strcmp(route, "/") == 0) {
                char unit_css[128];
                snprintf(unit_css, sizeof(unit_css), "/%s.css", unit->name);
                arwe_server_add_route(s, server_own_path(s, unit_css), views[i].data, views[i].size,
                                      "text/css; charset=utf-8", ARWE_CACHE_IMMUTABLE);
                arwe_server_add_route(s, "/main.css", views[i].data, views[i].size,
                                      "text/css; charset=utf-8", ARWE_CACHE_IMMUTABLE);
                arwe_server_add_route(s, "/style.css", views[i].data, views[i].size,
                                      "text/css; charset=utf-8", ARWE_CACHE_IMMUTABLE);
            } else {
                char scoped_css[384];
                snprintf(scoped_css, sizeof(scoped_css), "%s/main.css", route);
                arwe_server_add_route(s, server_own_path(s, scoped_css), views[i].data, views[i].size,
                                      "text/css; charset=utf-8", ARWE_CACHE_IMMUTABLE);
                snprintf(scoped_css, sizeof(scoped_css), "%s/%s.css", route, unit->name);
                arwe_server_add_route(s, server_own_path(s, scoped_css), views[i].data, views[i].size,
                                      "text/css; charset=utf-8", ARWE_CACHE_IMMUTABLE);
                snprintf(scoped_css, sizeof(scoped_css), "%s/style.css", route);
                arwe_server_add_route(s, server_own_path(s, scoped_css), views[i].data, views[i].size,
                                      "text/css; charset=utf-8", ARWE_CACHE_IMMUTABLE);
            }
        } else if (strcmp(views[i].name, "arwe-engine.js") == 0) {
            if (strcmp(route, "/") == 0) {
                arwe_server_add_route(s, "/arwe-engine.js", views[i].data,
                                      views[i].size,
                                      "application/javascript; charset=utf-8",
                                      ARWE_CACHE_IMMUTABLE);
            } else {
                char scoped_bridge[384];
                snprintf(scoped_bridge, sizeof(scoped_bridge), "%s/arwe-engine.js", route);
                arwe_server_add_route(s, server_own_path(s, scoped_bridge), views[i].data, views[i].size,
                                      "application/javascript; charset=utf-8", ARWE_CACHE_IMMUTABLE);
            }
        } else if (strcmp(views[i].name, "config.arwe") != 0) {
            /* Demais arquivos estáticos empacotados (ex: robots.txt, sitemap.xml, favicon.ico) */
            char static_route[128];
            snprintf(static_route, sizeof(static_route), "/%.*s",
                     (int)(sizeof(static_route) - 2), views[i].name);
            const char *content_type = "application/octet-stream";
            size_t nlen = strlen(views[i].name);
            if (nlen > 4 && strcmp(views[i].name + nlen - 4, ".txt") == 0) {
                content_type = "text/plain; charset=utf-8";
            } else if (nlen > 4 && strcmp(views[i].name + nlen - 4, ".xml") == 0) {
                content_type = "application/xml; charset=utf-8";
            } else if (nlen > 4 && strcmp(views[i].name + nlen - 4, ".ico") == 0) {
                content_type = "image/x-icon";
            } else if (nlen > 4 && strcmp(views[i].name + nlen - 4, ".svg") == 0) {
                content_type = "image/svg+xml";
            } else if (nlen > 4 && strcmp(views[i].name + nlen - 4, ".png") == 0) {
                content_type = "image/png";
            } else if (nlen > 6 && strcmp(views[i].name + nlen - 6, ".woff2") == 0) {
                content_type = "font/woff2";
            } else if (nlen > 5 && strcmp(views[i].name + nlen - 5, ".json") == 0) {
                content_type = "application/json; charset=utf-8";
            } else if ((nlen > 9 && strcmp(views[i].name + nlen - 9, ".manifest") == 0) ||
                       (nlen > 12 && strcmp(views[i].name + nlen - 12, ".webmanifest") == 0)) {
                content_type = "application/manifest+json; charset=utf-8";
            }
            arwe_server_add_route(s, server_own_path(s, static_route), views[i].data,
                                  views[i].size, content_type,
                                  ARWE_CACHE_NO_CACHE);
        }
    }

    /* .arweb cru (F3): o browser busca via ARWE.load + verifica CRC */
    char arweb_route[ARWE_UNIT_MAX_NAME + 16];
    snprintf(arweb_route, sizeof(arweb_route), "/%s.arweb", unit->name);
    arwe_server_add_route(s, server_own_path(s, arweb_route), arweb, arweb_len,
                          "application/octet-stream", ARWE_CACHE_NO_CACHE);

    /* Registra app.html por ultimo para que cache_busting conheca todos os assets montados */
    if (app_html_data && app_html_size > 0) {
        size_t rw_len = 0;
        uint8_t *rw_html = rewrite_html_cache_bust(app_html_data, app_html_size, s, &rw_len);
        if (rw_html && s->owned_html_count < 16) s->owned_htmls[s->owned_html_count++] = rw_html;
        const uint8_t *final_html = rw_html ? rw_html : app_html_data;
        size_t final_len = rw_html ? rw_len : app_html_size;
        if (is_404_unit) {
            arwe_route_t nf;
            nf.path = "/404";
            nf.data = final_html;
            nf.size = final_len;
            nf.content_type = "text/html; charset=utf-8";
            nf.cache = ARWE_CACHE_NO_CACHE;
            arwe_server_set_notfound_route(s, &nf);
            arwe_server_add_route(s, "/notfound", final_html, final_len,
                                  "text/html; charset=utf-8",
                                  ARWE_CACHE_NO_CACHE);
            arwe_server_add_route(s, "/404", final_html, final_len,
                                  "text/html; charset=utf-8",
                                  ARWE_CACHE_NO_CACHE);
        } else {
            arwe_server_add_route(s, server_own_path(s, route), final_html, final_len,
                                  "text/html; charset=utf-8",
                                  html_cache);
            if (strcmp(route, "/") == 0) {
                arwe_server_add_route(s, "/", final_html, final_len,
                                      "text/html; charset=utf-8",
                                      html_cache);
            }
            if (unit->spa_routes[0] != '\0') {
                s->spa_html_route_idx = s->route_count - 1;
                char sbuf[512];
                snprintf(sbuf, sizeof(sbuf), "%s", unit->spa_routes);
                char *sp = sbuf;
                while (*sp) {
                    while (*sp == ' ' || *sp == '\t' || *sp == ',') sp++;
                    if (!*sp) break;
                    char *tok = sp;
                    while (*sp && *sp != ' ' && *sp != '\t' && *sp != ',') sp++;
                    char saved = *sp;
                    *sp = '\0';
                    size_t tl = strlen(tok);
                    if (tl >= 2 && tok[tl - 2] == '/' && tok[tl - 1] == '*') {
                        if (s->spa_prefix_count < 16 && tl - 1 < sizeof(s->spa_prefixes[0])) {
                            memcpy(s->spa_prefixes[s->spa_prefix_count], tok, tl - 1);
                            s->spa_prefixes[s->spa_prefix_count][tl - 1] = '\0';
                            s->spa_prefix_count++;
                        }
                        if (tl > 2) {
                            tok[tl - 2] = '\0';
                            arwe_server_add_route(s, server_own_path(s, tok), final_html, final_len,
                                                  "text/html; charset=utf-8", html_cache);
                        }
                    } else if (tl > 0) {
                        arwe_server_add_route(s, server_own_path(s, tok), final_html, final_len,
                                              "text/html; charset=utf-8", html_cache);
                    }
                    if (saved) sp++;
                }
            }
        }
    }

    /* Enforce privilege-segmented auth metadata & private, no-store cache on all routes added by this unit */
    if (unit->auth_tier >= 1) {
        for (int ri = pre_route_count; ri < s->route_count; ri++) {
            s->routes[ri].auth_tier = unit->auth_tier;
            s->routes[ri].auth_min_asal = (unit->auth_min_asal > 0) ? unit->auth_min_asal : 1;
            snprintf(s->routes[ri].auth_required_flags, sizeof(s->routes[ri].auth_required_flags),
                     "%s", unit->auth_required_flags);
            s->routes[ri].cache = ARWE_CACHE_PRIVATE_NO_STORE;
        }
    }
    (void)asset_cache;
    return 0;
}

int arwe_server_route_count(const arwe_server_t *s) {
    return s ? s->route_count : 0;
}

const arwe_route_t *arwe_server_route(const arwe_server_t *s, int idx) {
    if (!s || idx < 0 || idx >= s->route_count) return NULL;
    return &s->routes[idx];
}

int arwe_server_has_notfound_route(const arwe_server_t *s) {
    return (s && s->has_notfound_route);
}

static arwe_route_t *find_route(arwe_server_t *s, const char *path,
                                size_t path_len) {
    uint32_t bucket = fnv1a_hash(path, path_len) & 255u;
    for (int idx = s->route_buckets[bucket]; idx >= 0; idx = s->route_next[idx]) {
        const char *rp = s->routes[idx].path;
        if (rp && strlen(rp) == path_len && memcmp(rp, path, path_len) == 0) {
            return &s->routes[idx];
        }
    }
    if (s->spa_html_route_idx >= 0 && s->spa_html_route_idx < s->route_count) {
        for (int i = 0; i < s->spa_prefix_count; i++) {
            const char *pfx = s->spa_prefixes[i];
            size_t pl = strlen(pfx);
            if (path_len >= pl && memcmp(path, pfx, pl) == 0) {
                return &s->routes[s->spa_html_route_idx];
            }
        }
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Response primitiva                                                   */
/* ------------------------------------------------------------------ */

static size_t build_head(char *out, size_t cap, int status,
                         const char *status_text, const char *content_type,
                         size_t body_len, arwe_cache_t cache,
                         int keep_alive, const char *etag) {
    const char *ct = content_type ? content_type : "text/plain";
    char et_line[64] = "";
    if (etag && etag[0] != '\0') {
        snprintf(et_line, sizeof(et_line), "ETag: %s\r\n", etag);
    }
    const char *vary_line = (cache == ARWE_CACHE_PRIVATE_NO_STORE) ? "Vary: Cookie\r\n" : "";
    int n = snprintf(out, cap,
        "HTTP/1.1 %d %s\r\n"
        "Content-Type: %s\r\n"
        "Content-Length: %zu\r\n"
        "Cache-Control: %s\r\n"
        "%s"
        "X-Content-Type-Options: nosniff\r\n"
        "X-Frame-Options: SAMEORIGIN\r\n"
        "Content-Security-Policy: default-src 'self' https: data: blob: 'unsafe-inline' 'unsafe-eval' 'wasm-unsafe-eval'; "
        "script-src 'self' 'unsafe-inline' 'unsafe-eval' 'wasm-unsafe-eval' https://unpkg.com https://cdn.jsdelivr.net https://cdnjs.cloudflare.com https://static.cloudflareinsights.com https://challenges.cloudflare.com; "
        "style-src 'self' 'unsafe-inline' https://fonts.googleapis.com https://cdnjs.cloudflare.com; "
        "font-src 'self' https://fonts.gstatic.com https://cdnjs.cloudflare.com https://ka-f.fontawesome.com https://use.fontawesome.com data:; "
        "img-src 'self' data: blob: https: http://*.localhost:* http://localhost:* http://127.0.0.1:*; "
        "connect-src 'self' https: http://*.localhost:* http://localhost:* http://127.0.0.1:* https://cloudflareinsights.com https://*.cloudflareinsights.com; "
        "frame-src 'self' https: data: blob:; "
        "frame-ancestors 'self' https://*.alrigroup.com https://*.localhost:* http://*.localhost:*\r\n"
        "%s"
        "Connection: %s\r\n"
        "\r\n",
        status, status_text, ct,
        body_len, cache_header(cache),
        vary_line,
        et_line,
        keep_alive ? "keep-alive" : "close");
    if (n < 0) n = 0;
    if ((size_t)n >= cap) n = (int)cap - 1;
    out[n] = '\0';
    return (size_t)n;
}

static int send_head_and_body(int fd, const void *head, size_t hlen,
                              const void *body, size_t blen) {
    ar_iovec_t iov[2];
    int iovcnt = 0;
    if (head && hlen > 0) {
        iov[iovcnt].iov_base = head;
        iov[iovcnt].iov_len = hlen;
        iovcnt++;
    }
    if (body && blen > 0) {
        iov[iovcnt].iov_base = body;
        iov[iovcnt].iov_len = blen;
        iovcnt++;
    }
    int idx = 0;
    while (idx < iovcnt) {
        ssize_t n = ar_socket_writev(fd, &iov[idx], iovcnt - idx);
        if (n > 0) {
            size_t rem = (size_t)n;
            while (idx < iovcnt && rem >= iov[idx].iov_len) {
                rem -= iov[idx].iov_len;
                idx++;
            }
            if (idx < iovcnt && rem > 0) {
                iov[idx].iov_base = (const uint8_t *)iov[idx].iov_base + rem;
                iov[idx].iov_len -= rem;
            }
            continue;
        }
        if (n < 0 && -n == EINTR) {
            continue;
        }
        /* EAGAIN com SO_SNDTIMEO significa peer que não drena: falha
         * fechada em vez de girar para sempre (slow-read DoS). */
        return -1;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Privilege-Segmented Asset Gate (fail-closed via arauth loopback)   */
/* ------------------------------------------------------------------ */

static int extract_cookie_value(const arwe_http_req_t *req, const char *name,
                                char *out, size_t out_sz) {
    if (!req || !name || !out || out_sz < 2) return -1;
    out[0] = '\0';
    size_t nlen = strlen(name);
    for (int i = 0; i < req->header_count; i++) {
        if (req->headers[i].id != ARWE_HTTP_H_COOKIE) continue;
        const char *p = req->headers[i].value;
        const char *end = p + req->headers[i].value_len;
        while (p < end) {
            while (p < end && (*p == ' ' || *p == '\t' || *p == ';')) p++;
            if (p >= end) break;
            const char *eq = p;
            while (eq < end && *eq != '=' && *eq != ';') eq++;
            if (eq < end && *eq == '=') {
                size_t klen = (size_t)(eq - p);
                const char *val = eq + 1;
                const char *vend = val;
                while (vend < end && *vend != ';') vend++;
                if (klen == nlen && memcmp(p, name, nlen) == 0) {
                    size_t vlen = (size_t)(vend - val);
                    if (vlen > 0 && vlen < out_sz) {
                        memcpy(out, val, vlen);
                        out[vlen] = '\0';
                        return 0;
                    }
                }
                p = vend;
            } else {
                p = eq;
            }
        }
    }
    return -1;
}

static int extract_header_value(const arwe_http_req_t *req, const char *name,
                                char *out, size_t out_sz) {
    if (!req || !name || !out || out_sz < 2) return -1;
    out[0] = '\0';
    size_t nlen = strlen(name);
    for (int i = 0; i < req->header_count; i++) {
        if (req->headers[i].name_len == nlen &&
            strncasecmp(req->headers[i].name, name, nlen) == 0) {
            size_t vlen = req->headers[i].value_len;
            const char *val = req->headers[i].value;
            while (vlen > 0 && (*val == ' ' || *val == '\t')) { val++; vlen--; }
            while (vlen > 0 && (val[vlen - 1] == ' ' || val[vlen - 1] == '\t')) vlen--;
            if (vlen >= out_sz) vlen = out_sz - 1;
            if (vlen > 0) {
                memcpy(out, val, vlen);
                out[vlen] = '\0';
                return 0;
            }
        }
    }
    return -1;
}

static void json_escape_copy(const char *src, char *dst, size_t dst_sz) {
    if (!dst || dst_sz == 0) return;
    size_t j = 0;
    for (size_t i = 0; src && src[i] != '\0' && j + 2 < dst_sz; i++) {
        unsigned char c = (unsigned char)src[i];
        if (c == '"' || c == '\\') {
            if (j + 3 >= dst_sz) break;
            dst[j++] = '\\';
            dst[j++] = (char)c;
        } else if (c >= 0x20 && c < 0x7f) {
            dst[j++] = (char)c;
        }
    }
    dst[j] = '\0';
}

static int req_accepts_html(const arwe_http_req_t *req, const char *path, size_t path_len) {
    if (path_len >= 3 && memcmp(path + path_len - 3, ".js", 3) == 0) return 0;
    if (path_len >= 4 && memcmp(path + path_len - 4, ".css", 4) == 0) return 0;
    if (path_len >= 5 && memcmp(path + path_len - 5, ".wasm", 5) == 0) return 0;
    if (path_len >= 5 && memcmp(path + path_len - 5, ".json", 5) == 0) return 0;
    if (path_len >= 6 && memcmp(path + path_len - 6, ".arweb", 6) == 0) return 0;
    for (int i = 0; i < req->header_count; i++) {
        if (req->headers[i].name_len == 6 &&
            strncasecmp(req->headers[i].name, "Accept", 6) == 0) {
            if (req->headers[i].value_len >= 9) {
                char abuf[256];
                size_t al = req->headers[i].value_len < sizeof(abuf) - 1 ? req->headers[i].value_len : sizeof(abuf) - 1;
                memcpy(abuf, req->headers[i].value, al);
                abuf[al] = '\0';
                if (strstr(abuf, "text/html") != NULL) return 1;
            }
        }
    }
    return 0;
}

static int read_token_file(const char *path, char *out, size_t out_sz) {
    if (!path || !path[0] || !out || out_sz < 2) return -1;
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    size_t n = fread(out, 1, out_sz - 1, f);
    fclose(f);
    while (n > 0 && (out[n - 1] == '\n' || out[n - 1] == '\r' || out[n - 1] == ' ' || out[n - 1] == '\t')) n--;
    out[n] = '\0';
    return (n > 0) ? 0 : -1;
}

static int json_has_flag(const char *json, const char *flag) {
    if (!json || !flag || !flag[0]) return 0;
    const char *fp = strstr(json, "\"flags\"");
    if (!fp) return 0;
    const char *lb = strchr(fp, '[');
    if (!lb) return 0;
    const char *rb = strchr(lb, ']');
    if (!rb) return 0;
    char needle[128];
    int nl = snprintf(needle, sizeof(needle), "\"%s\"", flag);
    if (nl <= 0 || (size_t)nl >= sizeof(needle)) return 0;
    const char *hit = strstr(lb, needle);
    return (hit && hit < rb) ? 1 : 0;
}

static int verify_flags_csv(const char *json, const char *csv) {
    if (!csv || !csv[0]) return 1;
    char buf[256];
    snprintf(buf, sizeof(buf), "%s", csv);
    char *save = NULL;
    for (char *tok = strtok_r(buf, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
        while (*tok == ' ' || *tok == '\t') tok++;
        size_t l = strlen(tok);
        while (l > 0 && (tok[l - 1] == ' ' || tok[l - 1] == '\t')) tok[--l] = '\0';
        if (l == 0) continue;
        if (json_has_flag(json, tok)) return 1;
    }
    return 0;
}

/* Returns: 0 = allowed, 401 = unauthenticated, 403 = forbidden (fail-closed on any error) */
static int arwe_check_route_auth(const arwe_server_t *s, const arwe_http_req_t *req,
                                 const arwe_route_t *r) {
    if (!r || r->auth_tier < 1) return 0;

    char session_tok[2048];
    if (extract_cookie_value(req, "ar_session", session_tok, sizeof(session_tok)) != 0 &&
        extract_cookie_value(req, "__Host-arsession", session_tok, sizeof(session_tok)) != 0 &&
        extract_cookie_value(req, "arsession", session_tok, sizeof(session_tok)) != 0) {
        return 401;
    }

    size_t tok_len = strlen(session_tok);
    if (tok_len == 0) return 401;
    for (size_t i = 0; i < tok_len; i++) {
        unsigned char c = (unsigned char)session_tok[i];
        int ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                 (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
        if (!ok) return 401;
    }

    char svc_tok[256];
    const char *env_tok = getenv("ARAUTH_SERVICE_TOKEN");
    if (env_tok && env_tok[0]) {
        snprintf(svc_tok, sizeof(svc_tok), "%s", env_tok);
    } else if (read_token_file(s->arauth_token_file[0] ? s->arauth_token_file : "/opt/alrios/arcore/data/arapiauth/service-token.key",
                               svc_tok, sizeof(svc_tok)) != 0) {
        return 401;
    }

    const char *host = s->arauth_host[0] ? s->arauth_host : "127.0.0.1";
    int port = (s->arauth_port > 0) ? s->arauth_port : 9550;

    int sock = socket(AF_INET, SOCK_STREAM, 0);
    if (sock < 0) return 401;

    struct timeval tv;
    tv.tv_sec = 2;
    tv.tv_usec = 0;
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)port);
    if (inet_pton(AF_INET, host, &addr.sin_addr) != 1 ||
        connect(sock, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(sock);
        return 401;
    }

    char client_ip[128] = {0};
    char hwid[256] = {0};
    if (extract_header_value(req, "CF-Connecting-IP", client_ip, sizeof(client_ip)) != 0) {
        if (extract_header_value(req, "X-Forwarded-For", client_ip, sizeof(client_ip)) == 0) {
            char *comma = strchr(client_ip, ',');
            if (comma) *comma = '\0';
        }
    }
    if (extract_header_value(req, "X-ALRI-Hardware-ID", hwid, sizeof(hwid)) != 0) {
        extract_header_value(req, "User-Agent", hwid, sizeof(hwid));
    }
    char esc_tok[4096], esc_ip[256], esc_hw[512];
    json_escape_copy(session_tok, esc_tok, sizeof(esc_tok));
    json_escape_copy(client_ip, esc_ip, sizeof(esc_ip));
    json_escape_copy(hwid, esc_hw, sizeof(esc_hw));

    char body[5120];
    int blen = snprintf(body, sizeof(body),
                        "{\"session_token\":\"%s\",\"client_ip\":\"%s\",\"hardware_id\":\"%s\"}",
                        esc_tok, esc_ip, esc_hw);
    if (blen <= 0 || (size_t)blen >= sizeof(body)) {
        close(sock);
        return 401;
    }

    char hreq[6144];
    int hlen = snprintf(hreq, sizeof(hreq),
        "POST /api/v1/auth/session/verify HTTP/1.1\r\n"
        "Host: %s:%d\r\n"
        "Content-Type: application/json\r\n"
        "X-ARAUTH-Service-Token: %s\r\n"
        "Content-Length: %d\r\n"
        "Connection: close\r\n\r\n%s",
        host, port, svc_tok, blen, body);
    if (hlen <= 0 || (size_t)hlen >= sizeof(hreq)) {
        close(sock);
        return 401;
    }

    ssize_t sent = 0;
    while (sent < hlen) {
        ssize_t n = send(sock, hreq + sent, (size_t)(hlen - sent), 0);
        if (n <= 0) { close(sock); return 401; }
        sent += n;
    }

    const size_t resp_cap = 262144;
    char *resp = (char *)malloc(resp_cap);
    if (!resp) { close(sock); return 401; }
    size_t rtot = 0;
    while (rtot < resp_cap - 1) {
        ssize_t n = recv(sock, resp + rtot, resp_cap - 1 - rtot, 0);
        if (n <= 0) break;
        rtot += (size_t)n;
    }
    close(sock);
    resp[rtot] = '\0';

    if (rtot < 13 || strncmp(resp, "HTTP/1.", 7) != 0 ||
        (resp[7] != '0' && resp[7] != '1') ||
        strncmp(resp + 8, " 200 ", 5) != 0) {
        free(resp);
        return 401;
    }
    const char *jb = strstr(resp, "\r\n\r\n");
    if (!jb) { free(resp); return 401; }
    jb += 4;
    if (strstr(jb, "\"valid\":true") == NULL && strstr(jb, "\"valid\": true") == NULL) { free(resp); return 401; }

    int asal = 0;
    const char *ap = strstr(jb, "\"asal\"");
    if (ap) {
        const char *col = strchr(ap, ':');
        if (col) {
            col++;
            while (*col == ' ' || *col == '\t') col++;
            char *endp = NULL;
            errno = 0;
            long parsed_asal = strtol(col, &endp, 10);
            if (errno == 0 && endp != col && parsed_asal >= 0 && parsed_asal <= 1000000) {
                asal = (int)parsed_asal;
            }
        }
    }
    if (r->auth_min_asal > 0 && asal < r->auth_min_asal) { free(resp); return 403; }
    if (r->auth_required_flags[0] != '\0' && !verify_flags_csv(jb, r->auth_required_flags)) { free(resp); return 403; }

    /* For corporate tiers (>= 2), reject public/default tenant fail-closed */
    if (r->auth_tier >= 2) {
        const char *tp = strstr(jb, "\"tenant_id\"");
        if (!tp) tp = strstr(jb, "\"tenant\"");
        if (!tp) { free(resp); return 403; }
        const char *col = strchr(tp, ':');
        if (!col) { free(resp); return 403; }
        const char *p = col + 1;
        while (*p == ' ' || *p == '\t') p++;
        if (*p != '"') { free(resp); return 403; }
        const char *q1 = p + 1;
        const char *q2 = strchr(q1, '"');
        if (!q2) { free(resp); return 403; }
        size_t tlen = (size_t)(q2 - q1);
        if (tlen == 0 ||
            (tlen == 7 && strncmp(q1, "default", 7) == 0) ||
            (tlen == 6 && strncmp(q1, "public", 6) == 0)) {
            free(resp);
            return 403;
        }
    }
    free(resp);
    return 0;
}

static void url_encode_path(const char *in, size_t in_len, char *out, size_t out_sz) {
    static const char hex[] = "0123456789ABCDEF";
    size_t o = 0;
    for (size_t i = 0; i < in_len && o + 4 < out_sz; i++) {
        unsigned char c = (unsigned char)in[i];
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
            c == '-' || c == '_' || c == '.' || c == '~') {
            out[o++] = (char)c;
        } else {
            out[o++] = '%';
            out[o++] = hex[(c >> 4) & 0xF];
            out[o++] = hex[c & 0xF];
        }
    }
    out[o] = '\0';
}

/* ------------------------------------------------------------------ */
/* Worker Connection Handler: Non-blocking I/O com Multi-Thread Pool    */
/* ------------------------------------------------------------------ */

static void handle_client_conn(arwe_server_t *s, int fd) {
    /* Limita recv e send (anti slowloris/slow-read); send falha fechado em
     * EAGAIN dentro de send_head_and_body(). */
    ar_socket_set_timeouts(fd, ARWE_SERVER_HEADER_TIMEOUT_MS / 1000);
    char buf[ARWE_HTTP_MAX_REQUEST];
    size_t total = 0;

    while (atomic_load(&s->running)) {
        int header_complete = 0;
        arwe_http_req_t req;

        while (total < sizeof(buf) - 1) {
            int n = ar_socket_recv(fd, buf + total, sizeof(buf) - 1 - total);
            if (n > 0) {
                total += (size_t)n;
                buf[total] = '\0';
                int rc = arwe_http_parse(&req, buf, total);
                if (rc == ARWE_HTTP_COMPLETE) {
                    header_complete = 1;
                    break;
                }
                if (rc == ARWE_HTTP_BAD) {
                    break;
                }
            } else if (n == 0) {
                /* Client closed connection */
                ar_socket_close(fd);
                return;
            } else {
                if (-n == EAGAIN || -n == EWOULDBLOCK) {
                    /* Timeout */
                    ar_socket_close(fd);
                    return;
                }
                ar_socket_close(fd);
                return;
            }
        }

        if (!header_complete) {
            char hbuf[4096];
            size_t hlen = build_head(hbuf, sizeof(hbuf), 400, "Bad Request",
                                     "text/plain", 11, ARWE_CACHE_NO_STORE, 0, NULL);
            send_head_and_body(fd, hbuf, hlen, "bad request", 11);
            ar_socket_close(fd);
            return;
        }

        /* HTTP/1.1 Keep-Alive default: keep_alive = 1 salvo Connection: close */
        int keep_alive = 1;
        size_t cn_len = 0;
        const char *cn = arwe_http_header(&req, ARWE_HTTP_H_CONNECTION, &cn_len);
        if (cn && cn_len == 5 &&
            (cn[0] == 'c' || cn[0] == 'C') && (cn[1] == 'l' || cn[1] == 'L') &&
            (cn[2] == 'o' || cn[2] == 'O') && (cn[3] == 's' || cn[3] == 'S') &&
            (cn[4] == 'e' || cn[4] == 'E')) {
            keep_alive = 0;
        }

        /* Method check */
        int is_head = arwe_http_method_is(&req, "HEAD");
        if (!arwe_http_method_is(&req, "GET") && !is_head) {
            char hbuf[4096];
            size_t hlen = build_head(hbuf, sizeof(hbuf), 405, "Method Not Allowed",
                                     "text/plain", 18, ARWE_CACHE_NO_STORE, keep_alive, NULL);
            send_head_and_body(fd, hbuf, hlen, is_head ? NULL : "method not allowed", is_head ? 0 : 18);
            if (!keep_alive) { ar_socket_close(fd); return; }
            total = 0;
            continue;
        }

        const char *clean_path = req.path;
        size_t clean_len = req.path_len;
        const char *query = req.query;
        size_t query_len = req.query_len;

        /* Match Route */
        arwe_route_t *r = find_route(s, clean_path, clean_len);
        if (!r) {
            if (s->has_notfound_route && s->notfound_route.data) {
                char hbuf[4096];
                size_t hlen = build_head(hbuf, sizeof(hbuf), 404, "Not Found",
                                         s->notfound_route.content_type,
                                         s->notfound_route.size,
                                         s->notfound_route.cache, keep_alive, NULL);
                if (send_head_and_body(fd, hbuf, hlen,
                                       is_head ? NULL : s->notfound_route.data,
                                       is_head ? 0 : s->notfound_route.size) < 0) {
                    ar_socket_close(fd);
                    return;
                }
            } else {
                char hbuf[4096];
                size_t hlen = build_head(hbuf, sizeof(hbuf), 404, "Not Found",
                                         "text/plain", 9, ARWE_CACHE_NO_STORE, keep_alive, NULL);
                send_head_and_body(fd, hbuf, hlen, is_head ? NULL : "not found", is_head ? 0 : 9);
            }
            if (!keep_alive) { ar_socket_close(fd); return; }
            total = 0;
            continue;
        }

        /* Privilege-Segmented Asset Gate (06-privilege-segmented-code-delivery.md) */
        if (r->auth_tier >= 1) {
            int auth_rc = arwe_check_route_auth(s, &req, r);
            if (auth_rc == 401) {
                char hbuf[4096];
                if (req_accepts_html(&req, clean_path, clean_len)) {
                    const char *login_base = s->auth_login_url[0] ? s->auth_login_url : "https://auth.alrigroup.com/login";
                    char cont_raw[1024];
                    size_t origin_len = 0;
                    if (s->auth_public_origin[0]) {
                        origin_len = (size_t)snprintf(cont_raw, sizeof(cont_raw), "%s", s->auth_public_origin);
                    }
                    size_t copy_pl = clean_len < (sizeof(cont_raw) - origin_len - 1) ? clean_len : (sizeof(cont_raw) - origin_len - 1);
                    memcpy(cont_raw + origin_len, clean_path, copy_pl);
                    cont_raw[origin_len + copy_pl] = '\0';
                    char cont_enc[2048];
                    url_encode_path(cont_raw, strlen(cont_raw), cont_enc, sizeof(cont_enc));
                    int hn = snprintf(hbuf, sizeof(hbuf),
                        "HTTP/1.1 302 Found\r\n"
                        "Location: %s?continue=%s\r\n"
                        "Content-Length: 0\r\n"
                        "Cache-Control: private, no-store\r\n"
                        "Vary: Cookie\r\n"
                        "X-Content-Type-Options: nosniff\r\n"
                        "Connection: %s\r\n\r\n",
                        login_base, cont_enc, keep_alive ? "keep-alive" : "close");
                    if (hn > 0) send_head_and_body(fd, hbuf, (size_t)hn, NULL, 0);
                } else {
                    static const char body401[] = "{\"error\":\"unauthorized\"}";
                    size_t bl = sizeof(body401) - 1;
                    size_t hlen = build_head(hbuf, sizeof(hbuf), 401, "Unauthorized",
                                             "application/json; charset=utf-8", bl,
                                             ARWE_CACHE_PRIVATE_NO_STORE, keep_alive, NULL);
                    send_head_and_body(fd, hbuf, hlen, is_head ? NULL : body401, is_head ? 0 : bl);
                }
                if (!keep_alive) { ar_socket_close(fd); return; }
                total = 0;
                continue;
            }
            if (auth_rc == 403) {
                char hbuf[4096];
                if (req_accepts_html(&req, clean_path, clean_len)) {
                    static const char html403[] =
                        "<!DOCTYPE html><html lang=\"en\"><head><meta charset=\"utf-8\">"
                        "<title>403 Access Denied</title>"
                        "<style>body{margin:0;min-height:100vh;display:flex;align-items:center;"
                        "justify-content:center;background:#0B0D10;color:#F1F5F9;"
                        "font-family:system-ui,sans-serif}.c{padding:36px 40px;border:1px solid #222731;"
                        "border-radius:14px;background:#12151B;text-align:center}h1{margin:0 0 8px;font-size:22px}"
                        "p{margin:0;color:#94A3B8;font-size:14px}</style></head>"
                        "<body><div class=\"c\"><h1>403</h1><p>Access Denied</p></div></body></html>";
                    size_t bl = sizeof(html403) - 1;
                    size_t hlen = build_head(hbuf, sizeof(hbuf), 403, "Forbidden",
                                             "text/html; charset=utf-8", bl,
                                             ARWE_CACHE_PRIVATE_NO_STORE, keep_alive, NULL);
                    send_head_and_body(fd, hbuf, hlen, is_head ? NULL : html403, is_head ? 0 : bl);
                } else {
                    static const char body403[] = "{\"error\":\"forbidden\",\"message\":\"Access Denied\"}";
                    size_t bl = sizeof(body403) - 1;
                    size_t hlen = build_head(hbuf, sizeof(hbuf), 403, "Forbidden",
                                             "application/json; charset=utf-8", bl,
                                             ARWE_CACHE_PRIVATE_NO_STORE, keep_alive, NULL);
                    send_head_and_body(fd, hbuf, hlen, is_head ? NULL : body403, is_head ? 0 : bl);
                }
                if (!keep_alive) { ar_socket_close(fd); return; }
                total = 0;
                continue;
            }
        }

        /* Cache policy: if cache_busting is active, only serve immutable when ?v=<crc32> matches */
        arwe_cache_t eff_cache = r->cache;
        if (s->cache_busting && r->cache == ARWE_CACHE_IMMUTABLE) {
            char expected_v[16];
            int ev_len = snprintf(expected_v, sizeof(expected_v), "v=%08x", r->crc32);
            int matched_v = 0;
            if (query && ev_len > 0 && query_len >= (size_t)ev_len) {
                for (size_t qi = 0; qi + (size_t)ev_len <= query_len; qi++) {
                    if ((qi == 0 || query[qi - 1] == '&') &&
                        memcmp(query + qi, expected_v, (size_t)ev_len) == 0 &&
                        (qi + (size_t)ev_len == query_len || query[qi + (size_t)ev_len] == '&')) {
                        matched_v = 1;
                        break;
                    }
                }
            }
            if (!matched_v) {
                eff_cache = ARWE_CACHE_NO_CACHE;
            }
        }

        /* ETag match for 304 (pré-computado em r->etag, zero recálculo) */
        int has_etag = (eff_cache == ARWE_CACHE_NO_CACHE && r->etag[0] != '\0');
        int not_modified = 0;

        if (has_etag) {
            size_t etag_len = strlen(r->etag);
            for (int k = 0; k < req.header_count; k++) {
                if (req.headers[k].name_len == 13 &&
                    memcmp(req.headers[k].name, "If-None-Match", 13) == 0) {
                    if (req.headers[k].value_len == etag_len &&
                        memcmp(req.headers[k].value, r->etag, etag_len) == 0) {
                        not_modified = 1;
                        break;
                    }
                }
            }
        }

        char hbuf[4096];
        if (not_modified) {
            size_t hlen = build_head(hbuf, sizeof(hbuf), 304, "Not Modified",
                                     "text/plain", 0, ARWE_CACHE_NO_CACHE,
                                     keep_alive, r->etag);
            if (send_head_and_body(fd, hbuf, hlen, NULL, 0) < 0) { ar_socket_close(fd); return; }
        } else {
            size_t hlen = build_head(hbuf, sizeof(hbuf), 200, "OK",
                                     r->content_type, r->size,
                                     eff_cache, keep_alive, has_etag ? r->etag : NULL);
            if (send_head_and_body(fd, hbuf, hlen,
                                   is_head ? NULL : r->data,
                                   is_head ? 0 : r->size) < 0) {
                ar_socket_close(fd);
                return;
            }
        }

        if (!keep_alive) {
            ar_socket_close(fd);
            return;
        }

        /* Reset buffer for next request over Keep-Alive */
        total = 0;
        ar_socket_set_recv_timeout(fd, 2000);
    }

    ar_socket_close(fd);
}

static void *worker_thread_main(void *arg) {
    arwe_server_t *s = (arwe_server_t *)arg;

    while (atomic_load(&s->running)) {
        ar_mutex_lock(s->queue_mutex);

        while (atomic_load(&s->running) && s->queue_count == 0) {
            ar_cond_wait(s->queue_cond, s->queue_mutex);
        }

        if (!atomic_load(&s->running)) {
            ar_mutex_unlock(s->queue_mutex);
            break;
        }

        int cfd = s->queue[s->queue_head].fd;
        s->queue_head = (s->queue_head + 1) % ARWE_SERVER_QUEUE_SIZE;
        s->queue_count--;

        ar_mutex_unlock(s->queue_mutex);

        handle_client_conn(s, cfd);
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Event loop & Dispatcher                                            */
/* ------------------------------------------------------------------ */

void arwe_server_stop(arwe_server_t *s) {
    if (!s) return;

    /* Marca a parada antes de qualquer transição de estado para que
     * arwe_server_run() não religue o servidor caso ainda não tenha
     * entrado no loop de accept. */
    atomic_store(&s->stop_requested, 1);

    if (s->queue_mutex && s->queue_cond) {
        ar_mutex_lock(s->queue_mutex);
        atomic_store(&s->running, 0);
        /* ar_cond_signal acorda apenas um waiter; sinaliza todos os workers */
        for (int i = 0; i < ARWE_SERVER_WORKERS; i++) {
            ar_cond_signal(s->queue_cond);
        }
        ar_mutex_unlock(s->queue_mutex);
    } else {
        atomic_store(&s->running, 0);
    }

    /* O loop de accept roda com socket não-bloqueante: sai em <= 1 ms. */
    for (int i = 0; i < 5000 && atomic_load(&s->accepting); i++) {
        ar_sleep_ms(1);
    }

    /* Threads não são mais detached: o join garante que nenhum worker
     * continue tocando no estado antes de arwe_server_free() liberar. */
    for (int i = 0; i < ARWE_SERVER_WORKERS; i++) {
        if (s->workers[i]) {
            ar_thread_join(s->workers[i]);
            s->workers[i] = NULL;
        }
    }

    /* Drena conexões aceitas mas ainda não despachadas. */
    if (s->queue_mutex) {
        ar_mutex_lock(s->queue_mutex);
        while (s->queue_count > 0) {
            int qfd = s->queue[s->queue_head].fd;
            s->queue_head = (s->queue_head + 1) % ARWE_SERVER_QUEUE_SIZE;
            s->queue_count--;
            ar_socket_close(qfd);
        }
        ar_mutex_unlock(s->queue_mutex);
    }
}

int arwe_server_run(arwe_server_t *s, const char *bind, uint16_t port) {
    if (!s) return -1;
    s->port = port;

    int fd = ar_socket_create(1);
    if (fd < 0) {
        fprintf(stderr, "[arwe] ar_socket_create failed (code %d)\n", fd);
        return -1;
    }
    ar_socket_reuseaddr(fd, 1);
    int brc = ar_socket_bind(fd, bind, port);
    if (brc < 0) {
        fprintf(stderr, "[arwe] ar_socket_bind to %s:%u failed (code %d)\n", bind, port, brc);
        ar_socket_close(fd);
        return -1;
    }
    int lrc = ar_socket_listen(fd, ARWE_SERVER_LISTEN_BACKLOG);
    if (lrc < 0) {
        fprintf(stderr, "[arwe] ar_socket_listen on port %u failed (code %d)\n", port, lrc);
        ar_socket_close(fd);
        return -1;
    }
    /* accept() não-bloqueante é o que permite arwe_server_stop() acordar
     * o loop de accept sem select()/FD_SET (proibidos) e sem fechar o fd
     * a partir de outra thread. */
    if (ar_socket_set_nonblock(fd) < 0) {
        fprintf(stderr, "[arwe] ar_socket_set_nonblock failed on port %u\n", port);
        ar_socket_close(fd);
        return -1;
    }

    ar_mutex_lock(s->queue_mutex);
    s->listening_fd = fd;
    atomic_store(&s->accepting, 1);
    int abort_start = atomic_load(&s->stop_requested);
    if (!abort_start) {
        atomic_store(&s->running, 1);
    }
    ar_mutex_unlock(s->queue_mutex);

    if (abort_start) {
        atomic_store(&s->accepting, 0);
        s->listening_fd = -1;
    s->spa_html_route_idx = -1;
        ar_socket_close(fd);
        return 0;
    }

    /* Inicia a Thread Pool de Alta Concorrência (Multi-Worker Pool) */
    for (int i = 0; i < ARWE_SERVER_WORKERS; i++) {
        s->workers[i] = ar_thread_create(worker_thread_main, s);
    }

    printf("[arwe] multi-threaded server listening on %s:%u (%d routes, %d worker threads)\n",
           bind, port, s->route_count, ARWE_SERVER_WORKERS);

    while (atomic_load(&s->running)) {
        int cfd = ar_socket_accept(fd);
        if (cfd < 0) {
            if (!atomic_load(&s->running)) break;
            ar_sleep_ms(1);
            continue;
        }

        ar_mutex_lock(s->queue_mutex);
        if (s->queue_count < ARWE_SERVER_QUEUE_SIZE) {
            s->queue[s->queue_tail].fd = cfd;
            s->queue_tail = (s->queue_tail + 1) % ARWE_SERVER_QUEUE_SIZE;
            s->queue_count++;
            ar_cond_signal(s->queue_cond);
            ar_mutex_unlock(s->queue_mutex);
        } else {
            /* Fila cheia (Anti-DoS / Load Shedding) */
            ar_mutex_unlock(s->queue_mutex);
            char hbuf[4096];
            size_t hlen = build_head(hbuf, sizeof(hbuf), 503, "Service Unavailable",
                                     "text/plain", 19, ARWE_CACHE_NO_STORE, 0, NULL);
            ar_socket_send(cfd, hbuf, hlen);
            ar_socket_send(cfd, "service unavailable", 19);
            ar_socket_close(cfd);
        }
    }

    /* Shutdown */
    int lfd = s->listening_fd;
    s->listening_fd = -1;
    s->spa_html_route_idx = -1;
    if (lfd >= 0) {
        ar_socket_close(lfd);
    }
    atomic_store(&s->accepting, 0);
    return 0;
}

void arwe_server_free(arwe_server_t *s) {
    if (!s) return;
    arwe_server_stop(s);
    for (int i = 0; i < s->owned_path_count; i++) {
        free(s->owned_paths[i]);
    }
    free(s->owned_paths);
    for (int i = 0; i < s->owned_html_count; i++) {
        free(s->owned_htmls[i]);
    }
    if (s->queue_mutex) ar_mutex_destroy(s->queue_mutex);
    if (s->queue_cond) ar_cond_destroy(s->queue_cond);
    free(s);
}

int arwe_server_register_memfd(const arwe_server_t *s, const arwe_unit_t *unit,
                               const char *control_sock_path) {
    if (!s || !unit || s->route_count <= 0) return -1;
    const char *sock = (control_sock_path && control_sock_path[0])
                           ? control_sock_path
                           : "/run/alrios/arws-control.sock";

    uint32_t count = (uint32_t)s->route_count;
    if (count > AR_IPC_MEMFD_MAX_SLICES) count = AR_IPC_MEMFD_MAX_SLICES;

    /* Never push privilege-gated units into public zero-copy memfd cache */
    for (uint32_t i = 0; i < count; i++) {
        if (s->routes[i].auth_tier >= 1) return -1;
    }

    uint64_t total_size = 0;
    for (uint32_t i = 0; i < count; i++) {
        if (s->routes[i].size > UINT64_MAX - total_size) return -1;
        total_size += (uint64_t)s->routes[i].size;
    }
    if (total_size == 0) return -1;

    uint8_t *buf = (uint8_t *)malloc((size_t)total_size);
    if (!buf) return -1;

    ar_ipc_memfd_manifest_t manifest;
    memset(&manifest, 0, sizeof(manifest));
    manifest.struct_version = AR_IPC_MEMFD_ABI_VERSION;
    manifest.struct_size = (uint32_t)sizeof(manifest);
    snprintf(manifest.app_name, sizeof(manifest.app_name), "%s", unit->name);
    snprintf(manifest.route_host, sizeof(manifest.route_host), "%.*s",
             (int)(sizeof(manifest.route_host) - 1), unit->route);
    snprintf(manifest.route_mode, sizeof(manifest.route_mode), "prefix");
    manifest.rate_limit[0] = '\0';
    manifest.total_memfd_size = total_size;
    manifest.slice_count = count;
    manifest.flags = AR_MEMFD_SEAL_ALL_IMMUTABLE;

    uint64_t off = 0;
    for (uint32_t i = 0; i < count; i++) {
        const arwe_route_t *r = &s->routes[i];
        ar_ipc_memfd_slice_t *sl = &manifest.slices[i];
        snprintf(sl->route_path, sizeof(sl->route_path), "%s", r->path ? r->path : "/");
        snprintf(sl->content_type, sizeof(sl->content_type), "%s",
                 r->content_type ? r->content_type : "application/octet-stream");
        sl->offset = off;
        sl->size = (uint64_t)r->size;
        sl->crc32 = r->crc32;
        sl->cache_policy = (r->cache == ARWE_CACHE_IMMUTABLE) ? AR_MEMFD_CACHE_IMMUTABLE
                         : (r->cache == ARWE_CACHE_NO_CACHE)  ? AR_MEMFD_CACHE_NO_CACHE
                                                              : AR_MEMFD_CACHE_NO_STORE;
        sl->is_notfound_fallback = 0;
        memcpy(buf + off, r->data, r->size);
        off += (uint64_t)r->size;
    }

    int memfd = ar_memfd_create_sealed(unit->name[0] ? unit->name : "arwe", buf, (size_t)total_size);
    free(buf);
    if (memfd < 0) return -1;

    int ipc_fd = ar_ipc_unix_client_connect(sock);
    if (ipc_fd < 0) {
        ar_socket_close(memfd);
        return -1;
    }

    uint8_t hdr[8];
    uint32_t magic = 0x41524950u; /* 'ARIP' */
    uint32_t cmd = IPC_REGISTER_MEMFD;
    memcpy(hdr, &magic, 4);
    memcpy(hdr + 4, &cmd, 4);
    ar_iovec_t iov[2] = {
        { hdr, sizeof(hdr) },
        { &manifest, sizeof(manifest) }
    };
    __attribute__((weak)) extern int alrios_send_live_fd(int sock_fd, int target_fd);
    ssize_t wr = ar_socket_writev(ipc_fd, iov, 2);
    int rc = (wr == (ssize_t)(sizeof(hdr) + sizeof(manifest)) && alrios_send_live_fd)
                 ? alrios_send_live_fd(ipc_fd, memfd)
                 : -1;
    ar_socket_close(ipc_fd);
    ar_socket_close(memfd);
    return (rc == 0) ? 0 : -1;
}