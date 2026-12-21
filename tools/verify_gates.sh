#!/usr/bin/env bash

# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com>
# Out-of-tree self-verifying gate & must-fail negative control runner for j2s 1.0.0.
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
TMP_DIR="$(mktemp -d /tmp/j2s-gate-XXXXXX)"
trap 'rm -rf "$TMP_DIR"' EXIT

TSAN_WRAP=()
if command -v setarch >/dev/null 2>&1 && setarch "$(uname -m)" -R true >/dev/null 2>&1; then
    TSAN_WRAP=(setarch "$(uname -m)" -R)
fi

echo "[Gate 0] Repository ASCII & hygiene scan..."
python3 - "$ROOT_DIR" << 'PYEOF2'
import os, re, sys

root = sys.argv[1]
bad_patterns = [
    re.compile(r"\b(?:10\.\d{1,3}|192\.168|172\.(?:1[6-9]|2\d|3[01])|100\.(?:6[4-9]|[7-9]\d|1[01]\d|12[0-7]))\.\d{1,3}\.\d{1,3}\b"),
    re.compile("/" + "ssd" + "/"),
    re.compile(r"\b(?:" + "rk" + "-linux|" + "lab" + "-linux|" + "rk" + "-win|" + "lab" + "-win)\b", re.IGNORECASE),
]

checked = 0
for dirpath, dirnames, filenames in os.walk(root):
    dirnames[:] = [
        d for d in dirnames
        if d not in (".git", "build", "__pycache__", "subprojects")
        and not d.startswith("build-")
        and not os.path.isdir(os.path.join(dirpath, d, "meson-private"))
    ]
    for fn in filenames:
        if fn.endswith(".pyc"):
            continue
        p = os.path.join(dirpath, fn)
        rel = os.path.relpath(p, root)
        data = open(p, "rb").read()
        non_ascii = [b for b in data if b > 0x7F]
        if non_ascii:
            print(f"FAIL: non-ASCII byte in {rel}", file=sys.stderr)
            sys.exit(1)
        txt = data.decode("ascii")
        for pat in bad_patterns:
            m = pat.search(txt)
            if m:
                print(f"FAIL: forbidden host/path pattern '{m.group(0)}' in {rel}", file=sys.stderr)
                sys.exit(1)
        if fn.endswith((".c", ".h", ".py", ".sh", ".yml", ".txt", ".md", ".in", ".m4", ".json")) or \
           fn in ("meson.build", "meson_options.txt", "LICENSE"):
            gpl_word = "G" + "PL"
            gpl_full = "General Public " + chr(76) + "icense"
            if gpl_word in txt or gpl_full in txt:
                print(f"FAIL: non-MIT license reference in {rel} (project is MIT-only)", file=sys.stderr)
                sys.exit(1)
            # Domain-neutrality: this is a GENERAL-PURPOSE base package
            dom = re.compile(r"\b(?:cam"+"era|rka"+"iq|mi"+"pi|RK3[0-9]{3}|\bISP\b)\b", re.IGNORECASE)
            m3 = dom.search(txt)
            if m3:
                print(f"FAIL: domain-specific term '{m3.group(0)}' in {rel} (general-purpose package)", file=sys.stderr)
                sys.exit(1)
            spdx_pat = "SPDX-License-" + r"Identifier:\s*([^\r\n*]+)"
            spdx_matches = list(re.finditer(spdx_pat, txt))
            for m2 in spdx_matches:
                if m2.group(1).strip() != "MIT":
                    print(f"FAIL: non-MIT SPDX tag '{m2.group(0)}' in {rel}", file=sys.stderr)
                    sys.exit(1)
            if (fn.endswith((".c", ".h", ".py", ".sh")) or fn in ("meson.build", "meson_options.txt")) and not spdx_matches:
                print(f"FAIL: missing SPDX tag in {rel}", file=sys.stderr)
                sys.exit(1)
        checked += 1
print(f"Gate 0 PASS: {checked} files pure ASCII, hygiene-clean, MIT-only.")
PYEOF2

echo "[Gate 1] Must-Fail negative control 1: -Wextra/-Werror must reject unused var..."
cat << 'EOF' > "$TMP_DIR/neg_warn.c"
int main(void) { int unused_x = 1; return 0; }
EOF
if "${CC:-cc}" -O2 -Wall -Wextra -Werror "$TMP_DIR/neg_warn.c" -o "$TMP_DIR/neg_warn" 2>"$TMP_DIR/neg_warn.err"; then
    echo "FAIL: -Werror negative control unexpectedly succeeded" >&2
    exit 1
fi
grep -q "unused_x" "$TMP_DIR/neg_warn.err"

echo "[Gate 2] Must-Fail negative control 2: ASan must catch heap-buffer-overflow..."
cat << 'EOF' > "$TMP_DIR/neg_asan.c"
#include <stdlib.h>
int main(void) {
    volatile char *p = (volatile char *)malloc(4);
    p[4] = 1;
    free((void *)p);
    return 0;
}
EOF
"${CC:-cc}" -O1 -g -fsanitize=address,undefined "$TMP_DIR/neg_asan.c" -o "$TMP_DIR/neg_asan"
if ASAN_OPTIONS=halt_on_error=1 "$TMP_DIR/neg_asan" >"$TMP_DIR/neg_asan.out" 2>"$TMP_DIR/neg_asan.err"; then
    echo "FAIL: ASan negative control unexpectedly succeeded" >&2
    exit 1
