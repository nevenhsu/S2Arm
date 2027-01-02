#!/usr/bin/env python3
"""移植開關登記表與 A/B 判法（tools/port_ab.py、runtime/include/s2a_port_sw.h）單測。局目錄全部合成，期望按構造手寫。"""
import io
import json
import random
import re
import subprocess
import sys
import tempfile
import unittest
from contextlib import redirect_stdout
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools'))
import port_ab  # noqa: E402

SW = 'DM_NVN_PRIM_LATE'


class T(unittest.TestCase):
    def setUp(self):
        t = tempfile.TemporaryDirectory()
        self.addCleanup(t.cleanup)
        self.d = Path(t.name)

    def run_dir(self, name, wall, gpu, vals=None, frames=200):
        d = self.d / name
        d.mkdir()
        tab = port_ab.table()
        got = {k: v['def'] for k, v in tab.items()} | (vals or {})
        line = ' '.join(f"{k}={v}{'' if v == tab[k]['def'] else '*'}" for k, v in got.items())
        (d / 'host.log').write_text(f'移植開關：{line}\n对照局：固定输入回放段 帧 100–{100 + frames}（{frames} 帧）\n', encoding='utf-8')
        rows = [f'{f}\t{int(wall * 1000)}\t{int(gpu * 1000)}\t0\t0' for f in range(1, 101 + frames)]
        (d / 'frames.tsv').write_text('frame\twall_us\tgpu_us\talloc_b\tgc_pause_us\n' + '\n'.join(rows) + '\n', encoding='utf-8')
        return d

    def judge(self, off, on, n=4, **k):
        a = [self.run_dir(f'a{i}', off[0] + i * .01, off[1] + i * .01, {SW: '0'}) for i in range(n)]
        b = [self.run_dir(f'b{i}', on[0] + i * .01, on[1] + i * .01, k.get('on_vals')) for i in range(n)]
        with redirect_stdout(io.StringIO()):
            return port_ab.judge(SW, a, b, k.get('seg'))

    def test_faster_is_kept(self):
        self.assertEqual(self.judge((20, 15), (19, 14))['verdict'], '保留')

    def test_same_is_kept(self):
        self.assertEqual(self.judge((20, 15), (20, 15))['verdict'], '保留')

    def test_gpu_better_frame_worse_is_removed(self):
        self.assertEqual(self.judge((20, 15), (22, 14))['verdict'], '刪除')

    def test_one_pair(self):
        self.assertEqual(self.judge((20, 15), (20.5, 15), n=1)['verdict'], '保留')

    def test_one_slow_pair_asks_for_another(self):
        self.assertEqual(self.judge((20, 15), (22, 15), n=1)['verdict'], '再跑一對')

    def test_second_variable_is_refused(self):
        r = self.judge((20, 15), (19, 14), on_vals={'DM_NVN_FDPOS': '0'})
        self.assertEqual(r['verdict'], '不判')
        self.assertIn('DM_NVN_FDPOS=0', r['why'])

    def test_arms_swapped_is_refused(self):
        a, b = self.run_dir('x', 20, 15, {SW: '0'}), self.run_dir('y', 19, 14)
        self.assertEqual(port_ab.judge(SW, [b] * 4, [a] * 4)['verdict'], '不判')

    def test_switch_that_defaults_to_off(self):
        sw = 'DM_NVN_DLSS_QUEUE'
        off, on = self.run_dir('x', 20, 15), self.run_dir('y', 19, 14, {sw: '1'})
        self.assertEqual(port_ab.judge(sw, [off] * 4, [on] * 4)['verdict'], '保留')
        self.assertEqual(port_ab.judge(sw, [off] * 4, [off] * 4)['verdict'], '不判')

    def test_manual_frame_window(self):
        d = self.run_dir('m', 20, 15)
        (d / 'host.log').write_text('沒有回放段\n', encoding='utf-8')
        self.assertEqual(port_ab.one(d, (100, 150))[0], 50)

    def test_every_switch_is_read_only_through_the_table(self):
        tab = port_ab.table()
        self.assertEqual(len(tab), (ROOT / 'runtime/include/s2a_port_sw.h').read_text(encoding='utf-8').count('    X('))
        grep = lambda pat: [x for x in subprocess.run(['git', '-C', str(ROOT), 'grep', '-hoE', pat, '--', *[f':(glob){p}/**/*.{e}' for p in ('runtime/src', 'graphics', 'macos', 'ios', 'compat/tree/src/Ryujinx.Graphics.Shader') for e in ('c', 'm', 'h', 'inc', 'cs')],
                                                       ':(exclude,glob)**/tests/**'], capture_output=True, text=True, encoding='utf-8').stdout.split('\n') if x]
        direct = grep(r'(getenv|GetEnvironmentVariable)\("(' + '|'.join(tab) + r')"')
        used = {re.search(r'S2A_SW_(\w+)', x)[1] for x in grep(r's2a_port_sw\(S2A_SW_[A-Z0-9_]+')}
        self.assertEqual([re.search(r'"(\w+)"', x)[1] for x in direct], [k for k, v in tab.items() if v['scope'] == 'xlate'], '只有翻譯器的開關可以自己讀環境，而且恰好一處')
        self.assertEqual(used, {v['id'] for v in tab.values() if v['scope'] == 'host'}, '登記的宿主開關要恰好都有人用')


