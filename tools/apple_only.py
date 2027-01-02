#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
"""apple_only.py：蘋果專用架構的守門與改寫工具（docs/apple-architecture.md）。

  apple_only.py check            範圍內的原始碼不得再有安卓 / 鴻蒙 / Linux 宿主的前處理條件，也不得 include 那些平台的目錄。有就逐行列出，退 1
  apple_only.py strip [檔案…]    就地化簡條件（不給檔案 = 範圍內全部）：蘋果為真、其餘平台為假；認不得的條件原樣保留
  apple_only.py files            列出範圍內的檔案

化簡只動前處理條件和被判為死碼的行，留下的程式碼逐字不變。正確性不靠這支程式自己證明：
tests/apple_only_test.py 測化簡規則，改寫前後另用編譯器前處理到蘋果目標比對（做法見上述文件）。
"""
import os
import re
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
TRUE = {'__APPLE__'}
FALSE = {'__ANDROID__', '__OHOS__', '__linux__', 'S2A_LINUX_HOST', 'S2A_CV_NO_VT', 'S2A_ANDROID_VK_BACKEND_NVN_VK'}   # 後兩個只有安卓建置與安卓檔單測會定義
KNOWN = TRUE | FALSE
# 範圍：只在蘋果目標上編的原生層與圖形層。前綴以 / 結尾 = 整個目錄
SCOPE = ('runtime/src/', 'runtime/include/', 'platform/', 'graphics/nvn/', 'graphics/track/', 'graphics/metal/', 'graphics/loop/',
         'ios/', 'macos/', 'shell/')
# 不在範圍：回放核心只給 Vulkan 用，等整批移除；測試與第三方另計
OUT = ('graphics/nvn/replay/', 'graphics/nvn/tests/', 'graphics/nvn/third_party/', 'graphics/nvn/tools/')
# 同一份原始碼也在 Windows / Linux 主機上編成出包工具，或本身就是別的平台的檔：檔案 → 理由
KEEP = {
    'runtime/include/s2a_linux_host.h': '別的平台的開關定義；沒有人用之後隨安卓目錄一起移除',
    'runtime/src/crash_android_fatal.inc': '只給安卓；隨安卓目錄一起移除',
    'runtime/src/tdump_linux.c': '只給 Linux 宿主，蘋果建置不收；隨安卓目錄一起移除',
}
EXT = ('.c', '.h', '.m', '.mm', '.inc', '.S', '.cpp', '.hpp')
DIR = re.compile(r'^\s*#\s*(if|ifdef|ifndef|elif|else|endif)\b(.*)$', re.S)
FOREIGN_INC = re.compile(r'^\s*#\s*(?:include|import)\s+["<](?:[^">]*/)?(android|ohos|replay)/')
TOK = re.compile(r'\s+|/\*.*?\*/|&&|\|\||==|!=|<=|>=|<<|>>|[A-Za-z_]\w*|\d\w*|.', re.S)


def files():
    out = subprocess.run(['git', '-C', ROOT, 'ls-files', '-z', *SCOPE], capture_output=True, check=True).stdout.decode('utf-8')
    return [f for f in out.split('\0') if f.endswith(EXT) and not f.startswith(OUT) and '/third_party/' not in f and f not in KEEP
            and os.path.exists(os.path.join(ROOT, f))]


