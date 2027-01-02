# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
"""诊断包里每台手机上 S2Arm App 的版本（library.phone_apps；12-05 D-TK48：推完游戏黑屏，包里看不出手机 App 是哪一版，定不了因）。期望按构造手写：
按设备记录列、只给序号不给设备键 / 手机名，带 appVersion / 壳号 / 包名 / 外部 App 包名与版本 / 装机时刻 / 机型种类，旧记录没有的项不编"""
import sys
import types
import unittest
from pathlib import Path
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import library  # noqa: E402


class PhoneApps(unittest.TestCase):
    RECS = [("UDID-AAAA", dict(shellId="S1", bundleId="io.s2arm.games.team1", appVersion="0.7.1",
                                signed=dict(at=1796481920.5, device="张三的 iPhone", deviceKind="iPhone"))),
            ("UDID-BBBB", dict(shellId="S0", bundleId="io.s2arm.games.team1")),   # 旧记录：没有 appVersion、没有签名信息
            ("UDID-CCCC", dict(externalBundleId="io.s2arm.games.x.ALT", externalAppVersion="0.6.13")),
            ("UDID-DDDD", "坏记录")]

    def test_ios_records_without_identifiers(self):
        with patch.object(library.layout, "devices", return_value=self.RECS):
            got = library.phone_apps(types.SimpleNamespace())
        self.assertEqual(got["ios"], [
            dict(index=1, appVersion="0.7.1", shellId="S1", bundleId="io.s2arm.games.team1", installedAt=1796481920, kind="iPhone"),
            dict(index=2, shellId="S0", bundleId="io.s2arm.games.team1"),
            dict(index=3, externalBundleId="io.s2arm.games.x.ALT", externalAppVersion="0.6.13")])
        text = repr(got)
        self.assertNotIn("UDID", text)
        self.assertNotIn("张三", text)


if __name__ == "__main__":
    unittest.main()
