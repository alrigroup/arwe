# ARWE — Technical Reference Manual

*ALRI Web Engine — Zero-Disk Container Runtime & WASM Engine*

*Version: 0.2.3 | Engineered by ALRI Development | Governed by ALRI GROUP © 2026 | License: ARGLP*

---

## Table of Contents

- [1. Overview & Architectural Philosophy](#1-overview--architectural-philosophy)
- [2. Architecture & Compilation Pipeline](#2-architecture--compilation-pipeline)
- [3. The .arweb Binary Container Format](#3-the-arweb-binary-container-format)
- [4. Configuration Reference (config.arwe)](#4-configuration-reference-configarwe)
- [5. Module Reference](#5-module-reference)
  - [5.1 Core Application (arwe_core)](#51-core-application-arwe_core)
  - [5.2 Builder Engine (arwe_builder)](#52-builder-engine-arwe_builder)
  - [5.3 Container Packer & CRC32 (arwe_pack)](#53-container-packer--crc32-arwe_pack)
  - [5.4 Base64 VM Obfuscator (arwe_obfuscator)](#54-base64-vm-obfuscator-arwe_obfuscator)
  - [5.5 Embedded HTTP Server (arwe_server & arwe_http)](#55-embedded-http-server-arwe_server--arwe_http)
  - [5.6 Gateway Auto-Registration (arwe_gateway)](#56-gateway-auto-registration-arwe_gateway)
  - [5.7 Declarative Config Parser (arwe_config)](#57-declarative-config-parser-arwe_config)
  - [5.8 Full-Stack API Server & memfd Handoff (arwe_api)](#58-full-stack-api-server--memfd-handoff-arwe_api)
- [6. WebAssembly (WASM) Integration](#6-webassembly-wasm-integration)
- [7. Obfuscation & Intellectual Property Protection](#7-obfuscation--intellectual-property-protection)
- [8. CLI Reference (arwe_build)](#8-cli-reference-arwe_build)
- [9. Build & Packaging](#9-build--packaging)

---

## 1. Overview & Architectural Philosophy

**ARWE (ALRI Web Engine)** is the proprietary web application packaging and execution framework for the ALRIOS platform. It eliminates traditional web server bottlenecks (runtime file lookups, dynamic bundling, unencrypted client assets) by compiling web interfaces and WASM logic into sealed, tamper-proof, in-memory binary containers (`.arweb`).

### Core Value Propositions

1. **Zero Runtime Disk Lookups**: Web applications are bundled into linear binary containers mounted directly into RAM. All HTTP requests are served from memory pointers without `open()`, `read()`, or `stat()` system call overhead.
2. **Deterministic Data Integrity**: Every section inside an `.arweb` container is individually checked against a hardware CRC32 checksum before mounting.
3. **Intellectual Property Shield**: Native self-executing Base64 VM obfuscation wraps frontend logic and injects sovereign ALRI Group copyright assertions.
4. **WASM Micro-Engines**: Linear memory execution of C, C++, and Rust algorithms alongside JavaScript.
5. **Autonomic Mesh Discovery**: When booted, ARWE services dynamically announce and register their virtual hosts and routing tables with the ARWS reverse proxy gateway via port 9500.

---

## 2. Architecture & Compilation Pipeline

```
 ┌─────────────────────────────────────────────────────────────────────────────┐
 │                         ARWE Two-Phase Lifecycle                            │
 │                                                                             │
 │  PHASE 1: BUILD & PACK (Compile Time)                                       │
 │  Source Assets (web/main.arhtml, main.js, main.css, calc.c)                 │
 │       │                                                                     │
 │       ▼                                                                     │
 │  arwe_builder (Compiles WASM, bundles JS/CSS, applies Base64 VM)            │
 │       │                                                                     │
 │       ▼                                                                     │
 │  arwe_pack (Builds .arweb binary, adds ALRIGROUP@ARWEB magic + CRC32)       │
 │       │                                                                     │
 │       ▼                                                                     │
 │  Output: build/<unit_name>.arweb                                            │
 │                                                                             │
 │ ─────────────────────────────────────────────────────────────────────────── │
 │                                                                             │
 │  PHASE 2: MOUNT & SERVE (Runtime)                                           │
 │  arwe_mount (Loads .arweb into linear RAM, zero-copy section indexing)      │
 │       │                                                                     │
 │       ├─────────────────────────────────┐                                   │
 │       ▼                                 ▼                                   │
 │  arwe_gateway                   arwe_server                                 │
 │  (Registers route on            (HTTP Event Loop on port 3055)              │
 │   ARWS gateway:9500)                    │                                   │
 │                                         ▼                                   │
 │                               Zero-Disk Memory Serve                        │
 └─────────────────────────────────────────────────────────────────────────────┘
```

---

## 3. The .arweb Binary Container Format

### Binary Memory Layout

```
┌──────────────────────────────────────────────────────────┐
│ Magic: "ALRIGROUP@ARWEB\0" (16 Bytes)                    │
├──────────────────────────────────────────────────────────┤
│ Version: uint32 (1) | Section Count: uint32              │
├──────────────────────────────────────────────────────────┤
│ Section Table (48 Bytes per Section):                    │
│   - Name (32 Bytes NULL-terminated)                      │
│   - Offset from start of data (uint32)                   │
│   - Size in bytes (uint32)                               │
│   - Section CRC32 Checksum (uint32)                      │
│   - Reserved (4 Bytes padding)                           │
├──────────────────────────────────────────────────────────┤
│ Data Payloads (Continuous Memory Buffer):                │
│   [Section 0: main.arhtml] (Raw Entrypoint HTML)         │
│   [Section 1: main.js]     (Obfuscated Base64 VM JS)     │
│   [Section 2: main.css]    (Compiled Minified Styles)    │
│   [Section 3: calc.wasm]   (WASM Linear Memory Engine)   │
└──────────────────────────────────────────────────────────┘
```

### Constraints & Constants

```c
#define ARWE_ARWEB_MAGIC         "ALRIGROUP@ARWEB"
#define ARWE_ARWEB_VERSION       1
#define ARWE_ARWEB_MAX_SECTIONS  64
#define ARWE_ARWEB_NAME_MAX      31
#define ARWE_PACK_MAX_PAYLOAD    (256 * 1024 * 1024) /* 256 MiB ceiling */
```

---

## 4. Configuration Reference (config.arwe)

The declarative configuration file governing packaging, routing, and compilation.

### Sample Configuration

```ini
[app]
name=my-app
port=3055
bind=127.0.0.1
copyright=Copyright (c) 2026 ALRI GROUP. All rights reserved.

[arws]
gateway=127.0.0.1:9500
route.host=myapp.localhost
route.path=/*
route.mode=production

[unit:main]
source=web/
entry=main.arhtml
compile=main.js
compile.lang=js
obfuscate=yes
copyright=Proprietary Frontend Core - Unauthorized copying prohibited.

[unit:calc]
source=units/c
compile=calc.wasm
compile.lang=c
obfuscate=no
```

### Options Specification

| Section | Key | Type | Description |
|---|---|---|---|
| `[app]` | `name` | string | Application identifier |
| `[app]` | `port` | int | Internal runtime TCP listen port |
| `[app]` | `bind` | string | Interface bind IP (typically `127.0.0.1`) |
| `[app]` | `copyright` | string | Global legal disclaimer injected into all outputs |
| `[arws]` | `gateway` | host:port | ARWS master gateway IPC control address |
| `[arws]` | `route.host` | string | Virtual host domain for reverse proxy matching |
| `[arws]` | `route.path` | string | Path pattern for reverse proxy (`/*`) |
| `[arws]` | `route.mode` | string | Operational target (`production`, `test`) |
| `[unit:<name>]` | `source` | path | Relative path to source asset directory |
| `[unit:<name>]` | `entry` | string | Primary entrypoint file (must be `main.arhtml`) |
| `[unit:<name>]` | `compile` | string | Target artifact name (`main.js`, `calc.wasm`) |
| `[unit:<name>]` | `compile.lang` | string | Compilation toolchain: `js`, `c`, `cpp`, `rust` |
| `[unit:<name>]` | `obfuscate` | bool | `yes` enables self-executing Base64 VM wrapper |
| `[unit:<name>]` | `copyright` | string | Unit-specific proprietary copyright header |

---

## 5. Module Reference

### 5.1 Core Application (arwe_core)

**Files**: `include/arwe.h`, `core/arwe_core.c`

**Purpose**: App context manager. Allocates and frees `arwe_app_t`, coordinates configuration parsing, builder invocation, and server mounting.

#### Key Functions

| Signature | Description |
|---|---|
| `arwe_app_t* arwe_app_new(const char *name)` | Allocate and initialize an ARWE application state |
| `void arwe_app_free(arwe_app_t *app)` | Clean up all unit memory, parsed configs, and buffers |
| `int arwe_mount(arwe_app_t *app)` | Build, pack, load `.arweb` into RAM, announce routes, and serve |

---

### 5.2 Builder Engine (arwe_builder)

**Files**: `core/arwe_builder.h`, `core/arwe_builder.c`

**Purpose**: Executes Phase 1 compilation across declared units:
1. Validates entrypoint naming rules (enforces `main.arhtml`, `main.js`, `main.css`).
2. Invokes language compilers (e.g., `emcc` or `clang` for WASM micro-units).
3. Invokes `arwe_obfuscator` for JavaScript when `obfuscate=yes`.
4. Injects ALRI Group and developer copyright headers.
5. Invokes `arwe_pack` to generate `.arweb` output files.

---

### 5.3 Container Packer & CRC32 (arwe_pack)

**Files**: `core/arwe_pack.h`, `core/arwe_pack.c`

**Purpose**: Low-level binary serialization and zero-copy indexing of `.arweb` files.

#### Structs

```c
typedef struct {
    char name[ARWE_ARWEB_NAME_MAX + 1];
    const void *data;
    uint32_t size;
} arwe_pack_section_t;
```

#### Functions

| Signature | Description |
|---|---|
| `int arwe_pack_build(const arwe_pack_section_t *sections, int count, uint8_t *out, size_t out_cap, size_t *out_len)` | Serializes sections, computes CRC32, writes container header |
| `int arwe_pack_validate(const uint8_t *data, size_t len)` | Verifies magic, section offsets, and re-computes CRC32 checksums |
| `int arwe_pack_index(const uint8_t *data, size_t len, arwe_pack_section_t *views, int views_cap)` | Returns zero-copy slice pointers directly into loaded memory buffer |
| `uint32_t arwe_crc32(const void *data, size_t len)` | High-speed CRC32 implementation |

---

### 5.4 Base64 VM Obfuscator (arwe_obfuscator)

**Files**: `core/arwe_obfuscator.h`, `core/arwe_obfuscator.c`

**Purpose**: Protects intellectual property by transforming source JavaScript into self-executing Base64 bytecode wrappers:

```javascript
/* (c) 2026 ALRI GROUP. Proprietary Core. */
(function(){
    var _0x=['VGhpcyBpcyBjb25maWRlbnRpYWw...'];
    var _d=atob(_0x[0]);
    new Function(_d)();
})();
```

---

### 5.5 Embedded HTTP Server (arwe_server & arwe_http)

**Files**: `core/arwe_server.h`, `core/arwe_server.c`, `core/arwe_http.c`

**Purpose**: Micro-server serving `.arweb` sections from linear memory pointers. Emits optimized headers:
- `Content-Type`: Automatically derived from section name
- `Content-Security-Policy`: Default strict sandbox
- `Cache-Control`: In-memory immutable asset caching

---

### 5.6 Gateway Auto-Registration (arwe_gateway)

**Files**: `core/arwe_gateway.h`, `core/arwe_gateway.c`

**Purpose**: On boot, opens a non-blocking TCP socket to ARWS port 9500, sending an `IPC_REGISTER` message:

```
IPC_REGISTER <app_name> /* GET <route.host> production proxy=http://127.0.0.1:<port>
```

Ensures zero-touch configuration: booting an ARWE app immediately makes it live across the global reverse proxy.

---

### 5.7 Declarative Config Parser (arwe_config)

**Files**: `core/arwe_config.h`, `core/arwe_config.c`

**Purpose**: Robust INI/ARWE dialect parser enforcing strict buffer safety limits (`ARWE_CFG_MAX_FILE = 64KB`, `ARWE_CFG_MAX_KEYS = 256`).

---

### 5.8 Full-Stack API Server & memfd Handoff (arwe_api)

**Files**: `core/arwe_api.h`, `core/arwe_api.c`, `core/arwe_server.c`

**Purpose**: SPEC-06 public SDK for declarative routes and middlewares, an authenticated AF_UNIX event loop (`ArPoll`), and the sealed-memfd handoff used by ARWS for zero-copy static serving.

#### SDK

```c
arwe_api_options_t opts = {
    .struct_version = ARWE_SERVER_API_ABI_VERSION,
    .struct_size = sizeof(opts),
    .biz_workers = 4,
    .max_body_bytes = ARWE_API_MAX_BODY_DEFAULT,
    .header_timeout_ms = 5000,
    .unix_sock_path = "/run/alrios/arws/myapp.sock", /* NULL = default */
};
arwe_api_configure(app, &opts);
arwe_api_use(app, "/api", middleware, NULL);
arwe_api_get(app, "/api/users/:id", handler, NULL);
```

- `arwe_api_start(app)` runs the AF_UNIX event loop (blocking); `arwe_api_stop(app)` stops it.
- Peer identity is verified with `SO_PEERCRED` + ACL (`ar_ipc_unix_accept_authenticated`); the default socket lives under `/run/alrios/arws/<sanitized-app>.sock`.
- Request bodies are capped by `max_body_bytes` (default 1 MiB); CRLF injection is rejected in headers.
- The server never falls back to an SPA for unknown paths: missing routes return 404.

#### memfd handoff (`arwe_server_register_memfd`)

Static routes are concatenated into one buffer and sealed with `ar_memfd_create_sealed()` (`AR_MEMFD_SEAL_ALL_IMMUTABLE`). An `ar_ipc_memfd_manifest_t` describes every slice (`route_path`, `content_type`, `offset`, `size`, `crc32`, `cache_policy`). The manifest + live fd are sent to ARWS over the authenticated control socket (`IPC_REGISTER_MEMFD`); ARWS verifies the seal and installs one route per method (`GET`, `HEAD`). The memfd is reference-counted (`ArwsMemfdRef`) and closed only when the last route/dispatch reference is released.

Cache policies: `AR_MEMFD_CACHE_NO_STORE`, `AR_MEMFD_CACHE_NO_CACHE` (precomputed ETag + 304), `AR_MEMFD_CACHE_IMMUTABLE` (`public, max-age=31536000, immutable`).

---

## 6. WebAssembly (WASM) Integration

ARWE applications can embed WASM micro-engines directly into the container section table. The included runtime bridge `runtime/arwe-engine.js` exposes two-way communication:

```javascript
// arwe-engine.js client usage
const bridge = await ARWE.loadModule('calc.wasm');
const result = bridge.instance.exports.compute(100000);
```

Supported languages for WASM units:
- **C** (compiled via `emcc` / `clang --target=wasm32`)
- **C++**
- **Rust** (`wasm-pack` / `cargo build --target wasm32-unknown-unknown`)
- **Go** (`GOOS=js GOARCH=wasm`)

---

## 7. Obfuscation & Intellectual Property Protection

When `obfuscate=yes` is set on a unit:
1. The builder reads the compiled JavaScript output.
2. The code is compressed and encoded into Base64 blocks.
3. A polyfill-safe self-invoking loader is wrapped around the payload.
4. Mandatory legal assertions from ALRI Group and the application author are prepended as immutable file comments.

---

## 8. CLI Reference (arwe_build)

```bash
# Build .arweb containers from config.arwe in current directory
arwe_build build

# Build to explicit output directory
arwe_build build -o /tmp/output/

# Mount and start serving immediately
arwe_build mount

# Inspect sections and CRC32 of an existing .arweb file
arwe_build info build/main.arweb

# Validate binary container integrity
arwe_build verify build/main.arweb
```

---

## 9. Build & Packaging

### Compilation

```bash
gcc -O2 \
  -I. -Iinclude -Icore \
  -I../../ALRIOS/arkernel/include \
  -I../../ALRIOS/arkernel/os/include \
  -o $STAGING/arwe_build \
  tools/arwe_build.c core/arwe_core.c core/arwe_server.c \
  core/arwe_http.c core/arwe_gateway.c core/arwe_builder.c \
  core/arwe_obfuscator.c core/arwe_pack.c core/arwe_config.c \
  -L$ARCORE/lib -larkernel -lssl -lcrypto
```

### .arapp Manifest (`arwe.arappmake`)

```json
{
  "name": "arwe",
  "version": "0.2.3",
  "runtime": "native",
  "entry": "arwe_build",
  "files": ["arwe_build", "arwe.h"],
  "description": "Runtime Nativo Web e Servidor de Containers .arweb",
  "commands": ["status", "routes", "ping"]
}
```

---

*Document generated from source code analysis of ARWE v0.2.3.*
*Engineered by ALRI Development. Governed by ALRI GROUP © 2026 — All rights reserved.*
*License: ARGLP (ALRI GROUP LICENSE PERMISSIVE — Version 2)*
