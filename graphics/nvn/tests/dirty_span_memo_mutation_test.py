#!/usr/bin/env python3
"""取范围索引（#1133）的点变异：每个变异体在 build/ 下的临时副本里各编一份，对应的单测必须红在指定的断言上；源码树不动。

  find_span 的有序索引（nvn_dirty.c）→ t_dirty_span_index.c（直接包含变异副本，只编这一个文件）

放不进来的（宿主上无法确定性触发，或去掉后答案不变）：
  - 写者开工处那道 release 栅栏（table_write_begin 里的 atomic_thread_fence）与读者复查前的 acquire 栅栏（find_span 里）：只约束弱序机器上的可见顺序，
    去掉它们，x86 宿主上答案不变；由 t_dirty_span_index.c 的并发用例（每次登记 / 注销都把永远在的条目整体挪一位）做压力，不在这里声称能杀。
  - 索引条目的 relaxed 原子读写改成普通读写：宿主上结果不变（TSan 才看得出），不在这里声称能杀。

「红在哪条断言」的判法：期望可以给几条同义断言（元组），任一条出现就算拦在了对的性质上；同一条性质在用例里往往不止一处断言
（例如「装不下就不算命中」有越过池尾、池间空隙两处），不把「必须是哪一条」钉死，用例加项、挪位置时才不会误红。
变异体若在红行之后崩溃，红行要已经刷出到管道里才看得到（t_dirty_span_index.c 的红行写 stderr，不缓冲）；判红在别处时，
报错会带上进程怎么结束的（退出码 / 被哪个信号杀）和最先的几条红行，不只是输出末尾。

用法：python3 dirty_span_memo_mutation_test.py
"""
import os
import re
import subprocess
import sys
from pathlib import Path
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); from mut_red import red_exit   # noqa: E402

CRASH = object()   # 期望表里的特殊项：进程被信号杀掉也算拦住（只给会越界写的变异体用）

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / 'tools'))
import cc_cache  # noqa: E402  同一局各变异测试共享不变源的目标文件（tools/cc_cache.py，S2A_CC_CACHE_DIR）
OUT = ROOT / 'build/span-memo-mutations'
OUT.mkdir(parents=True, exist_ok=True)
CC = os.environ.get('CC', 'cc')

DIRTY = 'graphics/nvn/gfx/nvn/nvn_dirty.c'

