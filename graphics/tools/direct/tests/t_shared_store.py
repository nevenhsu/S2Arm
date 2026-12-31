#!/usr/bin/env python3
# Byte / half-word stores into shared memory as one Metal store (S2A.Dsh DshCompiler.SharedByteStores, through dsh_cmp --fn shared_byte_stores).
#   Expected text is written by hand. Usage: python3 t_shared_store.py (only .NET; tests/shared_store_test.sh)
import os, sys
HERE = os.path.dirname(os.path.abspath(__file__)); sys.path.insert(0, HERE); import dshfn

LOOP = '''
    uint _42 = uint(int(uint(_37) >> uint(2)));
    bool _50;
    do
    {
        uint _93;
        do
        {
            _93 = _88;
        } while (!atomic_compare_exchange_weak_explicit((threadgroup atomic_uint*)&_18[int(_42)], &_93, 1u, memory_order_relaxed, memory_order_relaxed) && _93 == _88);
    } while (_50);
}'''
def helper(bits, body=LOOP, space="threadgroup", n=64, fid=0, kind="int"):
    return (f"\nstatic inline __attribute__((always_inline))\nvoid dmsh_shared_store{bits}_{fid}(thread const {kind}& _37, thread const {kind}& _38, "
            f"{space} spvUnsafeArray<uint, {n}>& _18)\n{{{body}\n")
B8 = "\n    ((%s uchar*)&_18[0])[uint(_37)] = uchar(uint(_38));\n}"
B16 = "\n    typedef ushort __attribute__((may_alias)) s2a_half;\n    ((%s s2a_half*)&_18[0])[uint(_37) >> 1u] = ushort(uint(_38));\n}"
REST = "\nkernel void main0()\n{\n    dmsh_shared_store8_0(a, b, mem);\n}\n"
odd = helper(8).replace("thread const int& _38", "int _38")
CASES = [   # (name, source, expected; None = unchanged)
    ("byte", helper(8) + REST, helper(8, B8 % "threadgroup") + REST),
    ("half-word", helper(16, fid=3) + REST, helper(16, B16 % "threadgroup", fid=3) + REST),
    ("both, unsigned arguments", helper(8, kind="uint") + helper(16, fid=1) + REST, helper(8, B8 % "threadgroup", kind="uint") + helper(16, B16 % "threadgroup", fid=1) + REST),
    ("array moved to device memory", helper(8, space="device", n=9984) + REST, helper(8, B8 % "device", space="device", n=9984) + REST),
    ("no helper", REST.replace("dmsh_", ""), None),
    ("unknown parameters stay as they are", odd + REST, None),
    ("unterminated body stays as it is", helper(8)[:-3], None),
]
bad = 0
for (name, src, want), r in zip(CASES, dshfn.batch([("shared_byte_stores", [c[1]]) for c in CASES])):
    want = src if want is None else want
    ok = r.get("ok") == want; bad += not ok
    print(("  过 " if ok else "  ✗ ") + name + ("" if ok else f"：得到 {r!r}，期望 {want!r}"))
print(("✓" if not bad else "✗") + f" t_shared_store：{len(CASES)} 项，失败 {bad}")
sys.exit(1 if bad else 0)
