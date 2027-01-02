"""一键出包逐行输出 → 里程碑（pack/jobs/milestones.py OneclickLines：打 iPhone 包）。
样例行照 pack/oneclick/oneclick.sh 的 t() 格式（「[时刻] 文本」）与 pack/orch/oneclick_win.py 的步开头 / 收尾行手写；
期望段序按「Mac：④ 刷新 → 准备资源，直连临时版本 → 编译着色器库，最后一段标志行 → 最后一段；Windows：按步名表」手写，不跑被测逻辑推。"""
import os
from pathlib import Path
import tempfile
import threading
import time
import types
import unittest
from unittest import mock

import jobcase  # noqa: F401  按其他 pack/jobs 单测的做法先导入，设好模块路径

import milestones as ms

ONECLICK_SH = Path(__file__).resolve().parents[2] / "oneclick" / "oneclick.sh"
ANALYZE = [] if os.name == "nt" else ["analyze"]   # Windows 的计划没有分析画面（plan 去掉，见 milestones.plan）

MAC_HEAD = [
    "[12:00:00] ① 认出：合成游戏（1.0.0，程序号 0100000000ABCDEF，款 合成款）；单本体；输出 /out",
    "[12:00:01] ▶ 播种开始",
    "[12:00:02] ④ 播种：合成款@oc-1",
    "[12:00:02]    播种完成，用时 1 秒",
    "[12:00:02] ▶ 刷新各阶段开始",
    "[12:00:02] ④ 刷新各阶段（改写 / 系统数据 / 宽屏界面布局 / 追加内容 / RomFS 索引 / 直连配置推导 / 抽取 / 直连库；首次几分钟到十几分钟）…",
]
MAC_IOS_TAIL = [
    "[12:05:00]    🟢 合成款 直连库已刷新",
    "[12:05:00] ▶ 出包开始",
    "[12:05:00] ④ 出包（编 App、adhoc 签名、资源包）…",
    "[12:09:00] 🟢 完成：合成款.ipa",
]


class Recorder:
    """假作业上下文：发计划后按顺序记下进过的段（ms.enter 的第二个参数）"""
    def __init__(self, test, kind):
        tmp = tempfile.TemporaryDirectory()
        test.addCleanup(tmp.cleanup)
        self.c = types.SimpleNamespace(guard=threading.RLock(), r={}, private=Path(tmp.name), milestone=None,
                                       begin=lambda *a: None, emit=lambda *a, **k: None)
        self.base = Path(tmp.name)
        ms.plan(self.c, 1.0, kind)
        patcher = mock.patch.object(ms, "enter", wraps=ms.enter)
        self.enter = patcher.start()
        test.addCleanup(patcher.stop)

    def entered(self):
        return [call.args[1] for call in self.enter.call_args_list]


def wait_for(c, mid, seconds=60):   # 防挂死上限，不是判据（12-07：原 6 秒等每秒一次的观察者，门禁机停顿时假红）
    end = time.monotonic() + seconds
    while time.monotonic() < end and getattr(c, "milestone", None) != mid:
        time.sleep(0.05)
    return getattr(c, "milestone", None)


class MacDirectLibTests(unittest.TestCase):
    def roots_with_direct_lib(self, base):
        """产物根：追加内容与界面布局都收尾（.refresh/<款>.<进程号>/{aoc,uilayout}.rc）、直连临时版本已出现"""
        roots = base / "roots"
        (roots / ".refresh" / "合成款.42").mkdir(parents=True)
        for rc in ("aoc.rc", "uilayout.rc"):
            (roots / ".refresh" / "合成款.42" / rc).write_text("0")
        (roots / "合成款@dl-1.tmp").mkdir()
        return roots

    def test_full_sequence_with_direct_lib(self):
        r = Recorder(self, "ipa_dual")
        lines = ms.OneclickLines(r.c, self.roots_with_direct_lib(r.base), "ipa")
        try:
            for t in MAC_HEAD:
                lines(t)
            self.assertEqual(lines.kuan, "合成款")
            self.assertEqual(wait_for(r.c, "direct"), "direct")   # 观察者每秒看一次产物根
            for t in MAC_IOS_TAIL:
                lines(t)
        finally:
            lines.close()
        self.assertEqual(r.entered(), ["refresh", *ANALYZE, "direct", "ipa"])

    def test_oneclick_sh_prints_final_mark(self):
        """oneclick.sh 出 iPhone 包开工前打这一行开头标志（t "…"），作业层按它进最后一段"""
        src = ONECLICK_SH.read_text(encoding="utf-8")
        self.assertIn('t "' + ms.MAC_FINAL_MARKS["ipa"] + "（", src)


