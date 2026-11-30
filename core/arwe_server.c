/*
 * Copyright (c) ALRIGROUP and its affiliates.
 *
 * This code is licensed under the ARGLR - ALRI GROUP LICENSE RESERVED
 * found in the LICENSE file in the root directory of this source tree
 * and at: https://github.com/alrigroup/licenses/tree/main
 */

#include "arwe_server.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "arwe_http.h"
#include "arwe_pack.h"
#include "aros_hal.h"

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
    volatile int running;
    uint16_t port;
    arwe_route_t routes[ARWE_SERVER_MAX_ROUTES];
    int route_count;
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
    uint8_t *owned_htmls[16];
    int owned_html_count;
};

static const char *cache_header(arwe_cache_t c) {
    switch (c) {
        case ARWE_CACHE_IMMUTABLE:
            return "public, max-age=31536000, immutable";
        case ARWE_CACHE_NO_CACHE:
            return "no-cache";
        default:
            return "no-store";
    }
}

arwe_server_t *arwe_server_create(void) {
    arwe_server_t *s = (arwe_server_t *)calloc(1, sizeof(*s));
    if (!s) return NULL;
    s->listening_fd = -1;
    s->queue_mutex = ar_mutex_create();
    s->queue_cond = ar_cond_create();
    return s;
}

