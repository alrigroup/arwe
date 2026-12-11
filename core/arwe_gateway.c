/*
 * Copyright (c) ALRIGROUP and its affiliates.
 *
 * This code is licensed under the ARGLR - ALRI GROUP LICENSE RESERVED
 * found in the LICENSE file in the root directory of this source tree
 * and at: https://github.com/alrigroup/licenses/tree/main
 */

#include "arwe_gateway.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "ar_ipc.h"
#include "aros_hal.h"
#include "arwe_config.h"

#define ARWE_GATEWAY_DEFAULT_PORT 9500
#define ARWE_GATEWAY_MAX_ATTEMPTS 30
#define ARWE_GATEWAY_RECV_TIMEOUT_MS 800
#define ARWE_GATEWAY_IDLE_ROUNDS 60
#define ARWE_GATEWAY_SLEEP_MS 1000

static arwe_server_t *g_server = NULL;
static char g_app_name[64] = {0};

typedef struct {
  char host[64];
  uint16_t port;
  char route_host[128];
  char route_path[128];
  char route_mode[16];
  char route_rl[32];
  char server_bind[64];
  uint16_t server_port;
} arwe_gw_cfg_t;

/* lê [arws] + [app] do config */
static void gateway_read_cfg(arwe_app_t *app, arwe_gw_cfg_t *cfg) {
  memset(cfg, 0, sizeof(*cfg));

  const char *gw = arwe_config_get(app, "arws", "gateway", "127.0.0.1:9500");
  /* divide host:port */
  const char *colon = strrchr(gw, ':');
  if (colon) {
    size_t hl = (size_t)(colon - gw);
    if (hl > 0 && hl < sizeof(cfg->host)) {
      memcpy(cfg->host, gw, hl);
      cfg->host[hl] = '\0';
    }
    char *end = NULL;
    errno = 0;
    long p = strtol(colon + 1, &end, 10);
    if (errno == 0 && end && end != colon + 1 && *end == '\0' &&
        p > 0 && p <= 65535) {
      cfg->port = (uint16_t)p;
    } else {
      cfg->port = ARWE_GATEWAY_DEFAULT_PORT;
    }
  } else {
    snprintf(cfg->host, sizeof(cfg->host), "%s", gw);
    cfg->port = ARWE_GATEWAY_DEFAULT_PORT;
  }

  snprintf(cfg->route_host, sizeof(cfg->route_host), "%s",
           arwe_config_get(app, "arws", "route.host", "localhost"));
  snprintf(cfg->route_path, sizeof(cfg->route_path), "%s",
           arwe_config_get(app, "arws", "route.path", ""));
  snprintf(cfg->route_mode, sizeof(cfg->route_mode), "%s",
           arwe_config_get(app, "arws", "route.mode", "production"));
  snprintf(cfg->route_rl, sizeof(cfg->route_rl), "%s",
           arwe_config_get(app, "arws", "route.rl", ""));
  snprintf(cfg->server_bind, sizeof(cfg->server_bind), "%s",
           arwe_config_get(app, "app", "bind", "127.0.0.1"));
  cfg->server_port = (uint16_t)arwe_config_get_int(app, "app", "port", 3001);
}

static int gw_register_single_route(int fd, const char *name, const char *path,
                                    const arwe_gw_cfg_t *cfg) {
  char payload[512];
  int len;
  if (cfg->route_rl[0]) {
    len = snprintf(payload, sizeof(payload),
                   "%s %s %s %s %s proxy=http://%s:%u type=proxy rl=%s", name,
                   path, "GET,HEAD", cfg->route_host, cfg->route_mode,
                   cfg->server_bind, cfg->server_port, cfg->route_rl);
  } else {
    len = snprintf(payload, sizeof(payload),
                   "%s %s %s %s %s proxy=http://%s:%u type=proxy", name, path,
                   "GET,HEAD", cfg->route_host, cfg->route_mode, cfg->server_bind,
                   cfg->server_port);
  }
  if (len <= 0 || len >= (int)sizeof(payload))
    return -1;

  if (ar_ipc_send_frame(fd, IPC_REGISTER, payload, (uint32_t)len + 1) != 0)
    return -1;

  int type = 0;
  char ack[128];
  uint32_t alen = sizeof(ack);
  if (ar_ipc_recv_frame(fd, &type, ack, &alen) != 0)
    return -1;
  if (type != IPC_ACK)
    return -1;

  return 0;
}

static int is_localhost_domain(const char *host) {
  if (!host || !host[0])
    return 0;
  if (strcasecmp(host, "localhost") == 0 || strcmp(host, "127.0.0.1") == 0)
    return 1;
  size_t len = strlen(host);
  if (len > 10 && strcasecmp(host + len - 10, ".localhost") == 0)
    return 1;
  return 0;
}

