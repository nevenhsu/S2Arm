#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# 门禁覆盖：runtime/src/* runtime/include/* platform/* graphics/nvn/* graphics/track/* graphics/metal/* graphics/loop/* ios/* macos/* shell/* tools/apple_only.py tests/apple_only_test.py
# 共用原始碼只留蘋果平台（docs/apple-architecture.md）：bash tests/apple_only_test.sh，約 5 秒，任何機器都能跑
set -eu; cd "$(dirname "$0")/.."
python3 tests/apple_only_test.py