class Expr:
    """一個條件的部分求值。結果是 True / False / 字串（還留著的條件）。字串附帶最外層運算子，拼回去時才知道要不要加括號"""

    def __init__(self, text):
        self.t = [t for t in TOK.findall(text) if not t.isspace() and not t.startswith('/*')]
        self.i = 0

    def peek(self): return self.t[self.i] if self.i < len(self.t) else None

    def take(self):
        t = self.peek(); self.i += 1
        return t

    def value(self):
        v = self.lor()
        if self.peek() is not None: raise ValueError('條件沒讀完：' + ' '.join(self.t))
        return v

    def _join(self, sub, op, absorb):
        """absorb：|| 遇真即真，&& 遇假即假"""
        parts = [sub()]
        while self.peek() == op: self.take(); parts.append(sub())
        if any(p[0] is absorb for p in parts): return absorb, None
        rest = [p for p in parts if not isinstance(p[0], bool)]
        if not rest: return (not absorb), None
        if len(rest) == 1: return rest[0]
        # 化簡後內外層可能變成同一種運算子，不必再加括號；另一種要加
        return f' {op} '.join(s if o in (None, op) else f'({s})' for s, o in rest), op

    def lor(self): return self._join(self.land, '||', True)

    def land(self): return self._join(self.cmp, '&&', False)

    def cmp(self):
        """比較與算術整段當不透明：裡面出現已知平台名就拒絕，不猜"""
        v = self.unary()
        if self.peek() in (None, ')', '&&', '||'): return v
        if isinstance(v[0], bool): raise ValueError('平台名參與比較或算術：' + ' '.join(self.t))
        out, depth = [v[0]], 0
        while self.peek() is not None:
            p = self.peek()
            if depth == 0 and p in (')', '&&', '||'): break
            depth += (p == '(') - (p == ')')
            if p in KNOWN: raise ValueError('平台名參與比較或算術：' + ' '.join(self.t))
            out.append(self.take())
        return ' '.join(out), 'cmp'

    def unary(self):
        t = self.take()
        if t is None: raise ValueError('條件是空的')
        if t == '!':
            v, o = self.unary()
            if isinstance(v, bool): return (not v), None
            return ('!' + v if o is None else f'!({v})'), None
        if t == '(':
            v = self.lor()
            if self.take() != ')': raise ValueError('括號不成對')
            return v
        if t == 'defined':
            par = self.peek() == '('
            if par: self.take()
            n = self.take()
            if par and self.take() != ')': raise ValueError('defined 括號不成對')
            if n in TRUE: return True, None
            if n in FALSE: return False, None
            return f'defined({n})', None
        if t in TRUE: return True, None
        if t in FALSE: return False, None
        if re.match(r'[A-Za-z_]', t) and self.peek() == '(':   # __has_include(<…>) 之類，整段原樣
            s, depth = t, 0
            while self.peek() is not None:
                p = self.take(); s += p; depth += (p == '(') - (p == ')')
                if p in KNOWN: raise ValueError('平台名在函式式巨集裡：' + s)
                if depth == 0: break
            return s, None
        return t, None


def split_comment(rest):
    """條件文字與行尾 // 註解分開"""
    i = rest.find('//')
    return (rest, '') if i < 0 else (rest[:i], rest[i:])


def mentions(text): return any(re.search(r'\b%s\b' % k, text) for k in KNOWN)


def logical_lines(text):
    """→ [(原文, 是不是前處理條件)]。反斜線續行的指令併成一項；區塊註解裡的 # 不算指令"""
    raw, out, i, in_c = text.split('\n'), [], 0, False
    while i < len(raw):
        line = raw[i]; j = i
        if not in_c and re.match(r'^\s*#', line):
            while raw[j].rstrip('\r').endswith('\\') and j + 1 < len(raw): j += 1
        item = '\n'.join(raw[i:j + 1])
        out.append((item, not in_c and bool(DIR.match(item))))
        # 只為判斷「下一行還在不在區塊註解裡」：去掉字串與 // 之後再數
        s = re.sub(r'"(?:\\.|[^"\\\n])*"|\'(?:\\.|[^\'\\\n])*\'', '""', item)
        k = 0
        while k < len(s):
            if in_c:
                e = s.find('*/', k)
                if e < 0: break
                in_c, k = False, e + 2
            else:
                a, b = s.find('/*', k), s.find('//', k)
                if a < 0 or 0 <= b < a:
                    nl = s.find('\n', b) if b >= 0 else -1
                    if nl < 0: break
                    k = nl + 1
                else: in_c, k = True, a + 2
        i = j + 1
    return out