# ---------- find_span 有序索引（nvn_dirty.c）：(名字, [(旧, 新) …], 期望单测里出现的断言文字) ----------
HIT_GUARD = 'if (!(epoch & 1) && !atomic_load_explicit(&g_span_off, memory_order_relaxed)) {   // 奇数 = 有写者正在改表（含索引）：不信索引'
VALIDATE = 'if (atomic_load_explicit(&g_table_epoch, memory_order_relaxed) == epoch) {   // 整个查询期间表没变：答案（含「没有」）与线性扫在这张表上的逐位相同'
LEN_GUARD = 'if (len && a + len >= a) {'
SM_ROW = 'atomic_store_explicit(&g_span_n, n - 1, memory_order_release);\n    span_sm_build(0, n - 1);'
# 用注销函数结尾作锚，允许注销后还有共享页状态维护。
REMOVE_TAIL = '    pthread_mutex_unlock(&g_slot_mu);\n    collect_alias();\n}\nint nvn_dirty_tracked('
REMOVE_END_EDIT = ('    table_write_end();\n' + REMOVE_TAIL, REMOVE_TAIL)
INDEX_BAD = '索引与槽位表对不上'
WRONG_ANSWER = '答案与线性扫不一致'
dirty_mutations = [
    # 写入是求交，不是包含。接壤、嵌套和复查之前表变动都要覆盖。
    ('写入止点当作命中', [('if (span_base(r) >= e) { hi = mid; continue; }',
                        'if (span_base(r) > e) { hi = mid; continue; }')], '交集逐项核对'),
    ('写前漏查左子树', [('if (lo < mid && atomic_load_explicit(&span_at((lo + mid) >> 1)->sm, memory_order_relaxed) > a)',
                     'if (0)')], '交集逐项核对'),
    ('写入空档不复查代际', [('if (slot == SPAN_NONE && atomic_load(&g_table_epoch) == epoch) {',
                        'if (slot == SPAN_NONE) {')], '不把空档结果交给下一次写入'),
    # 读者：复查与退路
    ('查询时不复查代际', [(VALIDATE, 'if (1) {   // 变异：不复查')], '不能返回已注销的范围'),
    ('奇数代际也信索引', [(HIT_GUARD, 'if (!atomic_load_explicit(&g_span_off, memory_order_relaxed)) {')], '奇数代际：不用索引'),
    ('索引停用被无视', [(HIT_GUARD, 'if (!(epoch & 1)) {')], '停用之后一律线性扫，不再用索引'),
    ('零长度也走索引', [(LEN_GUARD, 'if (a + len >= a) {')], '零长度与回绕走线性扫'),
    ('地址回绕也走索引', [(LEN_GUARD, 'if (len) {')], '零长度与回绕走线性扫'),
    # 读者：树的查询
    ('剪枝差一（sm == 末尾也剪）', [('if (atomic_load_explicit(&e->sm, memory_order_relaxed) < endq) break;', 'if (atomic_load_explicit(&e->sm, memory_order_relaxed) <= endq) break;')],
     '刚好装满：起点 = 范围起点、末尾 = 范围末尾'),
    ('起点比较差一（起点 == a 也排除）', [('if (span_base(e) > a) { hi = mid; continue; }', 'if (span_base(e) >= a) { hi = mid; continue; }')],
     '刚好装满：起点 = 范围起点、末尾 = 范围末尾'),
    ('起点在 a 之后还当候选', [('if (span_base(e) > a) { hi = mid; continue; }', 'if (span_base(e) > a) { hi = mid; }')],
     '起点在范围前一字节：不算在内'),
    ('装得下判断差一（end == 末尾也算装不下）', [('if (span_end(e) >= endq) {', 'if (span_end(e) > endq) {')],
     '刚好装满：起点 = 范围起点、末尾 = 范围末尾'),
    ('取先找到的而不是槽号最小的', [('const uint32_t s = span_slot(e); if (s < best) best = s; }', 'const uint32_t s = span_slot(e); if (best == SPAN_NONE) best = s; }')],
     '槽号小的优先'),
    ('右子树不看', [('if (mid + 1 < hi) { slo[sp] = mid + 1; shi[sp++] = hi; }', '')], WRONG_ANSWER),
    ('左子树不看', [('hi = mid;   // 左子树的起点都 ≤ 根的起点 ≤ a，继续往左', 'lo = hi;   // 变异：不看左子树')], WRONG_ANSWER),
    # 写者：索引的增删
    ('登记不入索引', [('    span_insert(base, end, (uint32_t)slot);\n', '')], (INDEX_BAD, WRONG_ANSWER)),
    ('注销不出索引', [('        span_remove(r->base, (uint32_t)slot);\n', '')], INDEX_BAD),
    ('排序不看槽号（同起点的顺序乱）', [('if (eb < base || (eb == base && span_slot(e) < slot)) lo = mid + 1; else hi = mid;', 'if (eb < base) lo = mid + 1; else hi = mid;')], INDEX_BAD),
    ('插入位置总在末尾', [('const int p = span_lower(base, slot, n);\n    for (int i = n; i > p; i--)', 'const int p = n;\n    for (int i = n; i > p; i--)')], INDEX_BAD),
    ('挪条目时漏拷槽号', [('    atomic_store_explicit(&to->slot, span_slot(from), memory_order_relaxed);\n', '')], INDEX_BAD),
    ('sm 不含子树的最大 end', [('    if (l > m) m = l;\n    if (r > m) m = r;\n', '')], INDEX_BAD),
    ('登记后不重算 sm', [('atomic_store_explicit(&g_span_n, n + 1, memory_order_release);\n    span_sm_build(0, n + 1);', 'atomic_store_explicit(&g_span_n, n + 1, memory_order_release);')], INDEX_BAD),
    ('注销后不重算 sm', [(SM_ROW, 'atomic_store_explicit(&g_span_n, n - 1, memory_order_release);')], INDEX_BAD),
    ('注销时按错位置找条目（索引悄悄停用）', [('p = span_lower(base, slot, n);\n    if (p >= n ||', 'p = 0;\n    if (p >= n ||')], '索引意外停用'),
    # 上限、分配失败、重置会话
    # 去掉上限判断后第 SPAN_IDX_MAX + 1 条写到块数组外面（未定义行为）：Linux 上通常还能走到断言，macOS 上当场被 SIGSEGV 杀掉——两种都是被拦住
    ('上限不判', [('    if (n >= SPAN_IDX_MAX) { span_off("现存范围超过索引上限"); return; }\n', '')], ('超过上限：索引停用', CRASH)),
    ('分配失败只返回、不停用索引', [('if (!nb) { span_off("内存分配失败"); return; }', 'if (!nb) return;')], '分配失败：索引停用'),
    ('重置会话不清索引', [('    span_reset();\n    for (int b = 0; b < NBLK; b++) {', '    for (int b = 0; b < NBLK; b++) {')], '重置会话之后索引是空的'),
    ('重置会话不恢复停用', [('atomic_store(&g_span_n, 0); atomic_store(&g_span_off, 0);', 'atomic_store(&g_span_n, 0);')], '重置会话：索引恢复、清空'),
    # 写者纪律：开工 / 收工的代际括号
    ('登记收工不加代际', [('span_insert(base, end, (uint32_t)slot);\n    if (r->aliases) log_inval_end();\n    table_write_end();', 'span_insert(base, end, (uint32_t)slot);\n    if (r->aliases) log_inval_end();')], '写者「登记」收工后代际'),
    ('注销收工不加代际', [REMOVE_END_EDIT], '写者「注销」收工后代际'),
    ('重置会话收工不加代际', [('    log_inval_end();\n    table_write_end();\n    pthread_mutex_unlock(&g_slot_mu);\n    unmap_alias(list);\n}\n// Wait for this page to leave BUSY.', '    log_inval_end();\n    pthread_mutex_unlock(&g_slot_mu);\n    unmap_alias(list);\n}\n// Wait for this page to leave BUSY.')], '写者「重置会话」收工后代际'),
    ('原地换底收工不加代际',
     [('    table_write_end();\n    pthread_mutex_unlock(&g_slot_mu);\n    collect_alias();\n    return 1;\n}\nuint64_t nvn_dirty_mapping_generation',
       '    pthread_mutex_unlock(&g_slot_mu);\n    collect_alias();\n    return 1;\n}\nuint64_t nvn_dirty_mapping_generation')], '写者「原地换底」收工后代际'),
    ('登记完全不动代际', [('table_write_begin();\n    int n = atomic_load(&g_nr);\n    int slot = -1;', 'int n = atomic_load(&g_nr);\n    int slot = -1;'),
                          ('span_insert(base, end, (uint32_t)slot);\n    if (r->aliases) log_inval_end();\n    table_write_end();', 'span_insert(base, end, (uint32_t)slot);\n    if (r->aliases) log_inval_end();')],
     '写者「登记」收工后代际'),
    ('注销完全不动代际', [('table_write_begin();\n    if (r) {\n        n = atomic_load(&g_nr);', 'if (r) {\n        n = atomic_load(&g_nr);'),
                          REMOVE_END_EDIT],
     '写者「注销」收工后代际'),
]

