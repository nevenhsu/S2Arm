#!/usr/bin/env python3
# 门禁输入：launchers/macos/frontend/Sources/NX2Apple/ launchers/macos/adapter/Sources/S2ArmAppleAdapter/
#   （12-10：扫描范围进键——只认覆盖文件时，被扫的文件改了键不变，列车拿旧红退回）
"""顶栏「故障报修」与报错页指引（11-13）：Mac 顶栏一个全局按钮，报错页统一一句指引。只读源码与共享规格，标准库。
期望（按需求手写）：
  ① 共享规格 launcher.items 有 report.button / report.hint，zh-Hans / en 都有；指引里用 {button} 引用按钮名（两份不会写岔）。
     不写位置（11-14 体验梳理：Windows 出包 / 失败 / 手机更新页没有顶栏，「右上角」指向不存在的按钮；这些页面就地有同名按钮）
  ② 指引文字只在一处生成：只有一个函数读 report.hint（BackendText.reportHint），别处不手抄、不直接读
  ③ 凡有「故障报修」按钮（原叫「上传给开发者」）的报错页（CopyReportButton(model:…) 调用）同一文件里挂了指引，且个数不少于按钮
  ④ 顶栏：topActions 的最后一个按钮，是标识 top.report、文字取 report.button 的那个"""
import json
from pathlib import Path
import re
import unittest

ROOT = Path(__file__).resolve().parents[1]
MAC = ROOT / "launchers/macos/frontend/Sources/NX2Apple"
MAC_ADAPTER = ROOT / "launchers/macos/adapter/Sources/S2ArmAppleAdapter"


def read(p): return p.read_text(encoding="utf-8")


class ReportButton(unittest.TestCase):
    def test_spec_keys(self):   # ①
        items = {i["id"]: i for i in json.loads(read(ROOT / "launchers/shared/experience.v1.json"))["launcher"]["items"]}
        for k in ("report.button", "report.hint"):
            self.assertIn(k, items)
            self.assertTrue(items[k]["zh-Hans"].strip() and items[k]["en"].strip(), k)
        self.assertIn("{button}", items["report.hint"]["zh-Hans"]); self.assertIn("{button}", items["report.hint"]["en"])
        self.assertNotIn("右上角", items["report.hint"]["zh-Hans"]); self.assertNotIn("top right", items["report.hint"]["en"])
        self.assertEqual(items["diag.upload.button"]["zh-Hans"], items["report.button"]["zh-Hans"])   # 页内按钮与顶栏按钮同名，指引说的就是眼前那个

    def test_hint_generated_in_one_place(self):   # ②
        files = list(MAC.rglob("*.swift")) + list(MAC_ADAPTER.rglob("*.swift"))
        readers = sorted(str(p.relative_to(ROOT)) for p in files if re.search(r'(launcherText|Get|T|txt|t)\("report\.hint"', read(p)))
        self.assertEqual(readers, ["launchers/macos/adapter/Sources/S2ArmAppleAdapter/BackendText.swift"])

    def test_every_upload_page_has_hint(self):   # ③
        checked = 0
        for p in MAC.rglob("*.swift"):
            s = read(p); n = len(re.findall(r"CopyReportButton\(model:", s))
            if n: checked += 1; self.assertGreaterEqual(len(re.findall(r"\bReportHint\(\)|\.(?:help|launcherTooltip)\(loc\.reportHint\)", s)), n, p.name)   # 底栏只放得下按钮时，指引在悬停提示里
        self.assertGreaterEqual(checked, 5)   # Mac 5 个文件有上传按钮（射程：少于这个数说明匹配失效）

    def test_top_bar_last_button(self):   # ④
        mac = read(MAC / "LauncherView.swift")
        top = mac[mac.index("private var topActions"):]; top = top[:top.index(".fixedSize()")]
        last = top[top.rindex("Button {"):]
        self.assertIn('accessibilityIdentifier("top.report")', last); self.assertIn('"report.button"', last)

    def test_settings_does_not_duplicate_the_global_report_entry(self):
        settings = read(MAC / "EnvironmentView.swift")
        self.assertFalse("CopyReportButton(" in settings, "设置页应复用顶栏报修入口")
        self.assertFalse("ReportHint()" in settings, "设置页不应重复显示报修说明")


if __name__ == "__main__":
    unittest.main()
