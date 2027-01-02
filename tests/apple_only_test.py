#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
"""apple_only_test.py：tools/apple_only.py 的化簡規則與守門。純文字處理，任何機器都能跑。
  ① 化簡規則逐條對期望文字；② 隨機條件鏈：化簡前後用獨立的小前處理器在蘋果設定下展開，留下的行必須相同；
  ③ 倉庫現況 0 處；④ 負對照：塞回一個平台條件、一個別的平台的 include，都要報紅"""
import os
import random
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, 'tools'))
import apple_only as A

fails = 0


def ck(name, ok, more=''):
    global fails
    if not ok: fails += 1
    print(('✓ ' if ok else '【紅】') + name + ('' if ok else f'：{more}'))


CASES = [
    ('恆真整段留下', '#if defined(__APPLE__)\na\n#endif\nb', 'a\nb'),
    ('恆假整段拿掉', 'x\n#ifdef __ANDROID__\na\n#endif\nb', 'x\nb'),
    ('恆假取 else', '#if defined(__ANDROID__) || defined(__OHOS__)\na\n#else\nb\n#endif', 'b'),
    ('ifndef', '#ifndef __APPLE__\na\n#else\nb\n#endif', 'b'),
    ('elif 恆真變 else', '#if FOO\na\n#elif defined(__APPLE__)\nb\n#else\nc\n#endif', '#if FOO\na\n#else\nb\n#endif'),
    ('第一支恆假，下一支升成 if', '#if defined(__ANDROID__)\na\n#elif FOO\nb\n#else\nc\n#endif', '#if FOO\nb\n#else\nc\n#endif'),
    ('中間一支恆假', '#if FOO\na\n#elif defined(__linux__)\nb\n#elif BAR\nc\n#endif', '#if FOO\na\n#elif BAR\nc\n#endif'),
    ('部分化簡', '#if defined(__APPLE__) && TARGET_OS_IPHONE\na\n#endif', '#if TARGET_OS_IPHONE\na\n#endif'),
    ('混用時補括號', '#if (defined(__APPLE__) && X) || Y || S2A_LINUX_HOST\na\n#endif', '#if X || Y\na\n#endif'),
    ('不同運算子要括號', '#if (X || Y) && !defined(__OHOS__) && Z\na\n#endif', '#if (X || Y) && Z\na\n#endif'),
    ('否定複合', '#if !(defined(__APPLE__) && (X || Y))\na\n#endif', '#if !(X || Y)\na\n#endif'),
    ('比較留著', '#if defined(__APPLE__) && __IPHONE_OS_VERSION_MAX_ALLOWED >= 260000\na\n#endif', '#if __IPHONE_OS_VERSION_MAX_ALLOWED >= 260000\na\n#endif'),
    ('__has_include 留著', '#if defined(__APPLE__) && __has_include(<a/b.h>)\na\n#endif', '#if __has_include(<a/b.h>)\na\n#endif'),
    ('不相干的原樣', '#  if FOO  /* k */\na\n#  endif // z', '#  if FOO  /* k */\na\n#  endif // z'),
    ('死碼裡的巢狀', '#ifdef __OHOS__\n#if FOO\na\n#else\nb\n#endif\n#endif\nc', 'c'),
    ('註解裡的不算', '/*\n#if defined(__ANDROID__)\n*/\na', '/*\n#if defined(__ANDROID__)\n*/\na'),
    ('字串裡的 /* 不算', 'p = "/*";\n#ifdef __ANDROID__\na\n#endif', 'p = "/*";'),
    ('續行條件', '#if defined(__ANDROID__) || \\\n    FOO\na\n#endif', '#if FOO\na\n#endif'),
]
for name, src, want in CASES:
    got = A.strip(src)
    ck('① ' + name, got == want, repr(got))
for name, src in (('平台名參與比較要拒絕', '#if __ANDROID__ >= 30\n#endif'), ('少 endif 要拒絕', '#if FOO\na')):
    try: A.strip(src); ok = False
    except ValueError: ok = True
    ck('① ' + name, ok)


def expand(text, macros):
    """獨立的展開：把條件翻成 Python 求值，不用 apple_only 的任何一段"""
    def val(kind, r):
        if kind != 'if': return (r.strip() in macros) == (kind == 'ifdef')
        e = re.sub(r'defined\s*\(\s*(\w+)\s*\)', lambda m: str(m.group(1) in macros), r)
        return eval(e.replace('||', ' or ').replace('&&', ' and ').replace('!', ' not '))
    out, st = [], []
    for l in text.split('\n'):
        m = re.match(r'#(if|ifdef|ifndef|elif|else|endif)\b(.*)', l)
        if not m:
            if l and all(s[0] for s in st): out.append(l)   # 整份被清空時只剩一個空字串，不算一行
            continue
        k, r = m.groups()
        if k in ('if', 'ifdef', 'ifndef'): v = val(k, r); st.append([v, v])
        elif k == 'endif': st.pop()
        else:
            v = not st[-1][1] and (k == 'else' or val('if', r)); st[-1][0] = v; st[-1][1] = st[-1][1] or v
    return out


def rnd_expr(r, d=0):
    k = r.random()
    if d > 2 or k < .45: return f"defined({r.choice(['__APPLE__', '__ANDROID__', '__OHOS__', '__linux__', 'X', 'Y', 'Z'])})"
    if k < .6: return '!' + (f'({rnd_expr(r, d + 1)})')
    return '(' + f" {r.choice(['&&', '||'])} ".join(rnd_expr(r, d + 1) for _ in range(r.randint(2, 3))) + ')'


def rnd_block(r, d=0):
    out = []
    for _ in range(r.randint(1, 3)):
        if d > 2 or r.random() < .4: out.append(f'L{r.randrange(10 ** 6)}'); continue
        out.append('#if ' + rnd_expr(r)); out += rnd_block(r, d + 1)
        for _ in range(r.randint(0, 2)): out.append('#elif ' + rnd_expr(r)); out += rnd_block(r, d + 1)
        if r.random() < .5: out.append('#else'); out += rnd_block(r, d + 1)
        out.append('#endif')
    return out


r, bad = random.Random(20270102), ''
for n in range(3000):
    src = '\n'.join(rnd_block(r)); new = A.strip(src)
    if any(A.mentions(l) for l in new.split('\n') if l.startswith('#')): bad = '還有平台名：' + src; break
    for bits in range(8):
        mac = {'__APPLE__'} | {v for i, v in enumerate('XYZ') if bits >> i & 1}
        if expand(src, mac) != expand(new, mac): bad = f'{mac}\n{src}\n=>\n{new}'; break
    if bad: break
ck('② 3000 組隨機條件鏈 × 8 種設定，留下的行相同', not bad, bad)

left = [(f, n, l) for f in A.files() for n, _, l in A.problems(f, A.read(f))]
ck(f'③ 範圍內 {len(A.files())} 個檔 0 處平台條件', not left, f'{len(left)} 處，頭一處 {left[:1]}')
gone = [f for f in A.KEEP if not os.path.exists(os.path.join(ROOT, f))]
ck('③ 豁免的檔都還在（不在了就刪掉那一列）', not gone, gone)
ck('④ 塞回平台條件要紅', len(A.problems('a.c', 'x\n#if defined(__ANDROID__)\n#endif')) == 1)
ck('④ 塞回別的平台的 include 要紅', len(A.problems('a.c', '#include "../../android/native/module.h"')) == 1)
print(f'apple_only_test：{fails} 紅'); sys.exit(1 if fails else 0)
