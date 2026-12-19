#!/usr/bin/env python3
"""
E2E Compliance Verification for ARWE Obfuscator v2 + Privilege-Segmented Code Delivery
(06-privilege-segmented-code-delivery.md Section 5 — PR Killer Gate)
"""
import http.cookiejar
import json
import os
import shutil
import subprocess
import tempfile
import time
import urllib.error
import urllib.request

ARCORE = "/home/alexsanderalri/Documents/ALRIGROUP/OS/ALRIOS_Core/alrios/arcore"
ARWE_DIR = "/home/alexsanderalri/Documents/ALRIGROUP/APPS/arwe"
ARWE_BUILD = f"{ARWE_DIR}/arwe_build"
ARAUTH_BIN = "/home/alexsanderalri/Documents/ALRIGROUP/APPS/arauth/arauth_asan"
ARAPIAUTH_BIN = "/home/alexsanderalri/Documents/ALRIGROUP/APPS/arapiauth/arapiauth_asan"


class NoRedirect(urllib.request.HTTPRedirectHandler):
    def redirect_request(self, req, fp, code, msg, headers, newurl):
        return None


def http_get(url, headers=None, opener=None):
    op = opener or urllib.request.build_opener(NoRedirect())
    req = urllib.request.Request(url, headers=headers or {})
    try:
        with op.open(req, timeout=5) as r:
            return r.status, {k.lower(): v for k, v in r.headers.items()}, r.read().decode(errors="ignore")
    except urllib.error.HTTPError as e:
        return e.code, {k.lower(): v for k, v in e.headers.items()}, e.read().decode(errors="ignore")
    except Exception as e:
        return 0, {}, str(e)


def register_and_login(arauth_url, bff_url, svc_tok, username, email, password, flags):
    cj = http.cookiejar.CookieJar()
    op = urllib.request.build_opener(urllib.request.HTTPCookieProcessor(cj), NoRedirect())
    csrf = json.loads(op.open(f"{bff_url}/arapi/auth/csrf", timeout=5).read())["csrf_token"]
    req = urllib.request.Request(
        f"{bff_url}/arapi/auth/register",
        data=json.dumps({"username": username, "email": email, "password": password, "display_name": username}).encode(),
        headers={"Content-Type": "application/json", "X-CSRF-Token": csrf},
        method="POST",
    )
    uid = json.loads(op.open(req, timeout=5).read())["user_id"]
    for fl in flags:
        fr = urllib.request.Request(
            f"{arauth_url}/api/v1/admin/users/flags",
            data=json.dumps({"user_id": uid, "flag": fl, "action": "add"}).encode(),
            headers={"Content-Type": "application/json", "X-ARAUTH-Service-Token": svc_tok},
            method="POST",
        )
        urllib.request.urlopen(fr, timeout=5).read()
    lr = urllib.request.Request(
        f"{bff_url}/arapi/auth/login",
        data=json.dumps({"username": username, "password": password}).encode(),
        headers={"Content-Type": "application/json", "X-CSRF-Token": csrf},
        method="POST",
    )
    op.open(lr, timeout=5).read()
    return op