class Alt(unittest.TestCase):
    """同局交替：段長 120，場景負載隨時間線性變重，開的效應 d 微秒；gpu_us 晚一行記。"""
    SW = 'DM_NVN_NOLOAD_DS'

    def setUp(self):
        t = tempfile.TemporaryDirectory()
        self.addCleanup(t.cleanup)
        self.d = Path(t.name)

    def run_dir(self, d=-500, n=6000, drift=1, draws=(900, 900), sw=None, vals=None, wall=0):
        sw = sw or self.SW
        on = lambda f: f // 120 & 1
        noise = random.Random(1)
        gpu = lambda f: 12000 + drift * f + (d if on(f) else 0) + noise.randrange(400)
        got = {k: v['def'] for k, v in port_ab.table().items()} | (vals or {})
        marks = ''.join(f'[dm] [nvn-mtl] 同局交替：{sw}={on(f)} 幀 {f}\n' for f in range(0, n, 120))
        (self.d / 'host.log').write_text('移植開關：' + ' '.join(f'{k}={v}' for k, v in got.items()) + '\n' + marks, encoding='utf-8')
        rows = [f'{f}\t{16667 + (wall if on(f) else 0)}\t\t{gpu(f - 1)}\t{draws[on(f)]}\t{100 - 10 * on(f)}' for f in range(1, n)]
        (self.d / 'frames.tsv').write_text('frame\twall_us\tdisp_us\tgpu_us\tdraw_n\tpass_n\n' + '\n'.join(rows) + '\n', encoding='utf-8')
        return port_ab.judge_alt(sw, [self.d])

    def test_small_gain_under_drift(self):
        r = self.run_dir()
        self.assertEqual(r['verdict'], '保留', r)
        self.assertAlmostEqual(r['gpu']['中位差_ms'], -0.5, delta=0.03)
        self.assertEqual(r['每幀遍數差'], -10)

    def test_slower_is_removed(self):
        self.assertEqual(self.run_dir(d=500)['verdict'], '刪除')

    def test_gpu_better_frame_worse_is_removed(self):
        self.assertEqual(self.run_dir(wall=300)['verdict'], '刪除')

    def test_no_effect_is_kept(self):
        self.assertEqual(self.run_dir(d=0, drift=0)['verdict'], '保留')

    def test_scene_mismatch_short_run_and_other_switch(self):
        self.assertIn('繪製數', self.run_dir(draws=(900, 1000))['why'])
        self.assertIn('至少要', self.run_dir(n=2000)['why'])
        self.assertIn('DM_NVN_RES_CB=0', self.run_dir(vals={'DM_NVN_RES_CB': '0'})['why'])

    def test_power_and_lasting_switches_are_refused(self):
        self.assertEqual(port_ab.alt_ok(), {'DM_NVN_FDPOS', 'DM_NVN_NOLOAD_DS', 'DM_NVN_RT_DEFER', 'DM_NVN_CLEAR_TEX_FOLD'})
        for sw in ('S2A_YIELD_PRI', 'DM_NVN_RES_CB'):
            self.assertIn('不能同局交替', self.run_dir(sw=sw)['why'])

    def test_sign_test(self):
        self.assertAlmostEqual(port_ab.sign_p([-1] * 9 + [1]), 22 / 1024)   # 2 × (C(10,0) + C(10,1)) / 2^10
        self.assertEqual(port_ab.sign_p([0, 0]), 1.0)


if __name__ == '__main__':
    unittest.main()