fi
grep -q "AddressSanitizer: heap-buffer-overflow" "$TMP_DIR/neg_asan.err"

echo "[Gate 3] Must-Fail negative control 3: TSan must catch shared int data race..."
cat << 'EOF' > "$TMP_DIR/neg_tsan.c"
#include <pthread.h>
static int shared_counter = 0;
static void *worker(void *arg) {
    (void)arg;
    for (int i = 0; i < 50000; i++) shared_counter++;
    return NULL;
}
int main(void) {
    pthread_t a, b;
    pthread_create(&a, NULL, worker, NULL);
    pthread_create(&b, NULL, worker, NULL);
    pthread_join(a, NULL);
    pthread_join(b, NULL);
    return shared_counter == 0 ? 1 : 0;
}
EOF
"${CC:-cc}" -O1 -g -fsanitize=thread -pthread "$TMP_DIR/neg_tsan.c" -o "$TMP_DIR/neg_tsan"
if TSAN_OPTIONS=halt_on_error=1 ${TSAN_WRAP[@]+"${TSAN_WRAP[@]}"} "$TMP_DIR/neg_tsan" >"$TMP_DIR/neg_tsan.out" 2>"$TMP_DIR/neg_tsan.err"; then
    echo "FAIL: TSan negative control unexpectedly succeeded" >&2
    exit 1
fi
grep -q "ThreadSanitizer: data race" "$TMP_DIR/neg_tsan.err"

echo "[Gate 4] README Quick Start must compile against Meson-built libj2s and run end-to-end..."
python3 - "$ROOT_DIR" "$TMP_DIR" << 'PYEOF4'
import re, subprocess, sys, os

root, tmp = sys.argv[1], sys.argv[2]
readme = open(os.path.join(root, "README.md"), encoding="ascii").read()

blocks = re.findall(r"```c\n(.*?)```", readme, flags=re.S)
hdr = next((b for b in blocks if "typedef struct" in b), None)
app = next((b for b in blocks if "int main" in b), None)
if not hdr or not app:
    print("FAIL: README Quick Start code blocks not found", file=sys.stderr)
    sys.exit(1)

open(os.path.join(tmp, "my_config.h"), "w").write(hdr)
open(os.path.join(tmp, "app.c"), "w").write(app)

# Build standalone library and j2s-parser out-of-tree via Meson
mbuild = os.path.join(tmp, "meson-build")
subprocess.run(
    ["meson", "setup", mbuild, root,
     "-Dtests=disabled", "-Dexamples=disabled", "-Dbench=disabled", "-Dwerror=true"],
    check=True,
)
subprocess.run(["meson", "compile", "-C", mbuild], check=True)

parser = os.path.join(mbuild, "j2s-parser")
libj2s = os.path.join(mbuild, "libj2s.a")
cc = os.environ.get("CC", "cc")

# Generate the schema exactly as the Quick Start documents
strip = os.path.join(tmp, ".stripped.h")
with open(strip, "w") as f:
    subprocess.run(["grep", "-v", r"^[[:space:]]*#[[:space:]]*include[[:space:]]*<",
                    os.path.join(tmp, "my_config.h")], stdout=f, check=True)
out = subprocess.run([cc, "-E", "-C", "-P", strip], capture_output=True, check=True)
open(os.path.join(tmp, ".output.h"), "wb").write(out.stdout)
gen = subprocess.run([parser, os.path.join(tmp, ".output.h")],
                     capture_output=True, check=True).stdout
with open(os.path.join(tmp, "j2s_generated.h"), "wb") as f:
    f.write(b'#include "my_config.h"\n')
    f.write(gen)

inc = ["-I" + os.path.join(root, "include"), "-I" + tmp]
subprocess.run([cc, "-O2", "-Wall", "-Wextra", "-Werror"] + inc +
               [os.path.join(tmp, "app.c"), libj2s, "-pthread",
                "-o", os.path.join(tmp, "app")], check=True)
run = subprocess.run([os.path.join(tmp, "app")], capture_output=True, timeout=30)
if run.returncode != 0:
    print(f"FAIL: Quick Start app exited {run.returncode}: "
          f"{run.stderr.decode('ascii', 'replace')}", file=sys.stderr)
    sys.exit(1)
out_txt = run.stdout.decode("ascii", "replace")
if '"unit-a"' not in out_txt or '"MODE_MANUAL"' not in out_txt:
    print(f"FAIL: Quick Start output missing expected fields:\n{out_txt}", file=sys.stderr)
    sys.exit(1)
print("Gate 4 PASS: README Quick Start compiled against Meson libj2s.a (-Werror) and ran correctly.")
PYEOF4

echo "All Must-Fail negative controls verified (3/3 tripped with exact diagnostics)."
