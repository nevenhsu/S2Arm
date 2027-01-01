#!/bin/bash
# nvn_mtl.m 拆檔後的原文讀取與能力雜湊覆蓋範圍
# 门禁覆盖：tools/nvn_src.py tools/caps_policy.py graphics/nvn/gfx/nvn/nvn_mtl.m graphics/gate.sh
H=$(cd "$(dirname "$0")/.." && pwd)
exec "${S2A_PY:-$HOME/.s2arm/venv/bin/python3}" "$H/tests/nvn_src_test.py"
