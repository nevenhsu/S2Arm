#!/usr/bin/env python3
"""移植優化逐項 A/B（Mac 上跑）。開關清單讀 runtime/include/s2a_port_sw.h，一次只變一個：A = 關、B = 開（缺省值；缺省就是關的開關用 1）。

  port_ab.py list
        列出登記的開關。
  port_ab.py run <款> <快照目錄> <手柄錄像.tsv@起始幀> [開關…] [--rounds 4] [--out <目錄>]
        逐個開關跑 tools/ab_fixed.sh perf（同一即時存檔起點、同一段輸入、A B B A 交替）再判。不給開關 = 全部 host 範圍的。
        要 S2A_PRIVATE_TOOLS（entry_check 所在目錄）；沒有就手動跑局，用下面的 judge。
  port_ab.py judge <開關> --off <局目錄>… --on <局目錄>… [--frames 起-止]
        判已經跑好的局。局目錄要有 host.log 和 frames.tsv（起局帶 S2A_FRAMES_TSV=<局目錄>/frames.tsv）。
        手動局用 --frames 給要比的上屏幀段；有固定輸入回放的局不用給。

判法：看幀間隔 p50 / p95 和 GPU 均值。兩組範圍不重疊才算有差別；有變好、沒有變差 = 保留，其餘 = 刪除。
每組至少 4 局才下結論：每組 2 局時，兩組其實相同也有三分之一的機會「範圍不重疊」；每組 4 局降到 35 分之 1。
先核起局日誌「移植開關：」行：A 組這個開關是 0，B 組是開，其他開關全部缺省；對不上就不判。
退出碼：0 判完；2 不判；3 有局沒跑成。
"""
import argparse
import json
import os
import re
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools'))
from ab_fixed_perf import compare, one  # noqa: E402

ROW = re.compile(r'^\s*X\((\w+),\s*"(\w+)",\s*(\d+),\s*(\d+),\s*(host|xlate),\s*"([^"]*)",\s*"([^"]*)"\)', re.M)
LINE = re.compile(r'移植開關：(.*)')
KEYS = ('帧间隔p50_ms', '帧间隔p95_ms', 'GPU均值_ms')
MIN_RUNS = 4


def table(path=ROOT / 'runtime/include/s2a_port_sw.h'):
    keys = ('id', 'env', 'def', 'max', 'scope', 'where', 'off')
    return {r[1]: dict(zip(keys, r)) for r in ROW.findall(Path(path).read_text(encoding='utf-8'))}


def on_value(row):
    return row['def'] if row['def'] != '0' else '1'


def bad_switches(d, sw, off, tab):
    """這局的開關取值不對就返回說明，對就返回 None。"""
    m = LINE.search((Path(d) / 'host.log').read_text(encoding='utf-8', errors='replace'))
    if not m:
        return f'{d}: host.log 沒有「移植開關：」行（宿主太舊）'
    got = dict(x.rstrip('*').split('=') for x in m.group(1).split())
    want = {k: v['def'] for k, v in tab.items()} | {sw: '0' if off else on_value(tab[sw])}
    diff = [f'{k}={got.get(k)}（應 {v}）' for k, v in want.items() if got.get(k) != v]
    return f'{d}: ' + '、'.join(diff) if diff else None


def judge(sw, off, on, seg=None):
    tab = table()
    if sw not in tab:
        return {'switch': sw, 'verdict': '不判', 'why': '沒有登記這個開關'}
    bad = [b for d, o in [(x, True) for x in off] + [(x, False) for x in on] if (b := bad_switches(d, sw, o, tab))]
    if bad:
        return {'switch': sw, 'verdict': '不判', 'why': '；'.join(bad)}
    try:
        a, b = [one(d, seg) for d in off], [one(d, seg) for d in on]
    except (OSError, ValueError) as e:
        return {'switch': sw, 'verdict': '不判', 'why': str(e)}
    n = [x for x, _ in a + b]
    if max(n) > min(n) * 1.01:
        return {'switch': sw, 'verdict': '不判', 'why': f'回放段幀數不一致：{n}'}
    m = compare([r for _, r in a], [r for _, r in b])
    if min(len(a), len(b)) < MIN_RUNS:
        return {'switch': sw, 'verdict': '不判', 'why': f'每組至少要 {MIN_RUNS} 局（關 {len(a)}、開 {len(b)}）'}
    seen = [(k, m[k]) for k in KEYS if m.get(k) and m[k]['beyond']]
    better = [k for k, v in seen if v['b'] < v['a']]
    worse = [k for k, v in seen if v['b'] > v['a']]
    return {'switch': sw, 'verdict': '保留' if better and not worse else '刪除', 'why': f"變好 {better or '無'}、變差 {worse or '無'}"}


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sp = ap.add_subparsers(dest='cmd', required=True)
    sp.add_parser('list')
    r = sp.add_parser('run')
    for x in ('game', 'snap', 'pad'):
        r.add_argument(x)
    r.add_argument('switches', nargs='*')
    r.add_argument('--rounds', type=int, default=MIN_RUNS)
    r.add_argument('--out', default=str(Path.home() / '.s2arm/run/s2arm/ab_fixed/port'))
    j = sp.add_parser('judge')
    j.add_argument('switch')
    j.add_argument('--off', nargs='+', required=True)
    j.add_argument('--on', nargs='+', required=True)
    j.add_argument('--frames')
    o = ap.parse_args()
    tab = table()
    if o.cmd == 'list':
        for v in tab.values():
            print(f"{v['env']}\t缺省 {v['def']}\t{v['scope']}\t{v['where']}\t關掉：{v['off']}")
        return 0
    if o.cmd == 'judge':
        res = judge(o.switch, o.off, o.on, tuple(int(x) for x in o.frames.split('-')) if o.frames else None)
        print(json.dumps(res, ensure_ascii=False))
        return 2 if res['verdict'] == '不判' else 0
    if not os.environ.get('S2A_PRIVATE_TOOLS'):
        print('沒有設 S2A_PRIVATE_TOOLS：手動跑局後用 judge', file=sys.stderr)
        return 3
    sws = o.switches or [k for k, v in tab.items() if v['scope'] == 'host']
    for sw in sws:
        if sw not in tab or tab[sw]['scope'] != 'host':
            print(f'{sw}：沒登記，或是翻譯期開關（要先重譯著色器，用 judge）', file=sys.stderr)
            return 2
    rc = 0
    for sw in sws:
        d = Path(o.out) / sw
        p = subprocess.run(['bash', str(ROOT / 'tools/ab_fixed.sh'), 'perf', o.game, o.snap, o.pad, f'{sw}=0', f"{sw}={on_value(tab[sw])}", str(o.rounds), str(d)])
        if p.returncode:
            print(json.dumps({'switch': sw, 'verdict': '不判', 'why': f'ab_fixed.sh 退出 {p.returncode}'}, ensure_ascii=False))
            rc = 3
            continue
        res = judge(sw, [d / f'a{i + 1}' for i in range(o.rounds)], [d / f'b{i + 1}' for i in range(o.rounds)])
        print(json.dumps(res, ensure_ascii=False))
        rc = rc or (2 if res['verdict'] == '不判' else 0)
    return rc


if __name__ == '__main__':
    sys.exit(main())
