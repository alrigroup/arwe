/*
 * Copyright (c) ALRIGROUP and its affiliates.
 *
 * This code is licensed under the ARGLR - ALRI GROUP LICENSE RESERVED
 * found in the LICENSE file in the root directory of this source tree
 * and at: https://github.com/alrigroup/licenses/tree/main
 */

#ifndef ARWE_OBFUSCATOR_H
#define ARWE_OBFUSCATOR_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Format full combined copyright header (ARWE + Developer Custom) into out_buf. */
size_t arwe_format_copyright(char *out_buf, size_t out_buf_cap, const char *custom_copyright);

/* Obfuscate JavaScript using ARWE Obfuscator v2 (AST-level via javascript-obfuscator,
   zero dynamic codegen, CSP script-src 'self' safe).
   Returns newly allocated string (must be freed with free()) and fills *out_len.
   Fails closed (returns NULL and sets *out_len = 0) if AST obfuscation is
   unavailable, fails, or on memory error / invalid input. */
char *arwe_obfuscate_js(const char *js_src, size_t src_len,
                        const char *custom_copyright, size_t *out_len);

/* Strip custom debug sections and non-essential names from WebAssembly bytecode (WASM v1).
   Mutates wasm buffer in-place or returns new size *out_len.
   Returns 0 on success, -1 on error. */
int arwe_obfuscate_wasm(uint8_t *wasm_data, size_t wasm_len, size_t *out_len);

#ifdef __cplusplus
}
#endif

#endif /* ARWE_OBFUSCATOR_H */
