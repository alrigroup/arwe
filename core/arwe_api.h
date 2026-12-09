/*
 * Copyright (c) ALRIGROUP and its affiliates.
 *
 * This code is licensed under the ARGLR - ALRI GROUP LICENSE RESERVED
 * found in the LICENSE file in the root directory of this source tree
 * and at: https://github.com/alrigroup/licenses/tree/main
 */

#ifndef ARWE_API_H
#define ARWE_API_H

#include "arwe.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Inicia o servidor ARWE API (AF_UNIX non-blocking + ArPoll + ar_eventfd + biz_workers).
 * Bloqueia até arwe_api_stop(). Retorna 0 em parada limpa, -1 em erro. */
int arwe_api_start(arwe_app_t *app);
void arwe_api_stop(arwe_app_t *app);

#ifdef __cplusplus
}
#endif

#endif /* ARWE_API_H */
