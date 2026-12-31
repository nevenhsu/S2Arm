#!/bin/bash
# 门禁覆盖：graphics/tools/direct/dsh/*.cs graphics/tools/direct/tests/dsh_cmp/* graphics/tools/direct/tests/dshfn.py graphics/tools/direct/tests/t_const_shuffle.py
# 子组洗牌 / 广播的字面量折叠（S2A.Dsh DshCompiler.ConstSubgroupShuffle；经 dsh_cmp --fn const_subgroup_shuffle 调）：18 例改写结果与手写期望逐字相同
#   只要 .NET，任何宿主都跑
set -eu
H=$(cd "$(dirname "$0")/.." && pwd)
PY=${S2A_PY:-$HOME/.s2arm/venv/bin/python3}; [ -x "$PY" ] || PY=python3   # 非 macOS 宿主没有这份 venv：只用标准库，系统 python3 即可
PYTHONDONTWRITEBYTECODE=1 "$PY" "$H/graphics/tools/direct/tests/t_const_shuffle.py"
