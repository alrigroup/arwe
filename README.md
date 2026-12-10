<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="https://cdn.alrigroup.com/alrigroup_full-h-white.png">
    <source media="(prefers-color-scheme: light)" srcset="https://cdn.alrigroup.com/alrigroup_full-h-black.png">
    <img alt="ALRI Group" src="https://cdn.alrigroup.com/alrigroup_full-h-white.png" width="120">
  </picture>
</p>

<h1 align="center">ARWE</h1>
<p align="center"><strong>ALRI Web Engine — Container Runtime & WASM Engine</strong></p>
<p align="center">
  <a href="https://github.com/alrigroup/alrios"><img alt="ALRIOS" src="https://img.shields.io/badge/Powered%20by-ALRIOS-blue?style=flat-square" /></a>
  <img alt="Language" src="https://img.shields.io/badge/language-C-00599C?style=flat-square" />
  <img alt="License" src="https://img.shields.io/badge/license-ARGLP-green?style=flat-square" />
</p>

---

> **Company:** ALRI Group | **Division:** ALRI Development | **Team:** Core Infrastructure | **Lead:** @alexsanderalri | **License:** ARGLP

## Overview

**ARWE** (ALRI Web Engine) is a compiler, bundler, and runtime that enables building web applications as native ALRIOS apps. It compiles `.arhtml` templates and JavaScript into optimized, deployable web packages.

### Features

- 🔨 **Compiler** — Compiles `.arhtml` + JS into optimized web bundles
- 📦 **Packager** — Creates `.arapp` packages for deployment via ALRIOS
- 🌐 **Gateway** — Built-in HTTP gateway for serving compiled web apps
- 🚀 **Native HTTP Server** — In-memory static routes with precomputed CRC32/ETag, keep-alive and anti-slowloris timeouts
- 🔌 **Full-Stack API (SPEC-06)** — Declarative routes/middlewares (`arwe_api_get/post/put/delete`) over an authenticated AF_UNIX event loop
- 🧊 **Sealed memfd Handoff** — Packages static routes into an immutable memfd and registers them with ARWS (`IPC_REGISTER_MEMFD`) for zero-copy `sendfile`
- 🔒 **Obfuscator** — Optional code obfuscation for production builds
- 🧩 **Bridge API** — JavaScript bridge (`arwe-engine.js`) for native OS integration
- 📝 **TypeScript Support** — Ships with TypeScript definitions (`arwe.d.ts`)

## Building

```bash
armake build arwe
```

## Creating a Web App using ARWE

```bash
arcreate web myapp
cd myapp
arwe_build build
```

## Part of ALRIOS

ARWE is a core component of the [ALRIOS Operating System](https://github.com/alrigroup/alrios).

---

<p align="center">© 2026 ALRI Group — All rights reserved.</p>

---

## License

This project is licensed under the **ARGLP** (ALRI Group License Permissive) - see the [LICENSE-ARGLP](https://github.com/alrigroup/licenses/blob/main/LICENSE-ARGLP) file for full terms.

*Commercial and enterprise use is permitted. Resale of the software itself is prohibited.*

---

## 🏢 Credits & Governance

- **Engineering & Architecture**: **[ALRI Development](https://alrigroup.com)** *(Software & Systems Division)*
- **Holding & Asset Management**: **[ALRI Group](https://alrigroup.com)** *(Holding Company)*
- **Licensing**: Governed by **ARGLP** owned by ALRI Group.

<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="https://cdn.alrigroup.com/alridev_short-v-white.png">
    <source media="(prefers-color-scheme: light)" srcset="https://cdn.alrigroup.com/alridev_short-v-black.png">
    <img alt="ARD Seal" src="https://cdn.alrigroup.com/alridev_short-v-white.png" width="80">
  </picture><br>
  <sub>© 2026 ALRI Group and its affiliates. Engineered by ALRI Development.</sub>
</p>
