# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
"""app_platforms.py：選平台的規則。期望值手寫，不讀實作裡的常數。"""
import contextlib
import io
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / "pack/jobs"))
import app_platforms as ap  # noqa: E402


class AppPlatformsTest(unittest.TestCase):
    def test_parse(self):
        for text, want in (("", ("ios", "tvos", "mac")), (None, ("ios", "tvos", "mac")), ("all", ("ios", "tvos", "mac")),
                           ("mac", ("mac",)), (" Mac , ios,mac", ("ios", "mac"))):
            self.assertEqual(ap.parse(text), want, text)
        for text in ("macos", "mac,android", "all,mac"):
            with self.assertRaises(ValueError, msg=text):
                ap.parse(text)

    def test_contents(self):
        """選了什麼 → 帶哪些殼、帶不帶裝置工具"""
        for text, shells, devices in (("mac", [], False), ("ios", ["Shell"], True), ("ios,mac", ["Shell"], True),
                                      ("tvos", ["Shell", "Shell-tvOS"], True), ("", ["Shell", "Shell-tvOS"], True)):
            self.assertEqual(list(ap.shells(ap.parse(text)).values()), shells, text)
            self.assertEqual(ap.has_devices(ap.parse(text)), devices, text)

    def test_jobs(self):
        mac = {"platforms": ["mac"]}
        self.assertIsNone(ap.missing({"operation": "build"}, mac))
        self.assertEqual(ap.missing({"operation": "ipa"}, mac), "ios")
        self.assertEqual(ap.missing({"operation": "ipa", "platform": "tvos"}, {"platforms": ["ios"]}), "tvos")
        self.assertEqual(ap.missing({"operation": "build"}, {"platforms": ["ios", "tvos"]}), "mac")
        self.assertIsNone(ap.missing({"operation": "launch"}, {"platforms": ["ios"]}))   # 啟動已出好的包不擋
        for request in ({"operation": "build"}, {"operation": "ipa"}, {"operation": "ipa", "platform": "tvos"}):
            self.assertIsNone(ap.missing(request, {}))   # 沒寫欄位 = 全帶

    def test_cli(self):
        with tempfile.TemporaryDirectory() as d:
            engine = Path(d, "engine.json")
            for platforms, want in ((["mac"], []), (["ios"], ["Shell"]), (None, ["Shell", "Shell-tvOS"])):
                engine.write_text(json.dumps({} if platforms is None else {"platforms": platforms}))
                out = subprocess.run([sys.executable, "-I", str(ROOT / "pack/jobs/app_platforms.py"), "shells", str(engine)],
                                     capture_output=True, text=True, check=True).stdout.split()
                self.assertEqual(out, want)

    def test_job_is_refused_before_it_runs(self):
        """真走作業入口：只帶 Mac 的引擎收到 iPhone 出包 → 失敗碼 tool_missing、出包函式沒被叫到；Mac 出包照常做"""
        import main as jobs
        with tempfile.TemporaryDirectory() as d:
            engine = Path(d, "engine"); engine.mkdir()
            (engine / "engine.json").write_text(json.dumps({"platforms": ["mac"]}))
            ran = []
            def go(name, **extra):
                request = Path(d, name + ".json")
                request.write_text(json.dumps(dict(schema=1, taskId=name, privateRoot=str(Path(d, "private")), engineDir=str(engine), **extra)))
                def work(c):
                    ran.append(c.operation)
                    return {}
                with mock.patch.object(jobs.embedded, "install"), mock.patch.object(jobs.layout, "ensure"), contextlib.redirect_stdout(io.StringIO()) as out:
                    code = jobs._run_request(request, operation_overrides={"ipa": work, "build": work})
                return code, out.getvalue()
            code, text = go("phone", operation="ipa", gameId="0100000000010000")
            self.assertNotEqual(code, 0)
            self.assertIn("tool_missing", text)
            self.assertEqual(ran, [])
            self.assertEqual(go("mac", operation="build", gameId="0100000000010000")[0], 0)
            self.assertEqual(ran, ["build"])


if __name__ == "__main__":
    unittest.main()
