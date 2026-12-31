/*
 * Copyright (c) ALRIGROUP and its affiliates.
 *
 * This code is licensed under the ARGLR - ALRI GROUP LICENSE RESERVED
 * found in the LICENSE file in the root directory of this source tree
 * and at: https://github.com/alrigroup/licenses/tree/main
 */

#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "arwe_obfuscator.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

/* ------------------------------------------------------------------ */
/* ARWE Obfuscator v2: Zero-Eval AST JS Obfuscator + WASM Stripper    */
/*                                                                    */
/* Security guarantees:                                               */
/*  1. Mandatory Official ARWE Copyright Header (+ custom developer)  */
/*  2. Real AST-level JS obfuscation via tools/arwe_obfuscate_ast.mjs */
/*  3. Strict CSP script-src 'self' compliance (zero dynamic codegen) */
/*  4. Fail-closed: returns NULL if AST obfuscation is unavailable    */
/*  5. WASM v1 debug section stripping (name / producers / source*)   */
/* ------------------------------------------------------------------ */

static char *ensure_cap(char *buf, size_t *cap, size_t need) {
    if (need + 32 <= *cap) return buf;
    size_t new_cap = (*cap * 2 > need + 64) ? *cap * 2 : need + 1024;
    char *p = (char *)realloc(buf, new_cap);
    if (!p) {
        free(buf);
        return NULL;
    }
    *cap = new_cap;
    return p;
}

static const char ARWE_COPYRIGHT_HEADER[] =
    "/*\n"
    " * Copyright (c) ALRIGROUP and its affiliates.\n"
    " *\n"
    " * This code is developed using ARWE (ALRI WEB ENGINE)\n"
    " *\n"
    " * ARWE code is licensed under the ARGLFU - ALRI GROUP LICENSE FREE USE\n"
    " * found in the LICENSE file in the root directory of this source tree\n"
    " * and at: https://github.com/alrigroup/licenses/tree/main\n"
    " */\n";

size_t arwe_format_copyright(char *out_buf, size_t out_buf_cap, const char *custom_copyright) {
    if (!out_buf || out_buf_cap == 0) return 0;
    size_t header_len = 0;
    if (custom_copyright && custom_copyright[0] != '\0') {
        size_t cpy_len = strlen(custom_copyright);
        int ends_with_nl = (cpy_len > 0 && custom_copyright[cpy_len - 1] == '\n');

        int n = snprintf(out_buf, out_buf_cap,
            "%s"
            "%s%s",
            ARWE_COPYRIGHT_HEADER,
            custom_copyright,
            ends_with_nl ? "" : "\n");
        if (n < 0) return 0;
        header_len = (size_t)n;
    } else {
        int n = snprintf(out_buf, out_buf_cap, "%s", ARWE_COPYRIGHT_HEADER);
        if (n < 0) return 0;
        header_len = (size_t)n;
    }
    if (header_len >= out_buf_cap) header_len = out_buf_cap - 1;
    return header_len;
}

static int try_helper_path(const char *candidate, char *out_buf, size_t out_cap) {
    if (!candidate || !candidate[0]) return 0;
    if (access(candidate, R_OK) != 0) return 0;
    int n = snprintf(out_buf, out_cap, "%s", candidate);
    if (n < 0 || (size_t)n >= out_cap) return 0;
    return 1;
}

/*
 * Resolve tools/arwe_obfuscate_ast.mjs via environment variables, executable
 * location, relative working directory paths, or PATH.
 * No hardcoded user home directories are permitted.
 */
