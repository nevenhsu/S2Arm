#!/bin/bash
# 门禁覆盖：graphics/tools/direct/dsh/*.cs graphics/tools/direct/tests/dsh_cmp/* graphics/tools/direct/tests/dshfn.py graphics/tools/direct/tests/t_shared_store.py
# Byte and half-word stores into shared memory as one Metal store (S2A.Dsh DshCompiler.SharedByteStores), 7 hand-written cases
#   只要 .NET，任何宿主都跑
set -eu
H=$(cd "$(dirname "$0")/.." && pwd)
PY=${S2A_PY:-$HOME/.s2arm/venv/bin/python3}; [ -x "$PY" ] || PY=python3   # 非 macOS 宿主没有这份 venv：只用标准库，系统 python3 即可
PYTHONDONTWRITEBYTECODE=1 "$PY" "$H/graphics/tools/direct/tests/t_shared_store.py"