void arwe_server_set_cache_busting(arwe_server_t *s, int enabled) {
    if (s) s->cache_busting = enabled ? 1 : 0;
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
    /* Evita registrar rotas duplicadas com mesmo path exato */
    for (int i = 0; i < s->route_count; i++) {
        if (s->routes[i].path && strcmp(s->routes[i].path, path) == 0) {
            s->routes[i].data = data;
            s->routes[i].size = size;
            s->routes[i].content_type = content_type;
            s->routes[i].cache = cache;
            return 0;
        }
    }
    if (s->route_count >= ARWE_SERVER_MAX_ROUTES) return -1;
    arwe_route_t *r = &s->routes[s->route_count];
    r->path = path;
    r->data = data;
    r->size = size;
    r->content_type = content_type;
    r->cache = cache;
    s->route_count++;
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
                uint32_t crc = arwe_crc32(matched->data, matched->size);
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
            arwe_server_add_route(s, strdup(wasm_route), views[i].data, views[i].size,
                                  "application/wasm", ARWE_CACHE_IMMUTABLE);
        } else if (strcmp(views[i].name, "bundle.js") == 0 || strcmp(views[i].name, "main.js") == 0) {
            if (strcmp(route, "/") == 0) {
                char unit_js[128];
                snprintf(unit_js, sizeof(unit_js), "/%s.js", unit->name);
                arwe_server_add_route(s, strdup(unit_js), views[i].data, views[i].size,
                                      "application/javascript; charset=utf-8", ARWE_CACHE_IMMUTABLE);
                arwe_server_add_route(s, "/bundle.js", views[i].data, views[i].size,
                                      "application/javascript; charset=utf-8", ARWE_CACHE_IMMUTABLE);
                arwe_server_add_route(s, "/main.js", views[i].data, views[i].size,
                                      "application/javascript; charset=utf-8", ARWE_CACHE_IMMUTABLE);
            } else {
                char scoped_js[256];
                snprintf(scoped_js, sizeof(scoped_js), "%s/main.js", route);
                arwe_server_add_route(s, strdup(scoped_js), views[i].data, views[i].size,
                                      "application/javascript; charset=utf-8", ARWE_CACHE_IMMUTABLE);
                snprintf(scoped_js, sizeof(scoped_js), "%s/%s.js", route, unit->name);
                arwe_server_add_route(s, strdup(scoped_js), views[i].data, views[i].size,
                                      "application/javascript; charset=utf-8", ARWE_CACHE_IMMUTABLE);
                snprintf(scoped_js, sizeof(scoped_js), "%s/bundle.js", route);
                arwe_server_add_route(s, strdup(scoped_js), views[i].data, views[i].size,
                                      "application/javascript; charset=utf-8", ARWE_CACHE_IMMUTABLE);
            }
        } else if (strcmp(views[i].name, "main.css") == 0 || strcmp(views[i].name, "style.css") == 0) {
            if (strcmp(route, "/") == 0) {
                char unit_css[128];
                snprintf(unit_css, sizeof(unit_css), "/%s.css", unit->name);
                arwe_server_add_route(s, strdup(unit_css), views[i].data, views[i].size,
                                      "text/css; charset=utf-8", ARWE_CACHE_IMMUTABLE);
                arwe_server_add_route(s, "/main.css", views[i].data, views[i].size,
                                      "text/css; charset=utf-8", ARWE_CACHE_IMMUTABLE);
                arwe_server_add_route(s, "/style.css", views[i].data, views[i].size,
                                      "text/css; charset=utf-8", ARWE_CACHE_IMMUTABLE);
            } else {
                char scoped_css[256];
                snprintf(scoped_css, sizeof(scoped_css), "%s/main.css", route);
                arwe_server_add_route(s, strdup(scoped_css), views[i].data, views[i].size,
                                      "text/css; charset=utf-8", ARWE_CACHE_IMMUTABLE);
                snprintf(scoped_css, sizeof(scoped_css), "%s/%s.css", route, unit->name);
                arwe_server_add_route(s, strdup(scoped_css), views[i].data, views[i].size,
                                      "text/css; charset=utf-8", ARWE_CACHE_IMMUTABLE);
                snprintf(scoped_css, sizeof(scoped_css), "%s/style.css", route);
                arwe_server_add_route(s, strdup(scoped_css), views[i].data, views[i].size,
                                      "text/css; charset=utf-8", ARWE_CACHE_IMMUTABLE);
            }
        } else if (strcmp(views[i].name, "arwe-engine.js") == 0) {
            if (strcmp(route, "/") == 0) {
                arwe_server_add_route(s, "/arwe-engine.js", views[i].data,
                                      views[i].size,
                                      "application/javascript; charset=utf-8",
                                      ARWE_CACHE_IMMUTABLE);
            } else {
                char scoped_bridge[256];
                snprintf(scoped_bridge, sizeof(scoped_bridge), "%s/arwe-engine.js", route);
                arwe_server_add_route(s, strdup(scoped_bridge), views[i].data, views[i].size,
                                      "application/javascript; charset=utf-8", ARWE_CACHE_IMMUTABLE);
            }
        } else if (strcmp(views[i].name, "config.arwe") != 0) {
            /* Demais arquivos estáticos empacotados (ex: robots.txt, sitemap.xml, favicon.ico) */
            char static_route[128];
            snprintf(static_route, sizeof(static_route), "/%s", views[i].name);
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
            } else if (nlen > 5 && strcmp(views[i].name + nlen - 5, ".json") == 0) {
                content_type = "application/json; charset=utf-8";
            } else if (nlen > 9 && strcmp(views[i].name + nlen - 9, ".manifest") == 0) {
                content_type = "application/manifest+json; charset=utf-8";
            }
            arwe_server_add_route(s, strdup(static_route), views[i].data,
                                  views[i].size, content_type,
                                  ARWE_CACHE_NO_CACHE);
        }
    }

    /* .arweb cru (F3): o browser busca via ARWE.load + verifica CRC */
    char arweb_route[ARWE_UNIT_MAX_NAME + 8];
    snprintf(arweb_route, sizeof(arweb_route), "/%s.arweb", unit->name);
    arwe_server_add_route(s, strdup(arweb_route), arweb, arweb_len,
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
            arwe_server_add_route(s, strdup(route), final_html, final_len,
                                  "text/html; charset=utf-8",
                                  ARWE_CACHE_NO_CACHE);
            if (strcmp(route, "/") == 0) {
                arwe_server_add_route(s, "/", final_html, final_len,
                                      "text/html; charset=utf-8",
                                      ARWE_CACHE_NO_CACHE);
            }
        }
    }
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
    for (int i = 0; i < s->route_count; i++) {
        const char *rp = s->routes[i].path;
        size_t rpl = strlen(rp);
        if (rpl == path_len && memcmp(rp, path, path_len) == 0) {
            return &s->routes[i];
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
    int n = snprintf(out, cap,
        "HTTP/1.1 %d %s\r\n"
        "Content-Type: %s\r\n"
        "Content-Length: %zu\r\n"
        "Cache-Control: %s\r\n"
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
        et_line,
        keep_alive ? "keep-alive" : "close");
    if (n < 0) n = 0;
    if ((size_t)n >= cap) n = (int)cap - 1;
    out[n] = '\0';
    return (size_t)n;
}

static int send_all(int fd, const void *data, size_t len) {
    const uint8_t *p = (const uint8_t *)data;
    size_t sent = 0;
    while (sent < len) {
        int n = ar_socket_send(fd, p + sent, len - sent);
        if (n > 0) {
            sent += (size_t)n;
            continue;
        }
        if (n < 0 && (-n == EAGAIN || -n == EWOULDBLOCK || -n == EINTR)) {
            ar_sleep_ms(1);
            continue;
        }
        return -1;
    }
    return 0;
}

static int etag_of(const uint8_t *data, size_t len, char *out, size_t cap) {
    uint32_t crc = arwe_crc32(data, len);
    int n = snprintf(out, cap, "\"%08x\"", crc);
    if (n < 0 || (size_t)n >= cap) return -1;
    return 0;
}

/* ------------------------------------------------------------------ */
/* Worker Connection Handler: Non-blocking I/O com Multi-Thread Pool    */
/* ------------------------------------------------------------------ */

static void handle_client_conn(arwe_server_t *s, int fd) {
    ar_socket_set_recv_timeout(fd, ARWE_SERVER_HEADER_TIMEOUT_MS);
    char buf[ARWE_HTTP_MAX_REQUEST];
    size_t total = 0;

    while (s->running) {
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
            send_all(fd, hbuf, hlen);
            send_all(fd, "bad request", 11);
            ar_socket_close(fd);
            return;
        }

        /* Check Keep-Alive: close by default on micro-services unless explicitly keep-alive */
        int keep_alive = 0;
        size_t cn_len = 0;
        const char *cn = arwe_http_header(&req, ARWE_HTTP_H_CONNECTION, &cn_len);
        if (cn && cn_len == 10 && memcmp(cn, "keep-alive", 10) == 0) {
            keep_alive = 1;
        }

        /* Method check */
        int is_head = arwe_http_method_is(&req, "HEAD");
        if (!arwe_http_method_is(&req, "GET") && !is_head) {
            char hbuf[4096];
            size_t hlen = build_head(hbuf, sizeof(hbuf), 405, "Method Not Allowed",
                                     "text/plain", 18, ARWE_CACHE_NO_STORE, keep_alive, NULL);
            send_all(fd, hbuf, hlen);
            send_all(fd, "method not allowed", 18);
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
            /* SPA Fallback: If route has no file extension (e.g. /restrict-area), serve root index.html */
            if (!memchr(clean_path, '.', clean_len)) {
                r = find_route(s, "/", 1);
                if (!r) r = find_route(s, "", 0);
                if (!r) r = find_route(s, "/index.html", 11);
                if (!r) {
                    for (int i = 0; i < s->route_count; i++) {
                        if (s->routes[i].content_type && strstr(s->routes[i].content_type, "text/html") != NULL) {
                            r = &s->routes[i];
                            break;
                        }
                    }
                }
            }
        }
        if (!r) {
            if (s->has_notfound_route && s->notfound_route.data) {
                char hbuf[4096];
                size_t hlen = build_head(hbuf, sizeof(hbuf), 404, "Not Found",
                                         s->notfound_route.content_type,
                                         s->notfound_route.size,
                                         s->notfound_route.cache, keep_alive, NULL);
                if (send_all(fd, hbuf, hlen) < 0) { ar_socket_close(fd); return; }
                if (!is_head && s->notfound_route.size > 0) {
                    if (send_all(fd, s->notfound_route.data, s->notfound_route.size) < 0) {
                        ar_socket_close(fd);
                        return;
                    }
                }
            } else {
                char hbuf[4096];
                size_t hlen = build_head(hbuf, sizeof(hbuf), 404, "Not Found",
                                         "text/plain", 9, ARWE_CACHE_NO_STORE, keep_alive, NULL);
                send_all(fd, hbuf, hlen);
                send_all(fd, "not found", 9);
            }
            if (!keep_alive) { ar_socket_close(fd); return; }
            total = 0;
            continue;
        }

        /* Cache policy: if cache_busting is active, only serve immutable when ?v=<crc32> matches */
        arwe_cache_t eff_cache = r->cache;
        if (s->cache_busting && r->cache == ARWE_CACHE_IMMUTABLE) {
            char expected_v[16];
            uint32_t crc = arwe_crc32(r->data, r->size);
            int ev_len = snprintf(expected_v, sizeof(expected_v), "v=%08x", crc);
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

        /* ETag match for 304 */
        char etag[16];
        int has_etag = (eff_cache == ARWE_CACHE_NO_CACHE && etag_of(r->data, r->size, etag, sizeof(etag)) == 0);
        int not_modified = 0;

        if (has_etag) {
            for (int k = 0; k < req.header_count; k++) {
                if (req.headers[k].name_len == 13 &&
                    memcmp(req.headers[k].name, "If-None-Match", 13) == 0) {
                    if (req.headers[k].value_len == strlen(etag) &&
                        memcmp(req.headers[k].value, etag, strlen(etag)) == 0) {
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
                                     keep_alive, etag);
            if (send_all(fd, hbuf, hlen) < 0) { ar_socket_close(fd); return; }
        } else {
            size_t hlen = build_head(hbuf, sizeof(hbuf), 200, "OK",
                                     r->content_type, r->size,
                                     eff_cache, keep_alive, has_etag ? etag : NULL);
            if (send_all(fd, hbuf, hlen) < 0) { ar_socket_close(fd); return; }
            if (!is_head && r->size > 0) {
                if (send_all(fd, r->data, r->size) < 0) { ar_socket_close(fd); return; }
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

    while (s->running) {
        ar_mutex_lock(s->queue_mutex);

        while (s->running && s->queue_count == 0) {
            ar_cond_wait(s->queue_cond, s->queue_mutex);
        }

        if (!s->running) {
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
    s->running = 0;
    ar_mutex_lock(s->queue_mutex);
    ar_cond_signal(s->queue_cond);
    ar_mutex_unlock(s->queue_mutex);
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
    s->listening_fd = fd;
    s->running = 1;

    /* Inicia a Thread Pool de Alta Concorrência (Multi-Worker Pool) */
    for (int i = 0; i < ARWE_SERVER_WORKERS; i++) {
        s->workers[i] = ar_thread_create(worker_thread_main, s);
        if (s->workers[i]) {
            ar_thread_detach(s->workers[i]);
        }
    }

    printf("[arwe] multi-threaded server listening on %s:%u (%d routes, %d worker threads)\n",
           bind, port, s->route_count, ARWE_SERVER_WORKERS);

    while (s->running) {
        int cfd = ar_socket_accept(fd);
        if (cfd < 0) {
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
    if (s->listening_fd >= 0) {
        ar_socket_close(s->listening_fd);
        s->listening_fd = -1;
    }
    return 0;
}

void arwe_server_free(arwe_server_t *s) {
    if (!s) return;
    arwe_server_stop(s);
    if (s->queue_mutex) ar_mutex_destroy(s->queue_mutex);
    if (s->queue_cond) ar_cond_destroy(s->queue_cond);
    free(s);
}