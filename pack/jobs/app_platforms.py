#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
"""這份 S2Arm 帶哪些平台的核心：ios（iPhone / iPad，同一個包）、tvos（Apple TV）、mac。

打包時用 build_app.py --platforms 或 S2A_APP_PLATFORMS 選，缺省全帶。選擇寫進 engine.json 的 platforms：
作業層（main.py）據此擋下沒帶的平台，build_app.py 再抄進 Info.plist 的 S2APlatforms 給介面讀（ExportPlatform.included）。
engine.json 沒有這個欄位（源碼樹、舊版、Windows / Linux 安裝包）= 全帶。

  python3 pack/jobs/app_platforms.py shells <engine.json>    這份 App 該有的預編殼目錄名，一行一個（sign_release.sh 用）
"""
import json
from pathlib import Path
import sys

ALL = ("ios", "tvos", "mac")
ENV = "S2A_APP_PLATFORMS"


def parse(text):
    """「mac」「ios,tvos」「all」→ 按 ALL 順序的 tuple；空字串 = 全帶，認不得的名字報 ValueError（不默默略過，免得少帶了才發現）"""
    names = [n.strip().lower() for n in (text or "").split(",") if n.strip()]
    if not names or names == ["all"]:
        return ALL
    unknown = [n for n in names if n not in ALL]
    if unknown:
        raise ValueError(f"不認得的平台：{'、'.join(unknown)}（可用：{','.join(ALL)}，或 all）")   # 非玩家句
    return tuple(p for p in ALL if p in names)


def of_engine(manifest):
    """engine.json 的內容 → 帶了哪些平台"""
    return parse(",".join(manifest.get("platforms") or ()))


def has_devices(platforms):
    """要不要帶往裝置上裝的東西（簽名、傳輸工具、iOS 靜態庫）"""
    return "ios" in platforms or "tvos" in platforms


def shells(platforms):
    """要帶的預編殼 {平台: Resources 下的目錄名}。Apple TV 包從 iPhone 包派生（tvos.derive），所以只選 tvos 也要 iOS 殼"""
    out = {}
    if has_devices(platforms):
        out["ios"] = "Shell"
    if "tvos" in platforms:
        out["tvos"] = "Shell-tvOS"
    return out


def wanted(request):
    """這個作業要出哪個平台的包；不出包的作業 → None（已出好的包照樣能啟動、管理）"""
    if request.get("operation") == "build":
        return "mac"
    if request.get("operation") == "ipa":
        return "tvos" if request.get("platform") == "tvos" else "ios"
    return None


def missing(request, manifest):
    """作業要的平台這份 App 沒帶 → 平台名，否則 None"""
    want = wanted(request)
    return want if want and want not in of_engine(manifest) else None


if __name__ == "__main__":
    if len(sys.argv) != 3 or sys.argv[1] != "shells":
        raise SystemExit(__doc__)
    for name in shells(of_engine(json.loads(Path(sys.argv[2]).read_text(encoding="utf-8")))).values():
        print(name)