static int resolve_ast_helper(char *out_buf, size_t out_cap) {
    /* 1. Explicit helper path override */
    const char *env_helper = getenv("ARWE_OBFUSCATOR_HELPER");
    if (env_helper && env_helper[0]) {
        /* If explicitly set, honor it strictly (fail closed if unreadable). */
        return try_helper_path(env_helper, out_buf, out_cap);
    }

    /* 2. ARWE_ROOT / ARWE_HOME environment variables */
    static const char *const root_envs[] = { "ARWE_ROOT", "ARWE_HOME", NULL };
    for (int i = 0; root_envs[i]; i++) {
        const char *root = getenv(root_envs[i]);
        if (root && root[0]) {
            char cand[PATH_MAX];
            int n = snprintf(cand, sizeof(cand), "%s/tools/arwe_obfuscate_ast.mjs", root);
            if (n > 0 && (size_t)n < sizeof(cand) && try_helper_path(cand, out_buf, out_cap)) {
                return 1;
            }
        }
    }

    /* 3. Relative to current working directory */
    static const char *const rel_candidates[] = {
        "tools/arwe_obfuscate_ast.mjs",
        "../tools/arwe_obfuscate_ast.mjs",
        NULL
    };
    for (int i = 0; rel_candidates[i]; i++) {
        if (try_helper_path(rel_candidates[i], out_buf, out_cap)) {
            return 1;
        }
    }

    /* 4. Relative to the running executable (/proc/self/exe on Linux) */
    char exe_path[PATH_MAX];
    ssize_t exe_len = readlink("/proc/self/exe", exe_path, sizeof(exe_path) - 1);
    if (exe_len > 0) {
        exe_path[exe_len] = '\0';
        char *slash = strrchr(exe_path, '/');
        if (slash) {
            *slash = '\0';
            char cand[PATH_MAX];
            int n = snprintf(cand, sizeof(cand), "%s/tools/arwe_obfuscate_ast.mjs", exe_path);
            if (n > 0 && (size_t)n < sizeof(cand) && try_helper_path(cand, out_buf, out_cap)) {
                return 1;
            }
            n = snprintf(cand, sizeof(cand), "%s/../tools/arwe_obfuscate_ast.mjs", exe_path);
            if (n > 0 && (size_t)n < sizeof(cand) && try_helper_path(cand, out_buf, out_cap)) {
                return 1;
            }
        }
    }

    /* 5. Search PATH for arwe_obfuscate_ast.mjs */
    const char *path_env = getenv("PATH");
    if (path_env && path_env[0]) {
        const char *p = path_env;
        while (*p) {
            const char *colon = strchr(p, ':');
            size_t dir_len = colon ? (size_t)(colon - p) : strlen(p);
            if (dir_len > 0 && dir_len < PATH_MAX - 32) {
                char cand[PATH_MAX];
                int n = snprintf(cand, sizeof(cand), "%.*s/arwe_obfuscate_ast.mjs",
                                 (int)dir_len, p);
                if (n > 0 && (size_t)n < sizeof(cand) && try_helper_path(cand, out_buf, out_cap)) {
                    return 1;
                }
            }
            if (!colon) break;
            p = colon + 1;
        }
    }

    return 0;
}

