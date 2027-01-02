#!/bin/bash
# nvn_mtl.m 拆檔後的原文讀取與能力雜湊覆蓋範圍，以及從原始碼產生的 NVN 覆蓋表有沒有過期
# 门禁覆盖：tools/nvn_src.py tools/caps_policy.py graphics/nvn/gfx/nvn/nvn_mtl.m graphics/gate.sh graphics/nvn/tools/nvn_cover_table.py graphics/nvn/contracts/*.json graphics/nvn/gfx/nvn/names.txt graphics/nvn/gfx/nvn/hle_nvn.c graphics/nvn/gfx/nvn/nvn_obj.h graphics/nvn/gfx/nvn/nvn2_cmd.h graphics/nvn/tools/nvn_func_table.py
H=$(cd "$(dirname "$0")/.." && pwd); PY=${S2A_PY:-$HOME/.s2arm/venv/bin/python3}; bad=0
"$PY" "$H/tests/nvn_src_test.py" || bad=1
# 紅了：看差異合理後 python3 graphics/nvn/tools/nvn_cover_table.py --output graphics/nvn/contracts/nvn-cover-v1.json
"$PY" "$H/graphics/nvn/tools/nvn_cover_table.py" --check "$H/graphics/nvn/contracts/nvn-cover-v1.json" || bad=1
exit $bad
