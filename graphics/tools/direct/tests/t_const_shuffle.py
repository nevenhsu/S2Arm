#!/usr/bin/env python3
# 子组洗牌 / 广播的字面量折叠（S2A.Dsh DshCompiler.ConstSubgroupShuffle，经 dsh_cmp --fn const_subgroup_shuffle 调）。
#   值是编译期标量字面量、通道号没有副作用 → 整个调用换成字面量（负数加括号）；其余原样。期望按规则手推（不跑被测实现）。
# 用法：python3 t_const_shuffle.py（只要 .NET，任何宿主；tests/const_shuffle_test.sh）
import os, sys
HERE = os.path.dirname(os.path.abspath(__file__)); sys.path.insert(0, HERE); import dshfn

CASES = [   # (名, 原文, 期望；None = 不改)
    ("uint 字面量", "uint a = spvSubgroupShuffle(2u, gl_SubgroupInvocationID ^ 1u);", "uint a = 2u;"),
    ("整数 2 按浮点位读", "float a = spvSubgroupShuffle(2.8025969286496341418474591665798e-45, b);", "float a = 2.8025969286496341418474591665798e-45;"),
    ("浮点 0", "x = spvSubgroupShuffleXor(0.0, 1u) + y;", "x = 0.0 + y;"),
    ("负数加括号", "x = y -spvSubgroupBroadcast(-1.0, 3u);", "x = y -(-1.0);"),
    ("带括号的负整数", "x = spvSubgroupShuffleUp((-1), n);", "x = (-1);"),
    ("BroadcastFirst 一个参数", "x = spvSubgroupBroadcastFirst(1u);", "x = 1u;"),
    ("通道号里有纯转换", "x = spvSubgroupShuffle(1, as_type<uint>(int(f) + (a, b)));", "x = 1;"),
    ("同一行两处", "x = spvSubgroupShuffle(0u, a) + spvSubgroupShuffle(v, b) + spvSubgroupShuffle(1u, c);", "x = 0u + spvSubgroupShuffle(v, b) + 1u;"),
    ("值不是字面量", "x = spvSubgroupShuffle(v + 1u, a);", None),
    ("值是向量", "x = spvSubgroupShuffle(uint2(0u), a);", None),
    ("通道号有赋值", "x = spvSubgroupShuffle(1u, i = 2u);", None),
    ("通道号有自增", "x = spvSubgroupShuffle(1u, i++);", None),
    ("通道号调不认识的函数", "x = spvSubgroupShuffle(1u, next(i));", None),
    ("比较不算赋值", "x = spvSubgroupShuffle(1u, uint(a == b) + uint(a <= b));", "x = 1u;"),
    ("Metal 自己的函数不动", "x = simd_shuffle(1u, a);", None),
    ("定义不动", "inline T spvSubgroupShuffle(T value, ushort lane)", None),
    ("括号不配对", "x = spvSubgroupShuffle(1u, (a;", None),
    ("没有子组", "x = 1u;", None),
]
bad = 0
res = dshfn.batch([("const_subgroup_shuffle", [c[1]]) for c in CASES])
for (name, src, want), r in zip(CASES, res):
    want = src if want is None else want
    ok = r.get("ok") == want; bad += not ok
    print(("  过 " if ok else "  ✗ ") + name + ("" if ok else f"：得到 {r!r}，期望 {want!r}"))
print(("✓" if not bad else "✗") + f" t_const_shuffle：{len(CASES)} 项，失败 {bad}")
sys.exit(1 if bad else 0)