char *arwe_obfuscate_js(const char *js_src, size_t src_len,
                        const char *custom_copyright, size_t *out_len) {
    if (out_len) *out_len = 0;
    if (!js_src) return NULL;

    /* Assemble full copyright header: ARWE Header + Custom Developer Header */
    char full_header[4096];
    size_t header_len = arwe_format_copyright(full_header, sizeof(full_header), custom_copyright);

    if (src_len == 0) {
        char *empty = (char *)malloc(header_len + 1);
        if (!empty) return NULL;
        memcpy(empty, full_header, header_len);
        empty[header_len] = '\0';
        if (out_len) *out_len = header_len;
        return empty;
    }

    /* 1. Pre-pass: strip comments while preserving string/template/regex literals */
    size_t cap = src_len + 1024;
    char *out = (char *)malloc(cap);
    if (!out) return NULL;

    size_t w = 0;
    size_t r = 0;
    int in_single_comment = 0;
    int in_multi_comment = 0;
    char last_sig = '\0';

    while (r < src_len) {
        char c = js_src[r];

        if (in_single_comment) {
            if (c == '\n' || c == '\r') {
                in_single_comment = 0;
                if (w > 0 && out[w - 1] != '\n' && out[w - 1] != ';' &&
                    out[w - 1] != '{' && out[w - 1] != '}') {
                    out = ensure_cap(out, &cap, w + 2);
                    if (!out) return NULL;
                    out[w++] = '\n';
                    last_sig = '\n';
                }
            }
            r++;
            continue;
        }

        if (in_multi_comment) {
            if (c == '*' && r + 1 < src_len && js_src[r + 1] == '/') {
                in_multi_comment = 0;
                r += 2;
                continue;
            }
            r++;
            continue;
        }

        if (c == '/' && r + 1 < src_len) {
            char next = js_src[r + 1];
            if (next == '/') {
                in_single_comment = 1;
                r += 2;
                continue;
            } else if (next == '*') {
                in_multi_comment = 1;
                r += 2;
                continue;
            } else if (last_sig == '\0' || strchr("(,=:[!&|?{};\n+-*%^~<>", last_sig) != NULL) {
                /* Regex literal: preserve intact without stripping comment sequences inside */
                int in_char_class = 0;
                out = ensure_cap(out, &cap, w + 16);
                if (!out) return NULL;
                out[w++] = '/';
                r++;
                while (r < src_len) {
                    out = ensure_cap(out, &cap, w + 16);
                    if (!out) return NULL;
                    char rc = js_src[r++];
                    out[w++] = rc;
                    if (rc == '\\') {
                        if (r < src_len) out[w++] = js_src[r++];
                        continue;
                    }
                    if (rc == '[') {
                        in_char_class = 1;
                        continue;
                    }
                    if (rc == ']') {
                        in_char_class = 0;
                        continue;
                    }
                    if (rc == '/' && !in_char_class) {
                        break;
                    }
                    if (rc == '\n' || rc == '\r') {
                        break;
                    }
                }
                last_sig = '/';
                continue;
            }
        }

        /* String Literal / Template Literal: preserve intact */
        if (c == '"' || c == '\'' || c == '`') {
            char quote = c;
            r++;
            out = ensure_cap(out, &cap, w + 16);
            if (!out) return NULL;
            out[w++] = quote;

            while (r < src_len) {
                out = ensure_cap(out, &cap, w + 16);
                if (!out) return NULL;
                char sc = js_src[r];
                if (sc == '\\') {
                    out[w++] = '\\';
                    r++;
                    if (r < src_len) out[w++] = js_src[r++];
                    continue;
                }
                if (sc == quote) {
                    out[w++] = quote;
                    r++;
                    break;
                }
                out[w++] = sc;
                r++;
            }
            last_sig = quote;
            continue;
        }

        /* Normal character */
        out = ensure_cap(out, &cap, w + 16);
        if (!out) return NULL;
        out[w++] = c;
        if (!isspace((unsigned char)c) || c == '\n') {
            last_sig = c;
        }
        r++;
    }

    out = ensure_cap(out, &cap, w + 1);
    if (!out) return NULL;
    out[w] = '\0';

    /* 2. ARWE Obfuscator v2: real AST obfuscation via node + javascript-obfuscator (fail-closed) */
    char helper_path[PATH_MAX];
    if (!resolve_ast_helper(helper_path, sizeof(helper_path))) {
        fprintf(stderr,
                "[arwe-obf-v2] ERROR: AST obfuscator helper not found "
                "(set ARWE_OBFUSCATOR_HELPER or ARWE_ROOT). Failing closed.\n");
        free(out);
        return NULL;
    }

    const char *tmpdir = getenv("TMPDIR");
    if (!tmpdir || !tmpdir[0]) tmpdir = "/tmp";

    char in_tmpl[PATH_MAX];
    char out_tmpl[PATH_MAX];
    int n_in = snprintf(in_tmpl, sizeof(in_tmpl), "%s/arwe_obf_in_XXXXXX", tmpdir);
    int n_out = snprintf(out_tmpl, sizeof(out_tmpl), "%s/arwe_obf_out_XXXXXX", tmpdir);
    if (n_in < 0 || (size_t)n_in >= sizeof(in_tmpl) ||
        n_out < 0 || (size_t)n_out >= sizeof(out_tmpl)) {
        fprintf(stderr, "[arwe-obf-v2] ERROR: TMPDIR path too long. Failing closed.\n");
        free(out);
        return NULL;
    }

    char *payload = NULL;
    size_t payload_len = 0;

    int in_fd = mkstemp(in_tmpl);
    int out_fd = (in_fd >= 0) ? mkstemp(out_tmpl) : -1;
    if (in_fd >= 0 && out_fd >= 0) {
        size_t written = 0;
        int write_ok = 1;
        while (written < w) {
            ssize_t nw = write(in_fd, out + written, w - written);
            if (nw < 0) {
                if (errno == EINTR) continue;
                write_ok = 0;
                break;
            }
            written += (size_t)nw;
        }
        close(in_fd);
        close(out_fd);

        if (write_ok) {
            pid_t pid = fork();
            if (pid == 0) {
                char arg_node[] = "node";
                char *argv[] = { arg_node, helper_path, in_tmpl, out_tmpl, NULL };
                execvp("node", argv);
                _exit(127);
            } else if (pid > 0) {
                int wstatus = 0;
                while (waitpid(pid, &wstatus, 0) < 0) {
                    if (errno != EINTR) {
                        wstatus = -1;
                        break;
                    }
                }
                if (wstatus >= 0 && WIFEXITED(wstatus) && WEXITSTATUS(wstatus) == 0) {
                    FILE *rf = fopen(out_tmpl, "rb");
                    if (rf) {
                        if (fseek(rf, 0, SEEK_END) == 0) {
                            long fsz = ftell(rf);
                            if (fsz > 0 && fseek(rf, 0, SEEK_SET) == 0) {
                                char *abuf = (char *)malloc((size_t)fsz + 1);
                                if (abuf && fread(abuf, 1, (size_t)fsz, rf) == (size_t)fsz) {
                                    abuf[fsz] = '\0';
                                    payload = abuf;
                                    payload_len = (size_t)fsz;
                                } else {
                                    free(abuf);
                                }
                            }
                        }
                        fclose(rf);
                    }
                } else {
                    int code = (wstatus >= 0 && WIFEXITED(wstatus)) ? WEXITSTATUS(wstatus) : -1;
                    fprintf(stderr,
                            "[arwe-obf-v2] ERROR: AST obfuscator process failed (exit=%d). "
                            "Failing closed.\n",
                            code);
                }
            }
        }
        unlink(in_tmpl);
        unlink(out_tmpl);
    } else {
        if (in_fd >= 0) { close(in_fd); unlink(in_tmpl); }
        if (out_fd >= 0) { close(out_fd); unlink(out_tmpl); }
    }

    free(out);
    out = NULL;

    /* Fail closed: never return unobfuscated plaintext or dynamic codegen wrappers */
    if (!payload || payload_len == 0) {
        free(payload);
        fprintf(stderr,
                "[arwe-obf-v2] ERROR: AST obfuscation produced no output. Failing closed.\n");
        return NULL;
    }

    /* 3. Assemble final output: ARWE Copyright Header + AST-obfuscated JS */
    size_t final_cap = header_len + payload_len + 2;
    char *final_out = (char *)malloc(final_cap);
    if (!final_out) {
        free(payload);
        return NULL;
    }
    memcpy(final_out, full_header, header_len);
    memcpy(final_out + header_len, payload, payload_len);
    size_t final_w = header_len + payload_len;
    if (final_w == 0 || final_out[final_w - 1] != '\n') {
        final_out[final_w++] = '\n';
    }
    final_out[final_w] = '\0';
    free(payload);

    if (out_len) *out_len = final_w;
    return final_out;
}

