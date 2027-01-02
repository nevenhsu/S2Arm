#!/usr/bin/env python3
"""拆開的 nvn_mtl.m（tools/nvn_src.py）：拆出去的每個 .inc 都由 nvn_mtl.m 直接 include 一次、展得回去；能力雜湊看得到拆出去的部分；
.inc 裡不直接用 __INCLUDE_LEVEL__（那裡恆大於 0，只給單測用的程式碼會編進正式庫）。"""
import re
import sys
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools'))
import caps_policy  # noqa: E402
import nvn_src  # noqa: E402

NVN = ROOT / 'graphics/nvn/gfx/nvn'
PARTS = [p for p in sorted(NVN.glob('*.inc')) if nvn_src.MARK in p.read_text(encoding='utf-8')]


class T(unittest.TestCase):
    def test_join(self):
        files = {'a.inc': '// A\n' + nvn_src.MARK + 'int a;\n', 'b.inc': 'int b;\n'}
        text = '#include "a.inc"   // x\n#include "b.inc"\n#include "gone.inc"\nint c;\n'
        self.assertEqual(nvn_src.join(text, files.get), 'int a;\n#include "b.inc"\n#include "gone.inc"\nint c;\n')

    def test_residency_goes_through_the_helpers(self):
        """DM_NVN_RES_CB：漏一處直接結束 / 直接建命令緩衝，開關一開那個緩衝用到的資源就不在駐留集裡"""
        hit = {'end': [], 'attach': [], 'make': []}
        for p in sorted(x for x in NVN.iterdir() if x.suffix in ('.m', '.inc', '.h')):
            for line in p.read_text(encoding='utf-8').split('\n'):
                code = line.split('//')[0]
                for k, pat in (('end', r'\bendCommandBuffer\]'), ('attach', r'\baddResidencySet:'), ('make', r'\[g_(?:sp_)?q commandBuffer')):
                    hit[k] += [(p.name, code.split('(')[0].strip())] * len(re.findall(pat, code))
        self.assertEqual(sorted(hit['end']), [('nvn_mtl.m', 'static void cb_end'), ('nvn_rec.h', 'case RO_CB_END: if')])
        self.assertEqual(hit['attach'], [('nvn_mtl.m', 'static void res_attach')] * 2 + [('nvn_mtl.m', 'if')])   # 主集合和上傳的小集合；最後一處：開關關著時的圖層集合
        self.assertEqual(hit['make'], [])

    def test_every_part_is_joined_once(self):
        main, joined = (ROOT / nvn_src.MAIN).read_text(encoding='utf-8'), nvn_src.load(ROOT)
        self.assertTrue(PARTS)
        for p in PARTS:
            self.assertEqual(len(re.findall(rf'(?m)^#include "{p.name}"', main)), 1, p.name)
            self.assertNotIn(f'#include "{p.name}"', joined)

    def test_no_include_level_in_parts(self):
        for p in sorted(NVN.glob('*.inc')):
            self.assertIsNone(re.search(r'(?m)^\s*#\s*(if|elif).*__INCLUDE_LEVEL__', p.read_text(encoding='utf-8')), p.name)

    def test_gate_lists_every_part(self):
        listed = re.search(r'(?m)^NVN_MTL_SRC="([^"]*)"', (ROOT / 'graphics/gate.sh').read_text(encoding='utf-8'))[1].split()
        self.assertEqual(sorted(x for x in listed if x.endswith('.inc')), [f'graphics/nvn/gfx/nvn/{p.name}' for p in PARTS])

    def test_capability_hash_covers_parts(self):
        read = caps_policy.repo_reader(str(ROOT))
        base = caps_policy.signal_hashes(read)
        name = f'graphics/nvn/gfx/nvn/{PARTS[0].name}'
        changed = caps_policy.signal_hashes(lambda n: read(n) + b'\nint s2a_changed;\n' if n == name else read(n))
        self.assertNotEqual(base['widen'], changed['widen'])
        self.assertEqual(base['fps60'], changed['fps60'])


if __name__ == '__main__':
    unittest.main()
