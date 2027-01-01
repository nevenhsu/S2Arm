"""直連 Metal 後端的原文：nvn_mtl.m，連同從它拆出去的各 .inc 展回原位。按文字找東西、或按內容算雜湊的工具用這份，不要只讀 nvn_mtl.m。

拆出去的 .inc 第二、三行有 MARK；別的 .inc（本來就獨立的）不展開，維持拆檔前各工具看到的範圍。行號是展開後的，不是檔案裡的。
"""
import re
from pathlib import Path

MAIN = 'graphics/nvn/gfx/nvn/nvn_mtl.m'
MARK = '//   Part of nvn_mtl.m (one translation unit: its file-level state is shared)\n'


def join(text, read):
    """text 裡每行 #include "x.inc" 換成 x.inc 的正文。read(檔名) 回全文，沒有這個檔回 None（保留原行）。"""
    def sub(m):
        body = read(m.group(1))
        return body.split(MARK, 1)[1] if body and MARK in body else m.group(0)
    return re.sub(r'(?m)^#include "(\w+\.inc)"[^\n]*\n', sub, text)


def load(root):
    main = Path(root) / MAIN
    def read(name):
        p = main.parent / name
        return p.read_text(encoding='utf-8') if p.is_file() else None
    return join(main.read_text(encoding='utf-8'), read)
