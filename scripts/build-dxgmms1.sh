#!/usr/bin/env bash
set -euo pipefail

root=$(cd "$(dirname "$0")/.." && pwd)
cd "$root"
out=${1:-build/wddm-luceos}
mkdir -p "$out"
obj=$(mktemp "$out/dxgmms1.XXXXXXXX")
trap 'rm -f "$obj" "$obj.unsigned" "$obj.signed"' EXIT

"${CLANG:-clang}" --target=x86_64-pc-windows-msvc -std=c17 -O2 -Wall -Wextra -Werror \
    -ffreestanding -fno-stack-protector -mno-stack-arg-probe -c kernel/nt/wddm/dxgmms1.c -o "$obj"
"${LLD_LINK:-lld-link}" /driver /subsystem:native,6.03 /entry:DriverEntry /nodefaultlib /machine:x64 \
    /base:0x10000 /def:kernel/nt/wddm/dxgmms1.def /noimplib "$obj" "/out:$obj.unsigned"

python3 - "$obj.unsigned" "$obj.signed" <<'PY'
from pathlib import Path
import sys

from tools.drivertest.mksys import sign, test_signer

source, target = map(Path, sys.argv[1:])
signer, root = test_signer()
target.write_bytes(sign(source.read_bytes(), signer, [root], "sha256"))
PY
mv "$obj.signed" "$out/dxgmms1.sys"
