#!/bin/bash
# 移植開關只從登記表讀、A/B 判法、變數不唯一時拒判：合成局目錄單測
# 门禁覆盖：tools/port_ab.py tools/ab_fixed_perf.py runtime/include/s2a_port_sw.h
H=$(cd "$(dirname "$0")/.." && pwd)
exec "${S2A_PY:-$HOME/.s2arm/venv/bin/python3}" "$H/tests/port_ab_test.py"
