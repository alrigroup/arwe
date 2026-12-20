/*
 * Copyright (c) ALRIGROUP and its affiliates.
 *
 * This code is licensed under the ARGLR - ALRI GROUP LICENSE RESERVED
 * found in the LICENSE file in the root directory of this source tree
 * and at: https://github.com/alrigroup/licenses/tree/main
 */

#ifndef ARWE_H
#define ARWE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ARWE_VERSION "0.2.3"

/* Limites rígidos de segurança do parser/contêiner (anti-bomba). */
#define ARWE_CFG_MAX_FILE        (64 * 1024)
#define ARWE_CFG_MAX_KEYS        256
#define ARWE_CFG_MAX_SECTIONS    16
#define ARWE_CFG_KEY_MAX         63
#define ARWE_CFG_VAL_MAX         4095
#define ARWE_CFG_SECT_MAX        63

#define ARWE_UNIT_MAX_NAME       63
#define ARWE_UNIT_MAX_SOURCE     1023
#define ARWE_UNIT_MAX_ENTRY      255
#define ARWE_UNIT_MAX_FILES      16
#define ARWE_UNIT_MAX_LANGS      8

#define ARWE_ARWEB_MAGIC         "ALRIGROUP@ARWEB"
#define ARWE_ARWEB_VERSION       1
#define ARWE_ARWEB_MAX_SECTIONS  64
#define ARWE_ARWEB_NAME_MAX      31

typedef struct arwe_app arwe_app_t;

/* Unit lógica declarada em config.arwe ([unit:<nome>]). */
typedef struct {
    char name[ARWE_UNIT_MAX_NAME + 1];
    char source[ARWE_UNIT_MAX_SOURCE + 1];
    char entry[ARWE_UNIT_MAX_ENTRY + 1];
    char route[ARWE_UNIT_MAX_ENTRY + 1];
    char files[ARWE_UNIT_MAX_FILES][ARWE_UNIT_MAX_ENTRY + 1];
    int  file_count;
    char langs[ARWE_UNIT_MAX_LANGS][16];
    int  lang_count;
    int  obfuscate;
    int  auth_tier;
    int  auth_min_asal;
    char auth_required_flags[256];
    char spa_routes[512];
    char copyright[4096];
} arwe_unit_t;

/* App: detém config parseada + resultados do builder. */
arwe_app_t *arwe_app_new(const char *name);
void arwe_app_free(arwe_app_t *app);
const char *arwe_app_name(const arwe_app_t *app);
const char *arwe_app_root(const arwe_app_t *app);

/* config.arwe */
int arwe_config_load(arwe_app_t *app, const char *path);
int arwe_config_parse_buffer(arwe_app_t *app, const char *buf, size_t len);
const char *arwe_config_get(const arwe_app_t *app, const char *section, const char *key,
                            const char *def);
int arwe_config_get_int(const arwe_app_t *app, const char *section, const char *key,
                        int def);
int arwe_config_get_bool(const arwe_app_t *app, const char *section, const char *key,
                         int def);
int arwe_config_unit_count(const arwe_app_t *app);
const arwe_unit_t *arwe_config_unit(const arwe_app_t *app, int idx);
const char *arwe_config_last_error(const arwe_app_t *app);

/* Builder (Fase 1) */
int arwe_builder_execute(arwe_app_t *app);
int arwe_builder_execute_out(arwe_app_t *app, const char *out_dir);

/* Mount (Fase 2): build no start -> carrega .arweb em memória -> serve
   (event loop) + registra rotas no arws (gateway em thread separada).
   Bloqueia rodando o event loop do servidor até erro/parada. */
int arwe_mount(arwe_app_t *app);

/* ------------------------------------------------------------------ */
/* SPEC-06: SDK Público Full-Stack (ARWE Server v0.3.0)               */
/* ------------------------------------------------------------------ */
#define ARWE_SERVER_API_ABI_VERSION 1U
#define ARWE_API_MAX_BODY_DEFAULT   (1024 * 1024) /* 1 MiB default anti-DoS */

typedef struct arwe_ctx arwe_ctx_t;

typedef int (*arwe_api_handler_fn)(arwe_ctx_t *ctx, void *user_data);
typedef int (*arwe_api_middleware_fn)(arwe_ctx_t *ctx, void *user_data); /* 0 = continua, !=0 = interrompe/já respondeu */

typedef struct arwe_api_options {
    uint32_t struct_version;
    uint32_t struct_size;
    uint32_t io_workers;        /* 0 = auto (ar_cpu_online_count) */
    uint32_t biz_workers;       /* Default: 2 * io_workers para handlers síncronos DB/Crypto */
    size_t   max_body_bytes;    /* Teto rígido de Content-Length */
    uint32_t header_timeout_ms;
    const char *unix_sock_path; /* NULL = auto (/run/alrios/arws/<app_name>.sock) */
} arwe_api_options_t;

/* Registro de Rotas e Middlewares do ARWE Server */
int arwe_api_configure(arwe_app_t *app, const arwe_api_options_t *opts);
int arwe_api_use(arwe_app_t *app, const char *prefix, arwe_api_middleware_fn mw, void *user_data);
int arwe_api_route(arwe_app_t *app, const char *method, const char *pattern,
                   arwe_api_handler_fn handler, void *user_data);
int arwe_api_get(arwe_app_t *app, const char *pattern, arwe_api_handler_fn h, void *ud);
int arwe_api_post(arwe_app_t *app, const char *pattern, arwe_api_handler_fn h, void *ud);
int arwe_api_put(arwe_app_t *app, const char *pattern, arwe_api_handler_fn h, void *ud);
int arwe_api_delete(arwe_app_t *app, const char *pattern, arwe_api_handler_fn h, void *ud);

/* Leitura Segura do Contexto (Zero-Copy Slices dentro do Buffer da Requisição) */
const char *arwe_ctx_method(const arwe_ctx_t *ctx, size_t *out_len);
const char *arwe_ctx_path(const arwe_ctx_t *ctx, size_t *out_len);
const char *arwe_ctx_param(const arwe_ctx_t *ctx, const char *name, size_t *out_len); /* Ex: /users/:id */
const char *arwe_ctx_query(const arwe_ctx_t *ctx, const char *key, size_t *out_len);
const char *arwe_ctx_header(const arwe_ctx_t *ctx, const char *name, size_t *out_len);
const uint8_t *arwe_ctx_body(const arwe_ctx_t *ctx, size_t *out_len);
const char *arwe_ctx_trace_id(const arwe_ctx_t *ctx);
uint32_t    arwe_ctx_peer_uid(const arwe_ctx_t *ctx); /* Validado via SO_PEERCRED no AF_UNIX */

/* Resposta Blindada (Rejeita \r ou \n em headers — Anti-CRLF Injection) */
int arwe_ctx_set_header(arwe_ctx_t *ctx, const char *name, const char *value);
int arwe_ctx_reply_bytes(arwe_ctx_t *ctx, int status, const char *content_type,
                         const void *body, size_t body_len);
int arwe_ctx_reply_json(arwe_ctx_t *ctx, int status, const char *json_utf8, size_t json_len);
int arwe_ctx_reply_error(arwe_ctx_t *ctx, int status, const char *code, const char *message);

#ifdef __cplusplus
}
#endif

#endif /* ARWE_H */