class ShadersPartialTests(unittest.TestCase):
    """一路着色器抽取作废时完成页要说（12-13：Windows 一款 115 支只剩 3 支，出包一路绿）"""
    LOG = ("  [抽取] 🟡 S2Arm 抽取没跑成（缺 112 支：PermissionError: [WinError 32] 另一个程序正在使用此文件，进程无法访问。: "
           "'C:\\\\Users\\\\某人\\\\x\\\\s2x\\\\src\\\\p13688.pk'；C:/x/s2x.log），只用直连抽取的结果\n")
    WHY = "缺 112 支：PermissionError: [WinError 32] 另一个程序正在使用此文件，进程无法访问。"

    def test_log_to_completion_page(self):
        import sys
        sys.path.insert(0, str(Path(__file__).resolve().parents[3]))
        from pack.orch import oneclick_win as ow
        self.assertEqual(ow.SHADERS_PARTIAL, ms.SHADERS_PARTIAL)
        with tempfile.TemporaryDirectory() as t:
            run = mock.Mock(out=Path(t)); lib = Path(t) / "direct"; lib.mkdir(); log = Path(t) / "direct_lib.log"
            log.write_text("[抽取] 🟢 8 路\n", encoding="utf-8")
            self.assertEqual(ow.built_lib(run, lib), lib); run.say.assert_not_called()   # 抽取正常：不说
            log.write_text(self.LOG, encoding="utf-8")
            self.assertEqual(ow.built_lib(run, lib), lib)   # 照常交库，不拦出包
            said = run.say.call_args.args[0]
        c = mock.Mock(); lines = ms.OneclickLines(c, Path("/none"), "ipa")
        lines(said); lines(said); lines("[10:00:09] 组工作根：9.0 秒".replace("组工作根", "别的"))
        c.diagnostic.assert_called_once_with("有一部分着色器没能提前编好，原因：" + self.WHY, code="direct_partial", severity="warning")


class MacIosUnchangedTests(unittest.TestCase):
    def test_ios_sequence(self):
        r = Recorder(self, "ipa_dual")
        lines = ms.OneclickLines(r.c, r.base / "roots", "ipa")
        try:
            for t in MAC_HEAD + MAC_IOS_TAIL:
                lines(t)
        finally:
            lines.close()
        self.assertEqual(r.entered(), ["refresh", "ipa"])

    def test_ios_watcher_needs_ui_layout_and_aoc(self):
        # iPhone 刷新：追加内容 ‖ 界面布局都收尾才进分析画面；只有追加内容收尾不算
        with tempfile.TemporaryDirectory() as d:
            roots = Path(d)
            run = roots / ".refresh" / "合成款.7"
            run.mkdir(parents=True)
            w = ms.DirectWatcher(types.SimpleNamespace(), roots, "合成款")
            (run / "aoc.rc").write_text("0")
            self.assertFalse(w.assets_done())
            (run / "uilayout.rc").write_text("0")
            self.assertTrue(w.assets_done())
            other = ms.DirectWatcher(types.SimpleNamespace(), roots, "别款")
            self.assertFalse(other.assets_done())


class WinSequenceTests(unittest.TestCase):
    def feed(self, kind, texts, final="ipa"):
        r = Recorder(self, kind)
        lines = ms.OneclickLines(r.c, r.base / "roots", final)
        seen = []
        for t in texts:
            lines(t)
            seen.append((t, r.c.milestone))
        lines.close()
        return r.entered(), dict(seen)

    def test_ios_windows_sequence_unchanged(self):
        texts = []
        for name in ("解包", "播种", "八个轻阶段", "抽取 + 直连库", "组工作根", "ipa 收尾"):
            texts += [f"[10:00:00] 开始：{name}", f"[10:00:09] {name}：9.0 秒"]
        entered, _ = self.feed("ipa_dual", texts, final="ipa")
        self.assertEqual(entered, ["refresh", "direct", "ipa"])


if __name__ == "__main__":
    unittest.main()
