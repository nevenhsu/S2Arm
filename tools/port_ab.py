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

  port_ab.py alt <開關> <局目錄>… [--frames 起-止]
        判同局交替的局（只適用只改每幀工作量、而且在可交替名單裡的開關）。起局帶 S2A_PORT_ALT=<開關>[:段長] 和
        S2A_FRAMES_TSV=<局目錄>/frames.tsv，其他開關全部缺省，同一場景跑 200 秒左右。
        每個「開」段和前後兩個「關」段的平均比（場景慢慢變的影響抵消），每段丟掉首尾各 15 幀。

run / judge 的判法：看幀間隔 p50 / p95 和 GPU 均值。兩組範圍不重疊才算有差別；有變好、沒有變差 = 保留，其餘 = 刪除。
每組至少 4 局才下結論：每組 2 局時，兩組其實相同也有三分之一的機會「範圍不重疊」；每組 4 局降到 35 分之 1。
alt 的判法：至少 20 對；每段 GPU 時間中位數的成對差做符號檢定，p < 0.05 才算有差別。GPU 變好而幀間隔沒變差 = 保留，其餘 = 刪除；兩臂每幀繪製數差 5% 以上不判。
先核起局日誌「移植開關：」行：A 組這個開關是 0，B 組是開，其他開關全部缺省；對不上就不判。
退出碼：0 判完；2 不判；3 有局沒跑成。
"""
import argparse
import json
import math
import os
import re
import statistics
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
ALT = re.compile(r'同局交替：(\w+)=(\d+) 幀 (\d+)')
TRIM, MIN_PAIRS = 15, 20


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


def alt_ok(path=ROOT / 'runtime/include/s2a_port_sw.h'):
    text = Path(path).read_text(encoding='utf-8')
    ids = re.findall(r'X\((\w+)\)', re.search(r'#define S2A_PORT_ALT_OK\(X\)(.*)', text)[1])
    return {k for k, v in table(path).items() if v['id'] in ids}


def alt_pairs(d, sw, seg=None):
    """一局 → 每個「開」段對前後「關」段平均的差：[{gpu, wall, draws, passes}]，和兩臂每幀繪製數。"""
    d = Path(d)
    marks = [(int(f), int(v) != 0) for s, v, f in ALT.findall((d / 'host.log').read_text(encoding='utf-8', errors='replace')) if s == sw]
    rows = {}
    with open(d / 'frames.tsv', encoding='utf-8') as f:
        head = f.readline().rstrip('\n').split('\t')
        ix = {k: head.index(k) for k in ('frame', 'wall_us', 'gpu_us', 'draw_n', 'pass_n')}
        for line in f:
            c = line.rstrip('\n').split('\t')
            if len(c) < len(ix) or not c[ix['frame']].isdigit():
                continue
            rows[int(c[ix['frame']])] = {k: int(c[i]) if c[i].isdigit() else None for k, i in ix.items()}
    last = max(rows, default=0) + 1
    segs = []
    for (a, on), (b, _) in zip(marks, marks[1:] + [(last, None)]):
        lo, hi = a + TRIM, b - TRIM   # 幀號 [lo, hi)
        if hi - lo < 20 or (seg and not (seg[0] <= lo and hi <= seg[1])):
            segs.append(None)
            continue
        pick = lambda k, shift=0: [rows[n + shift][k] for n in range(lo, hi) if n + shift in rows and rows[n + shift][k] is not None]
        v = {'gpu': pick('gpu_us', 1), 'wall': pick('wall_us'), 'draws': pick('draw_n'), 'passes': pick('pass_n')}   # 第 n 行的 gpu_us 是第 n - 1 幀的
        segs.append({'on': on, **{k: statistics.median(x) for k, x in v.items()}} if all(len(x) >= 20 for x in v.values()) else None)
    out = []
    for p, q, r in zip(segs, segs[1:], segs[2:]):
        if p and q and r and q['on'] and not p['on'] and not r['on']:
            out.append({k: (q[k], (p[k] + r[k]) / 2) for k in ('gpu', 'wall', 'draws', 'passes')})
    return out


def sign_p(diffs):
    """成對差的雙側符號檢定；相等的對不計。"""
    lo, hi = sum(x < 0 for x in diffs), sum(x > 0 for x in diffs)
    n = lo + hi
    return min(1.0, 2 * sum(math.comb(n, i) for i in range(min(lo, hi) + 1)) / 2 ** n) if n else 1.0


def judge_alt(sw, dirs, seg=None):
    tab = table()
    no = lambda why: {'switch': sw, 'verdict': '不判', 'why': why}
    if sw not in tab or sw not in alt_ok():
        return no('這個開關不能同局交替，用 run 或 judge')
    plain = {k: {**v} for k, v in tab.items()}
    bad = []
    for d in dirs:
        m = LINE.search((Path(d) / 'host.log').read_text(encoding='utf-8', errors='replace'))
        got = dict(x.rstrip('*').split('=') for x in m.group(1).split()) if m else {}
        bad += [f'{d}: {k}={got.get(k)}（應 {v["def"]}）' for k, v in plain.items() if got.get(k) != v['def']]
    if bad:
        return no('；'.join(bad))
    try:
        pairs = [p for d in dirs for p in alt_pairs(d, sw, seg)]
    except (OSError, ValueError) as e:
        return no(str(e))
    if len(pairs) < MIN_PAIRS:
        return no(f'只有 {len(pairs)} 對，至少要 {MIN_PAIRS} 對')
    on, off = (statistics.median(p['draws'][i] for p in pairs) for i in (0, 1))
    if abs(on - off) > 0.05 * max(on, off):
        return no(f'兩臂每幀繪製數差太多（開 {on:.0f}、關 {off:.0f}），場景對不上')
    r = {}
    for k in ('gpu', 'wall'):
        d = [(p[k][0] - p[k][1]) / 1000 for p in pairs]
        r[k] = {'中位差_ms': round(statistics.median(d), 3), '開更低': f'{sum(x < 0 for x in d)}/{len(d)}', 'p': round(sign_p(d), 4)}
    sure = lambda k: r[k]['p'] < 0.05 and r[k]['中位差_ms']
    good = (sure('gpu') or 0) < 0 and not (sure('wall') or 0) > 0
    return {'switch': sw, 'verdict': '保留' if good else '刪除', 'gpu': r['gpu'], '幀間隔': r['wall'],
            '每幀遍數差': round(statistics.median(p['passes'][0] - p['passes'][1] for p in pairs), 1)}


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
    k = sp.add_parser('alt')
    k.add_argument('switch')
    k.add_argument('dirs', nargs='+')
    k.add_argument('--frames')
    o = ap.parse_args()
    tab = table()
    if o.cmd == 'list':
        for v in tab.values():
            print(f"{v['env']}\t缺省 {v['def']}\t{v['scope']}\t{v['where']}\t{'可同局交替' if v['env'] in alt_ok() else '分局'}\t關掉：{v['off']}")
        return 0
    if o.cmd == 'alt':
        res = judge_alt(o.switch, o.dirs, tuple(int(x) for x in o.frames.split('-')) if o.frames else None)
        print(json.dumps(res, ensure_ascii=False))
        return 2 if res['verdict'] == '不判' else 0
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
