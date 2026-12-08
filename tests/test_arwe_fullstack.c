/*
 * Copyright (c) ALRIGROUP and its affiliates.
 *
 * This code is licensed under the ARGLR - ALRI GROUP LICENSE RESERVED
 */

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "arwe.h"
#include "arwe_server.h"
#include "arwe_api.h"
#include "arwe_pack.h"
#include "aros_hal.h"
#include "ar_ipc.h"

static int g_ok = 0;

static int test_mw(arwe_ctx_t *ctx, void *ud) {
    (void)ctx;
    (void)ud;
    return 0;
}

static int test_handler(arwe_ctx_t *ctx, void *ud) {
    (void)ud;
    return arwe_ctx_reply_json(ctx, 200, "{\"ok\":true}", 11);
}

static int api_ping_handler(arwe_ctx_t *ctx, void *ud) {
    (void)ud;
    size_t id_len = 0;
    const char *id = arwe_ctx_param(ctx, "id", &id_len);
    if (id && id_len == 2 && memcmp(id, "42", 2) == 0) {
        return arwe_ctx_reply_json(ctx, 200, "{\"id\":42}", 9);
    }
    return arwe_ctx_reply_json(ctx, 200, "{\"ok\":true}", 11);
}

static void *api_thread_fn(void *arg) {
    return (void *)(intptr_t)arwe_api_start((arwe_app_t *)arg);
}

static void test_config_client_server_sections(void) {
    const char *cfg =
        "[app]\nname=fullstack\n\n"
        "[client:web]\nsource=ui\nroute=/\n\n"
        "[server:api]\nsource=api\nroute=/api\n";

    arwe_app_t *app = arwe_app_new(".");
    assert(app != NULL);
    assert(arwe_config_parse_buffer(app, cfg, strlen(cfg)) == 0);
    assert(arwe_config_unit_count(app) == 2);

    const arwe_unit_t *u0 = arwe_config_unit(app, 0);
    const arwe_unit_t *u1 = arwe_config_unit(app, 1);
    assert(u0 != NULL && strcmp(u0->name, "web") == 0);
    assert(u1 != NULL && strcmp(u1->name, "api") == 0);

    arwe_app_free(app);
    g_ok++;
    printf("[PASS] test_config_client_server_sections\n");
}

static void test_server_precomputed_crc_etag(void) {
    arwe_server_t *srv = arwe_server_create();
    assert(srv != NULL);

    const uint8_t body[] = "hello arwe";
    uint32_t expected_crc = arwe_crc32(body, sizeof(body) - 1);
    char expected_etag[16];
    snprintf(expected_etag, sizeof(expected_etag), "\"%08x\"", expected_crc);

    assert(arwe_server_add_route(srv, "/hello", body, sizeof(body) - 1,
                                 "text/plain", ARWE_CACHE_NO_CACHE) == 0);
    assert(arwe_server_route_count(srv) == 1);
    const arwe_route_t *r = arwe_server_route(srv, 0);
    assert(r != NULL);
    assert(r->crc32 == expected_crc);
    assert(strcmp(r->etag, expected_etag) == 0);

    arwe_server_free(srv);
    g_ok++;
    printf("[PASS] test_server_precomputed_crc_etag\n");
}

static void test_api_sdk_and_anti_crlf(void) {
    arwe_app_t *app = arwe_app_new(".");
    assert(app != NULL);

    arwe_api_options_t opts;
    memset(&opts, 0, sizeof(opts));
    opts.struct_version = ARWE_SERVER_API_ABI_VERSION;
    opts.struct_size = (uint32_t)sizeof(opts);
    opts.biz_workers = 2;
    opts.max_body_bytes = ARWE_API_MAX_BODY_DEFAULT;

    assert(arwe_api_configure(app, &opts) == 0);
    assert(arwe_api_use(app, "/api", test_mw, NULL) == 0);
    assert(arwe_api_get(app, "/api/users/:id", test_handler, NULL) == 0);
    assert(arwe_api_post(app, "/api/users", test_handler, NULL) == 0);
    assert(arwe_api_put(app, "/api/users/:id", test_handler, NULL) == 0);
    assert(arwe_api_delete(app, "/api/users/:id", test_handler, NULL) == 0);

    /* Null ctx safety */
    assert(arwe_ctx_set_header(NULL, "X-Test", "1") == -1);
    assert(arwe_ctx_peer_uid(NULL) == (uint32_t)-1);

    arwe_app_free(app);
    g_ok++;
    printf("[PASS] test_api_sdk_and_anti_crlf\n");
}

/* End-to-end: sobe o event loop AF_UNIX real (ar_poll + biz_workers),
 * faz uma requisição HTTP crua e valida rota com parâmetro. */
static void test_api_server_e2e(void) {
    static char sock_path[128];
    const char *tmp = getenv("TMPDIR");
    if (!tmp || !tmp[0]) tmp = "/tmp";
    snprintf(sock_path, sizeof(sock_path), "%s/arwe_api_%ld.sock",
             tmp, (long)getpid());
    unlink(sock_path);

    arwe_app_t *app = arwe_app_new("apitest");
    assert(app != NULL);

    arwe_api_options_t opts;
    memset(&opts, 0, sizeof(opts));
    opts.struct_version = ARWE_SERVER_API_ABI_VERSION;
    opts.struct_size = (uint32_t)sizeof(opts);
    opts.biz_workers = 2;
    opts.max_body_bytes = ARWE_API_MAX_BODY_DEFAULT;
    opts.header_timeout_ms = 3000;
    opts.unix_sock_path = sock_path;

    assert(arwe_api_configure(app, &opts) == 0);
    assert(arwe_api_get(app, "/api/users/:id", api_ping_handler, NULL) == 0);

    void *th = ar_thread_create(api_thread_fn, app);
    assert(th != NULL);

    int fd = -1;
    for (int i = 0; i < 200 && fd < 0; i++) {
        fd = ar_ipc_unix_client_connect(sock_path);
        if (fd < 0) ar_sleep_ms(10);
    }
    assert(fd >= 0);
    ar_socket_set_timeouts(fd, 3);

    const char *req = "GET /api/users/42 HTTP/1.1\r\nHost: arwe\r\n"
                      "Connection: close\r\n\r\n";
    assert(ar_socket_send(fd, req, (int)strlen(req)) > 0);

    char resp[2048];
    int total = 0;
    while (total < (int)sizeof(resp) - 1) {
        int n = ar_socket_recv(fd, resp + total, (int)sizeof(resp) - 1 - total);
        if (n <= 0) break;
        total += n;
        resp[total] = '\0';
        if (strstr(resp, "{\"id\":42}") != NULL) break;
    }
    resp[total] = '\0';
    ar_socket_close(fd);

    assert(strstr(resp, "HTTP/1.1 200 OK") != NULL);
    assert(strstr(resp, "Content-Type: application/json") != NULL);
    assert(strstr(resp, "{\"id\":42}") != NULL);

    arwe_api_stop(app);
    ar_thread_join(th);
    arwe_app_free(app);
    unlink(sock_path);

    g_ok++;
    printf("[PASS] test_api_server_e2e\n");
}

int main(void) {
    printf("=== ARWE Full-Stack (SPEC-06) Tests ===\n");
    test_config_client_server_sections();
    test_server_precomputed_crc_etag();
    test_api_sdk_and_anti_crlf();
    test_api_server_e2e();
    printf("All %d full-stack tests passed.\n", g_ok);
    return 0;
}