def mutate(source, edits, name):
    for old, new in edits:
        if source.count(old) != 1:
            raise SystemExit('%s：变异锚点不唯一或不存在（%d 处）：%r' % (name, source.count(old), old[:70]))
        source = source.replace(old, new)
    return source


def run_dirty(name, code):
    src = OUT / ('dirty_%s.c' % name)
    src.write_text(code, encoding='utf-8')
    exe = OUT / ('dirty_%s' % name)
    flags = compile_flags if name == 'positive' else [*compile_flags, '-w']   # 变异副本必然带「没用到」类告警（删了调用点），只有正对照的告警有意义
    cc_cache.run([CC, *flags, '-I' + str(ROOT / 'runtime/include'), '-I' + str(ROOT / 'graphics/nvn/gfx/nvn'), '-pthread',
                    '-DNVN_DIRTY_SPAN_SOURCE="%s"' % src, '-o', str(exe), str(ROOT / 'graphics/nvn/tests/t_dirty_span_index.c')],
                   check=True, cwd=ROOT)
    return subprocess.run([str(exe)], capture_output=True, text=True, cwd=ROOT, timeout=300)


def expect_red(name, r, want):
    out = r.stdout + r.stderr
    wants = (want,) if isinstance(want, str) else tuple(want)
    if r.returncode == 0:
        raise SystemExit(name + '：变异体居然通过了（单测没拦住）')
    seen = next((w for w in wants if w is not CRASH and w in out), None)
    if seen is None and CRASH in wants and r.returncode < 0:   # 只对标了 CRASH 的变异体：越界写被信号杀掉也算拦住
        seen = '被信号 %d 杀掉（越界写）' % -r.returncode
    if seen is None:
        ended = '被信号 %d 杀掉' % -r.returncode if r.returncode < 0 else '退出码 %d' % r.returncode
        reds = [l for l in out.splitlines() if '【红】' in l or l.startswith('FAIL')]
        raise SystemExit('%s：红在别处（进程%s，输出里共 %d 条红行），期望断言含 %s\n  最先的几条红行：\n%s\n  输出末尾：\n%s'
                         % (name, ended, len(reds), ' 或 '.join(repr(w) for w in wants),
                            '\n'.join('    ' + l for l in reds[:6]) or '    （没有）', out[-800:]))
    print('  %s：已拦住（红在「%s」）' % (name, seen), flush=True)


def main():
    done = 0
    dirty_src = (ROOT / DIRTY).read_text(encoding='utf-8')
    pos = run_dirty('positive', dirty_src)
    if pos.returncode:
        red_exit('find_span 索引：正对照没过', pos)
    print('find_span 索引 正对照：', pos.stdout.strip().splitlines()[-1], flush=True)
    print('【负对照开始】', flush=True)
    try:
        for i, (name, edits, want) in enumerate(dirty_mutations):
            expect_red(name, run_dirty('m%d' % i, mutate(dirty_src, edits, name)), want)
            done += 1
    finally:
        print('【负对照结束】', flush=True)
    print('PASS: 取范围索引共 %d 个变异体全部被单测拦住' % done)


main()
