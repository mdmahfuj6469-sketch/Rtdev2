#!/usr/bin/env bash
# ---------------------------------------------------------------------------
# make_loader.sh - embed nh.ko into the safe self-extracting loader
#
#   ./make_loader.sh [nh.ko] [nh_loader_safe.sh] [module name] [vermagic release]
#
# defaults:
#   nh.ko                -> driver/nh.ko
#   nh_loader_safe.sh    -> ./nh_loader_safe.sh
#   module name          -> 5.10_A12
#   vermagic release     -> 4.14.186-perf-g9be022c0d-dirty
# ---------------------------------------------------------------------------
set -euo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
KO="${1:-$HERE/driver/nh.ko}"
OUT="${2:-$HERE/nh_loader_safe.sh}"
MODNAME="${3:-5.10_A12}"
RELEASE="${4:-4.14.186-perf-g9be022c0d-dirty}"
TPL="$HERE/nh_loader.template.sh"

[ -f "$KO" ] || { echo "[!] module not found: $KO" >&2; exit 1; }
[ -f "$TPL" ] || { echo "[!] template not found: $TPL" >&2; exit 1; }

python3 - "$KO" "$OUT" "$MODNAME" "$RELEASE" "$TPL" <<'PY'
import base64, sys

ko, out, modname, release, tpl = sys.argv[1:6]
data = base64.b64encode(open(ko, 'rb').read()).decode()
lines = '\n'.join(data[i:i+76] for i in range(0, len(data), 76))
text = open(tpl).read()
text = text.replace('@@MODNAME@@', modname)
text = text.replace('@@RELEASE@@', release)
text = text.replace('@@B64@@', lines)
open(out, 'w').write(text)
print(f"[+] wrote {out} ({len(text)} bytes), embedded {ko}")
PY

chmod +x "$OUT"
echo "[+] module: $MODNAME  release: $RELEASE"