def main():
    tmp = tempfile.mkdtemp(prefix="arwe_priv_gate_")
    procs = []
    try:
        data_dir = os.path.join(tmp, "data")
        app_dir = os.path.join(tmp, "app")
        os.makedirs(data_dir)
        os.makedirs(os.path.join(app_dir, "public"))
        os.makedirs(os.path.join(app_dir, "app"))
        os.makedirs(os.path.join(app_dir, "admin"))

        svc_tok = "a" * 48
        tok_file = os.path.join(data_dir, "service-token.key")
        with open(tok_file, "w") as f:
            f.write(svc_tok)
        os.chmod(tok_file, 0o600)

        with open(os.path.join(tmp, "arauth.cfg"), "w") as f:
            f.write(f"""[app]
id=arauth
name=ARWE Gate Test
tenant=default
issuer=http://127.0.0.1:19550

[server]
port=19550
bind=127.0.0.1
http_enabled=yes
http_port=19550
http_bind=127.0.0.1

[storage]
driver=sqlite
data_dir={data_dir}
db_path={data_dir}/arauth.db

[rate_limit]
enabled=no
""")
        with open(os.path.join(tmp, "arapiauth.cfg"), "w") as f:
            f.write(f"""[app]
id=arapiauth
name=ARWE Gate BFF

[server]
port=19650
bind=127.0.0.1
route_prefix=/arapi/auth

[arauth]
host=127.0.0.1
port=19550
ipc_port=19500
service_auth_key_path={tok_file}

[security]
allowed_origins=https://alrigroup.com
cookie_secure=0
trust_proxy_loopback=1
rate_limit_rpm=500
bypass_email_otp_temp=1

[mailer]
mode=dev_null_log
dev_log_path={tmp}/mailer.log
""")

        # 3 privilege-segmented units + forbidden .js.map
        with open(os.path.join(app_dir, "public", "main.arhtml"), "w") as f:
            f.write('<!DOCTYPE html><html><head><title>Public</title></head><body><script src="/main.js"></script></body></html>')
        with open(os.path.join(app_dir, "public", "main.js"), "w") as f:
            f.write('console.log("public-shell-ok");\nif (/^https?:\\/\\//i.test("https://alrigroup.com")) { console.log("regex-ok"); }\n')
        with open(os.path.join(app_dir, "public", "main.js.map"), "w") as f:
            f.write('{"version":3,"sources":["secret.ts"]}')

        with open(os.path.join(app_dir, "app", "main.arhtml"), "w") as f:
            f.write('<!DOCTYPE html><html><head><title>Staff App</title></head><body><script src="/app/main.js"></script></body></html>')
        with open(os.path.join(app_dir, "app", "main.js"), "w") as f:
            f.write('function staffPortal() { const ep = "/arapi/internal/staff_secret"; return ep; }\nwindow.__STAFF_LOADED__ = staffPortal();\n')

        with open(os.path.join(app_dir, "admin", "main.arhtml"), "w") as f:
            f.write('<!DOCTYPE html><html><head><title>Founder Admin</title></head><body><script src="/admin/main.js"></script></body></html>')
        with open(os.path.join(app_dir, "admin", "main.js"), "w") as f:
            f.write('function rootConsole() { const ep = "/arapi/admin/founder_secret"; return ep; }\nwindow.__ADMIN_LOADED__ = rootConsole();\n')

        cfg_path = os.path.join(app_dir, "config.arwe")
        with open(cfg_path, "w") as f:
            f.write(f"""[app]
name=priv-gate-test
port=13029
bind=127.0.0.1
cache_busting=yes
copyright=/* Copyright (c) 2026 ALRIGROUP. */

[auth]
arauth_host=127.0.0.1
arauth_port=19550
token_file={tok_file}
login_url=https://auth.alrigroup.com/login
public_origin=https://gate-test.alrigroup.com

[unit:main]
source=public/
entry=main.arhtml
route=/
compile=main.js
compile.lang=js
obfuscate=yes
auth.tier=0

[unit:app]
source=app/
entry=main.arhtml
route=/app
compile=main.js
compile.lang=js
obfuscate=yes
auth.tier=2
auth.min_asal=1
auth.required_flags=staff,dev,founder

[unit:admin]
source=admin/
entry=main.arhtml
route=/admin
compile=main.js
compile.lang=js
obfuscate=yes
auth.tier=4
auth.min_asal=1
auth.required_flags=founder
""")

        # Build .arweb units using the new arwe_build (AST obfuscator v2)
        subprocess.check_call([ARWE_BUILD, "build", app_dir, "--out", os.path.join(app_dir, "build")])

        # Build a tiny harness binary that calls arwe_app_new -> arwe_config_load -> arwe_mount
        harness_c = os.path.join(tmp, "harness.c")
        harness_bin = os.path.join(tmp, "harness")
        with open(harness_c, "w") as f:
            f.write("""#include "arwe.h"
#include <stdio.h>
int main(int argc, char **argv) {
    if (argc < 2) return 2;
    arwe_app_t *app = arwe_app_new("priv-gate-test");
    if (!app) return 3;
    if (arwe_config_load(app, argv[1]) != 0) { fprintf(stderr, "%s\\n", arwe_config_last_error(app)); return 4; }
    return arwe_mount(app);
}
""")
        subprocess.check_call([
            "gcc", "-std=c11", "-O2", "-D_GNU_SOURCE", "-D_POSIX_C_SOURCE=200809L",
            f"-I{ARWE_DIR}", f"-I{ARWE_DIR}/include", f"-I{ARWE_DIR}/core", f"-I{ARCORE}/include",
            "-o", harness_bin, harness_c,
            f"{ARWE_DIR}/core/arwe_core.c", f"{ARWE_DIR}/core/arwe_server.c",
            f"{ARWE_DIR}/core/arwe_http.c", f"{ARWE_DIR}/core/arwe_gateway.c",
            f"{ARWE_DIR}/core/arwe_builder.c", f"{ARWE_DIR}/core/arwe_obfuscator.c",
            f"{ARWE_DIR}/core/arwe_pack.c", f"{ARWE_DIR}/core/arwe_config.c",
            f"{ARWE_DIR}/core/arwe_api.c",
            f"-L{ARCORE}/lib", "-larkernel", "-larhal", "-larlog", "-lssl", "-lcrypto",
        ])

        # Launch arauth, arapiauth, and ARWE harness
        procs.append(subprocess.Popen([ARAUTH_BIN], cwd=tmp, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL))
        # Read actual service token after arauth starts (arauth may generate one if absent, or read existing)
        for _ in range(30):
            st, _, _ = http_get("http://127.0.0.1:19550/health")
            if st == 200:
                break
            time.sleep(0.2)
        if os.path.exists(tok_file):
            svc_tok = open(tok_file).read().strip()
        procs.append(subprocess.Popen([ARAPIAUTH_BIN], cwd=tmp, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL))
        procs.append(subprocess.Popen([harness_bin, cfg_path], cwd=app_dir, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL))

        for _ in range(40):
            st1, _, _ = http_get("http://127.0.0.1:19650/arapi/auth/health")
            st2, _, _ = http_get("http://127.0.0.1:13029/")
            if st1 == 200 and st2 == 200:
                break
            time.sleep(0.25)

        reg_op = register_and_login("http://127.0.0.1:19550", "http://127.0.0.1:19650", svc_tok,
                                    "regular_t", "reg@alrigroup.com", "W3@jX6!mZ8$cG5t", [])
        staff_op = register_and_login("http://127.0.0.1:19550", "http://127.0.0.1:19650", svc_tok,
                                      "staff_t", "staff@alrigroup.com", "K9#vM2!pQ7$xL4z", ["staff"])
        founder_op = register_and_login("http://127.0.0.1:19550", "http://127.0.0.1:19650", svc_tok,
                                        "founder_t", "founder@alrigroup.com", "X9#pQ2!vL7$mR4w", ["founder"])

        passed = 0
        failed = 0

        def check(name, ok, detail=""):
            nonlocal passed, failed
            if ok:
                passed += 1
                print(f"[PASS] {name}" + (f" :: {detail}" if detail else ""))
            else:
                failed += 1
                print(f"[FAIL] {name}" + (f" :: {detail}" if detail else ""))

        # 1. Anonymous probes
        st, hdrs, body = http_get("http://127.0.0.1:13029/app", {"Accept": "text/html"})
        check("Anon HTML /app -> 302 to login", st == 302 and "auth.alrigroup.com/login?continue=" in hdrs.get("location", ""), f"status={st} loc={hdrs.get('location')}")

        st, hdrs, body = http_get("http://127.0.0.1:13029/app/main.js")
        check("Anon JS /app/main.js -> 401 (0 bytes of app)", st == 401 and "staff_secret" not in body and len(body) < 64, f"status={st} body={body}")

        st, hdrs, body = http_get("http://127.0.0.1:13029/admin/main.js")
        check("Anon JS /admin/main.js -> 401 (0 bytes of admin)", st == 401 and "founder_secret" not in body and len(body) < 64, f"status={st} body={body}")

        # 2. Lower-privilege probes
        st, hdrs, body = http_get("http://127.0.0.1:13029/app/main.js", opener=reg_op)
        check("regular_user /app/main.js -> 403 generic (no role names)", st == 403 and "staff" not in body.lower() and "founder" not in body.lower(), f"status={st} body={body}")

        st, hdrs, body = http_get("http://127.0.0.1:13029/app/main.js", opener=staff_op)
        check("staff_user /app/main.js -> 200 private, no-store + Vary: Cookie",
              st == 200 and "private, no-store" in hdrs.get("cache-control", "") and "Cookie" in hdrs.get("vary", ""),
              f"status={st} cc={hdrs.get('cache-control')} vary={hdrs.get('vary')}")

        check("staff_user /app/main.js AST obfuscated (zero plaintext secret, zero eval)",
              "staff_secret" not in body and "eval(" not in body and "new Function(" not in body,
              f"len={len(body)}")

        st, hdrs, body = http_get("http://127.0.0.1:13029/admin/main.js", opener=staff_op)
        check("staff_user /admin/main.js -> 403 generic (0 bytes of admin)", st == 403 and "founder" not in body.lower(), f"status={st} body={body}")

        st, hdrs, body = http_get("http://127.0.0.1:13029/admin/main.js", opener=founder_op)
        check("founder_user /admin/main.js -> 200 private, no-store + AST obfuscated",
              st == 200 and "private, no-store" in hdrs.get("cache-control", "") and "founder_secret" not in body and "eval(" not in body,
              f"status={st} len={len(body)}")

        # 3. Public Tier 0 bundle inspection
        st, hdrs, body = http_get("http://127.0.0.1:13029/main.js")
        check("Public /main.js -> 200, zero Tier 2/4 leaks, zero eval",
              st == 200 and "staff_secret" not in body and "founder_secret" not in body and "eval(" not in body and "new Function(" not in body,
              f"status={st} len={len(body)}")

        # 4. Zero .map files
        st, _, _ = http_get("http://127.0.0.1:13029/main.js.map")
        check("Source map /main.js.map -> 404 (not packed)", st == 404, f"status={st}")

        print(f"\n=== PR KILLER GATE SUMMARY: {passed} PASS / {failed} FAIL ===")
        if failed > 0:
            raise SystemExit(1)
    finally:
        for p in procs:
            try:
                p.terminate()
                p.wait(timeout=3)
            except Exception:
                p.kill()
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    main()