static int gw_register_host_routes(int fd, const char *name, const char *host,
                                   const arwe_gw_cfg_t *cfg,
                                   arwe_server_t *server) {
  arwe_gw_cfg_t host_cfg = *cfg;
  snprintf(host_cfg.route_host, sizeof(host_cfg.route_host), "%.*s",
           (int)(sizeof(host_cfg.route_host) - 1), host);

  /* Domínios localhost / *.localhost são ambientes de teste -> modo test */
  if (is_localhost_domain(host)) {
    snprintf(host_cfg.route_mode, sizeof(host_cfg.route_mode), "test");
  }

  /* 1. Se route.path no config.arwe for explícito (ex: wildcard), registra */
  if (host_cfg.route_path[0] != '\0' &&
      strcmp(host_cfg.route_path, "none") != 0) {
    if (gw_register_single_route(fd, name, host_cfg.route_path, &host_cfg) ==
        0) {
      printf("[arwe] registered GET %s host=%s -> proxy://%s:%u\n",
             host_cfg.route_path, host_cfg.route_host, host_cfg.server_bind,
             host_cfg.server_port);
    }
  }

  /* 2. Cadastra todas as rotas específicas conhecidas do servidor.
     Se route.path for um prefixo específico (ex: /restrict-area*), não
     registra rotas fora desse prefixo (como /robots.txt ou /sitemap.xml)
     para não sobrescrever outro app no mesmo host. */
  size_t prefix_len = 0;
  int has_subpath_prefix = 0;
  if (host_cfg.route_path[0] == '/' &&
      strcmp(host_cfg.route_path, "/") != 0 &&
      strcmp(host_cfg.route_path, "/*") != 0) {
    has_subpath_prefix = 1;
    prefix_len = strlen(host_cfg.route_path);
    if (prefix_len > 0 && host_cfg.route_path[prefix_len - 1] == '*') {
      prefix_len--;
    }
    while (prefix_len > 1 && host_cfg.route_path[prefix_len - 1] == '/') {
      prefix_len--;
    }
  }

  if (server) {
    int n = arwe_server_route_count(server);
    for (int i = 0; i < n; i++) {
      const arwe_route_t *r = arwe_server_route(server, i);
      if (!r || !r->path || r->path[0] == '\0')
        continue;

      if (has_subpath_prefix &&
          (strncmp(r->path, host_cfg.route_path, prefix_len) != 0 ||
           (r->path[prefix_len] != '\0' && r->path[prefix_len] != '/'))) {
        continue;
      }

      if (gw_register_single_route(fd, name, r->path, &host_cfg) == 0) {
        printf("[arwe] registered GET %s host=%s -> proxy://%s:%u\n", r->path,
               host_cfg.route_host, host_cfg.server_bind, host_cfg.server_port);
      }
    }
  }

  return 0;
}

static int gw_register(int fd, const char *name, const arwe_gw_cfg_t *cfg,
                       arwe_server_t *server) {
  char hosts_buf[256];
  snprintf(hosts_buf, sizeof(hosts_buf), "%s", cfg->route_host);

  /* Suporta múltiplos hosts separados por vírgula ou espaço (ex:
   * "alrigroup.com, localhost") */
  char *p = hosts_buf;
  while (*p) {
    while (*p == ' ' || *p == '\t' || *p == ',')
      p++;
    if (!*p)
      break;
    char *start = p;
    while (*p && *p != ' ' && *p != '\t' && *p != ',')
      p++;
    char saved = *p;
    *p = '\0';

    gw_register_host_routes(fd, name, start, cfg, server);

    if (saved)
      p++;
  }

  return 0;
}

static void build_routes_text(arwe_server_t *server, char *out, int size) {
  int used = 0;
  int n = arwe_server_route_count(server);
  for (int i = 0; i < n; i++) {
    const arwe_route_t *r = arwe_server_route(server, i);
    int k =
        snprintf(out + used, (size_t)(size - used), "%-16s %s (%zu bytes)\n",
                 r->path, r->content_type, r->size);
    if (k < 0 || used + k >= size)
      break;
    used += k;
  }
  out[used] = '\0';
}