/* ------------------------------------------------------------------ */
/* WASM Obfuscator: strip debug sections (Section ID 0)               */
/* ------------------------------------------------------------------ */

static uint32_t read_leb128_u32(const uint8_t *buf, size_t max, size_t *consumed) {
    uint32_t result = 0;
    uint32_t shift = 0;
    size_t i = 0;
    while (i < max && shift < 35) {
        uint8_t b = buf[i++];
        if (shift < 32) {
            result |= (uint32_t)(b & 0x7f) << shift;
        }
        if ((b & 0x80) == 0) break;
        shift += 7;
    }
    *consumed = i;
    return result;
}

static size_t write_leb128_u32(uint8_t *buf, uint32_t value) {
    size_t i = 0;
    do {
        uint8_t b = (uint8_t)(value & 0x7f);
        value >>= 7;
        if (value != 0) b |= 0x80;
        buf[i++] = b;
    } while (value != 0);
    return i;
}

int arwe_obfuscate_wasm(uint8_t *wasm_data, size_t wasm_len, size_t *out_len) {
    if (!wasm_data || wasm_len < 8) return -1;

    /* WASM binary magic "\0asm" + version 1 */
    if (memcmp(wasm_data, "\0asm\1\0\0\0", 8) != 0) return -1;

    uint8_t *temp = (uint8_t *)malloc(wasm_len);
    if (!temp) return -1;

    /* Copy 8-byte WASM header */
    memcpy(temp, wasm_data, 8);
    size_t w = 8;
    size_t r = 8;

    while (r < wasm_len) {
        uint8_t section_id = wasm_data[r++];
        size_t consumed = 0;
        uint32_t section_size = read_leb128_u32(wasm_data + r, wasm_len - r, &consumed);
        r += consumed;

        if (consumed == 0 || (size_t)section_size > wasm_len - r) {
            free(temp);
            return -1;
        }

        /* Check if Section ID is 0 (custom section) */
        if (section_id == 0) {
            /* Custom section payload: name_len (leb128) + name_bytes + payload */
            size_t name_consumed = 0;
            uint32_t name_len = read_leb128_u32(wasm_data + r, section_size, &name_consumed);
            if (name_consumed > 0 && (size_t)name_len <= (size_t)section_size - name_consumed) {
                const uint8_t *name_ptr = wasm_data + r + name_consumed;

                /* Strip debug sections like "name", "producers", "sourceMappingURL", etc. */
                int is_debug = 0;
                if (name_len == 4 && memcmp(name_ptr, "name", 4) == 0) is_debug = 1;
                else if (name_len == 9 && memcmp(name_ptr, "producers", 9) == 0) is_debug = 1;
                else if (name_len >= 6 && memcmp(name_ptr, "source", 6) == 0) is_debug = 1;

                if (is_debug) {
                    /* Skip this section entirely */
                    r += section_size;
                    continue;
                }
            }
        }

        /* Keep section */
        uint8_t leb_buf[8];
        size_t leb_sz = write_leb128_u32(leb_buf, section_size);
        if (w + 1 + leb_sz + section_size > wasm_len) {
            free(temp);
            return -1;
        }
        temp[w++] = section_id;
        memcpy(temp + w, leb_buf, leb_sz);
        w += leb_sz;
        memcpy(temp + w, wasm_data + r, section_size);
        w += section_size;
        r += section_size;
    }

    memcpy(wasm_data, temp, w);
    free(temp);
    if (out_len) *out_len = w;
    return 0;
}