def evaluate(kind, rest):
    """→ (值, 行尾註解)。值 True / False / 新條件文字 / None（沒提到平台，原樣留）"""
    body, note = split_comment(rest)
    body = body.replace('\\\n', ' ').replace('\\\r\n', ' ')
    if not mentions(body): return None, note
    if kind in ('ifdef', 'ifndef'):
        v = body.strip().split()[0] in TRUE
        return (v if kind == 'ifdef' else not v), note
    return Expr(body).value()[0], note


def strip(text):
    """化簡整份檔案"""
    out, stack = [], []   # 堆疊項：dict(live 外層是否保留, done 已有一支恆真, opened 已輸出 #if, on 目前這支是否保留)
    def on(): return all(s['on'] for s in stack)
    for item, is_dir in logical_lines(text):
        if not is_dir:
            if on(): out.append(item)
            continue
        kind, rest = DIR.match(item).groups()
        if kind in ('if', 'ifdef', 'ifndef'):
            s = dict(outer=on(), done=False, opened=False, on=True); stack.append(s)
            if not s['outer']: s['on'] = False; s['done'] = True; continue
            v, note = evaluate(kind, rest)
            if v is True: s['done'] = True
            elif v is False: s['on'] = False
            else:
                s['opened'] = True
                out.append(item if v is None else f'#if {v}' + (f'   {note}' if note else ''))
            continue
        if not stack: raise ValueError(f'多出來的 #{kind}')
        s = stack[-1]
        if kind == 'endif':
            stack.pop()
            if s['outer'] and s['opened']: out.append(item)
            continue
        if not s['outer'] or s['done']: s['on'] = False; continue
        if kind == 'else':
            s['on'] = s['done'] = True
            if s['opened']: out.append(item)
            continue
        v, note = evaluate(kind, rest)   # elif
        if v is False: s['on'] = False; continue
        s['on'] = True
        tail = f'   {note}' if note else ''
        if v is True:
            s['done'] = True
            if s['opened']: out.append('#else' + tail)
        elif s['opened']: out.append(item if v is None else f'#elif {v}{tail}')
        else:
            s['opened'] = True
            out.append(f'#if {v}{tail}' if v is not None else re.sub(r'#(\s*)elif', r'#\1if', item, count=1))
    if stack: raise ValueError('少了 #endif')
    return '\n'.join(out)


def read(f):
    with open(os.path.join(ROOT, f), encoding='utf-8', newline='') as h: return h.read()


def problems(f, text):
    bad = []
    for n, line in enumerate(text.split('\n'), 1):
        if FOREIGN_INC.match(line): bad.append((n, 'include 了別的平台的目錄', line))
    n = 1
    for item, is_dir in logical_lines(text):
        if is_dir:
            kind, rest = DIR.match(item).groups()
            if kind not in ('else', 'endif') and mentions(split_comment(rest)[0]): bad.append((n, '平台條件', item.split('\n')[0]))
        n += item.count('\n') + 1
    return sorted(bad)


def main(a):
    if not a or a[0] not in ('check', 'strip', 'files'): print(__doc__, file=sys.stderr); return 2
    fs = a[1:] or files()
    if a[0] == 'files': print('\n'.join(fs)); return 0
    if a[0] == 'check':
        red = 0
        for f in fs:
            for n, why, line in problems(f, read(f)): red += 1; print(f'【紅】{f}:{n}：{why}：{line.strip()[:120]}')
        print(f'apple_only：{len(fs)} 個檔，{red} 處'); return 1 if red else 0
    changed = rc = 0
    for f in fs:
        old = read(f)
        try: new = strip(old)
        except ValueError as e: print(f'【紅】{f}：{e}（沒改）', file=sys.stderr); rc = 1; continue
        if new != old:
            changed += 1
            with open(os.path.join(ROOT, f), 'w', encoding='utf-8', newline='') as h: h.write(new)
            print(f'{f}\t{old.count(chr(10)) - new.count(chr(10))}')
    print(f'apple_only：改了 {changed} 個檔'); return rc


if __name__ == '__main__':
    sys.stdout.reconfigure(encoding='utf-8'); sys.stderr.reconfigure(encoding='utf-8')
    sys.exit(main(sys.argv[1:]))