static void handle_query(int fd, arwe_server_t *server, const char *q,
                         int len) {
  char cmd[128] = {0};
  int i = 0;
  while (i < len && i < 127 && q[i] != ' ' && q[i] != '\t' && q[i] != '\n') {
    cmd[i] = q[i];
    i++;
  }

  char resp[4096];
  int rlen = 0;
  if (strcmp(cmd, "help") == 0 || strcmp(cmd, "--help") == 0 ||
      strcmp(cmd, "-h") == 0 || cmd[0] == '\0') {
    rlen = snprintf(resp, sizeof(resp),
                    "ARWE Web Application '%s' v0.2.0 (Self-Registered)\n\n"
                    "Supported Commands:\n"
                    "  status                - View application health and "
                    "active route count\n"
                    "  routes                - List all embedded .arweb static "
                    "views and endpoints\n"
                    "  ping                  - Check app responsiveness\n",
                    g_app_name[0] ? g_app_name : "web_app");
  } else if (strcmp(cmd, "ping") == 0) {
    rlen = snprintf(resp, sizeof(resp), "pong");
  } else if (strcmp(cmd, "status") == 0) {
    rlen = snprintf(resp, sizeof(resp), "%s RUNNING routes=%d",
                    g_app_name[0] ? g_app_name : "arwe",
                    arwe_server_route_count(server));
  } else if (strcmp(cmd, "routes") == 0) {
    rlen = snprintf(resp, sizeof(resp), "%s", "arwe routes: (list below)\n");
    int used = rlen;
    char list[2048];
    build_routes_text(server, list, sizeof(list));
    int k = snprintf(resp + used, sizeof(resp) - (size_t)used, "%s", list);
    if (k > 0)
      rlen += k;
    if (rlen >= (int)sizeof(resp))
      rlen = (int)sizeof(resp) - 1;
  } else {
    rlen = snprintf(resp, sizeof(resp), "unknown command: %s", cmd);
  }
  if (rlen < 0)
    rlen = 0;
  if (rlen >= (int)sizeof(resp))
    rlen = (int)sizeof(resp) - 1;

  ar_ipc_send_frame(fd, IPC_QUERY_RESP, resp, (uint32_t)rlen + 1);
}

/* loop de controle: heartbeat quando ocioso, responde queries */
static void gw_control_loop(int fd, arwe_server_t *server) {
  ar_socket_set_recv_timeout(fd, ARWE_GATEWAY_RECV_TIMEOUT_MS);

  char buf[AR_IPC_BUF_SIZE];
  int idle = 0;

  while (1) {
    int type = 0;
    uint32_t len = sizeof(buf);
    int r = ar_ipc_recv_frame(fd, &type, buf, &len);
    if (r == 0) {
      idle = 0;
      if (type == IPC_QUERY) {
        handle_query(fd, server, buf, (int)len);
      }
      continue;
    }

    idle++;
    if (idle > ARWE_GATEWAY_IDLE_ROUNDS)
      break;

    if (ar_ipc_send_frame(fd, IPC_HEARTBEAT, NULL, 0) < 0)
      break;
  }

  ar_socket_close(fd);
  printf("[arwe] control channel closed\n");
}

/* ------------------------------------------------------------------ */

static void *gateway_thread(void *arg) {
  arwe_app_t *app = (arwe_app_t *)arg;

  arwe_gw_cfg_t cfg;
  gateway_read_cfg(app, &cfg);

  char name[64];
  snprintf(name, sizeof(name), "%s", arwe_app_name(app));
  snprintf(g_app_name, sizeof(g_app_name), "%s", name);

  printf("[arwe] gateway %s:%u (route %s host=%s)\n", cfg.host, cfg.port,
         cfg.route_path, cfg.route_host);

  arwe_server_t *server = arwe_server_for_gateway();

  /* registro/controle com reconexão e backoff (padrão home_server) */
  for (int attempt = 1; attempt <= ARWE_GATEWAY_MAX_ATTEMPTS; attempt++) {
    int fd = ar_socket_create(1);
    if (fd >= 0 && ar_socket_connect(fd, cfg.host, cfg.port) == 0) {
      if (gw_register(fd, name, &cfg, server) == 0) {
        printf("[arwe] routes registered + control channel open (attempt %d)\n",
               attempt);
        gw_control_loop(fd, server);
        printf("[arwe] control channel lost, reconnecting...\n");
        ar_sleep_ms(ARWE_GATEWAY_SLEEP_MS);
        continue;
      }
    }
    if (fd >= 0)
      ar_socket_close(fd);
    printf("[arwe] register retry %d/%d\n", attempt, ARWE_GATEWAY_MAX_ATTEMPTS);
    ar_sleep_ms(ARWE_GATEWAY_SLEEP_MS);
  }

  fprintf(stderr, "[arwe] failed to register routes after %d attempts\n",
          ARWE_GATEWAY_MAX_ATTEMPTS);
  return NULL;
}

arwe_server_t *arwe_server_for_gateway(void) { return g_server; }

int arwe_gateway_start(arwe_app_t *app, arwe_server_t *server) {
  if (!app || !server)
    return -1;
  g_server = server;
  snprintf(g_app_name, sizeof(g_app_name), "%s", arwe_app_name(app));

  void *th = ar_thread_create(gateway_thread, app);
  if (!th)
    return -1;
  ar_thread_detach(th);
  return 0;
}