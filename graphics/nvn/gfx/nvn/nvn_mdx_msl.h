// 间接绘制参数的 GPU 拷贝核 mdx_mask（nvn_mtl.m mdx_emit_q 派发；单测 graphics/nvn/tests/t_nvn_icl.m 直接跑它）。
//   拷贝：带间接计数的多重绘制，计数以外的记录拷成 0（mdx_run）；普通间接绘制（cnt 为空）照拷。
//   夹紧（#2320，st 非空时）：索引数不超过索引缓冲所在存储剩下的长度减起始索引（lim，0 = 不限）；一笔超过 2^28 个顶点（索引数 × 实例数）画成空。
//   每夹一笔 st[0] 加一、st[1 + 序号 % 64] 记任务号（宿主 icl_report 点名）
#pragma once
static const char k_mdx_msl[] =
"#include <metal_stdlib>\nusing namespace metal;\n"
"struct mjob { device const uint *rec; device const uint *cnt; device uint *out; device atomic_uint *st; uint i, words, id, pad; ulong lim; };\n"   // draw i's record (words long), its multi-draw's count (null: a plain indirect draw), the copy (null: padding); st / id / lim: the clamp (icl_*)
"kernel void mdx_mask(device const mjob *j [[buffer(0)]], uint t [[thread_position_in_grid]]) {\n"
"  mjob m = j[t]; if (!m.out) return; bool live = !m.cnt || m.i < *m.cnt;\n"
"  for (uint k = 0; k < m.words; k++) m.out[k] = live ? m.rec[k] : 0u;\n"
"  if (!live || !m.st) return; uint c = m.out[0], n = m.out[1]; bool bad = false;\n"
"  if (m.words == 5 && m.lim) { ulong f = m.out[2]; ulong room = f < m.lim ? m.lim - f : 0ul; if ((ulong)c > room) { c = (uint)room; bad = true; } }\n"   // indices past the index buffer's storage
"  if ((ulong)c * (ulong)n > (1ul << 28)) { c = 0u; bad = true; }\n"   // more than 2^28 vertices in one draw: arguments no game draws (seconds of GPU time); drawn as nothing
"  if (!bad) return; m.out[0] = c; uint k = atomic_fetch_add_explicit(&m.st[0], 1u, memory_order_relaxed);\n"
"  atomic_store_explicit(&m.st[1 + (k & 63u)], m.id, memory_order_relaxed); }\n";

// 间接计数多重绘制由 GPU 编进间接命令缓冲（nvn_mtl.m icbx_emit 派发，一段一次；思路来自 nxnative，MIT）：只有没过计数的绘制才成为命令，
//   提交线程只记一条执行。mdx_mask 那条路逐笔记间接绘制，过了计数的也要记、也要 GPU 走一遍。
//   线程 0 写执行范围 {起点, 条数}；每条命令的夹紧同 mdx_mask（索引不越过索引缓冲的存储；一笔超过 2^28 个顶点画成空，st 非空时计数）
//   与 mdx_mask 分两份源码：这支编不过只是不走这条路，遮罩照旧
static const char k_icbx_msl[] =
"#include <metal_stdlib>\nusing namespace metal;\n"
"struct xjob { command_buffer icb; device const uchar *rec; device const uint *cnt; device uint *range; device atomic_uint *st; ulong ib, lim, stride; uint loc, max_n, prim, itype, id, pad; };\n"   // itype 1 / 2: 16 / 32-bit indices at ib, lim of them; 0: not indexed
"kernel void icbx_encode(device const xjob *j [[buffer(0)]], uint t [[thread_position_in_grid]]) {\n"
"  xjob m = *j; uint live = min(*m.cnt, m.max_n);\n"
"  if (t == 0) { m.range[0] = m.loc; m.range[1] = live; }\n"
"  if (t >= live) return;\n"
"  render_command cmd(m.icb, m.loc + t);\n"
"  device const uint *r = (device const uint *)(m.rec + (ulong)t * m.stride);\n"
"  uint c = r[0], n = r[1], f = r[2]; bool bad = false;\n"
"  if (m.itype) { ulong room = (ulong)f < m.lim ? m.lim - f : 0ul; if ((ulong)c > room) { c = (uint)room; bad = true; } }\n"
"  if ((ulong)c * (ulong)n > (1ul << 28)) { c = 0u; bad = true; }\n"
"  if (bad && m.st) { uint k = atomic_fetch_add_explicit(&m.st[0], 1u, memory_order_relaxed); atomic_store_explicit(&m.st[1 + (k & 63u)], m.id, memory_order_relaxed); }\n"
"  if (!c || !n) { cmd.reset(); return; }\n"
"  primitive_type p = m.prim == 0 ? primitive_type::point : m.prim == 1 ? primitive_type::line : m.prim == 3 ? primitive_type::line_strip : m.prim == 5 ? primitive_type::triangle_strip : primitive_type::triangle;\n"
"  if (!m.itype) cmd.draw_primitives(p, f, c, n, r[3]);\n"
"  else if (m.itype == 1) cmd.draw_indexed_primitives(p, c, (device const ushort *)(m.ib + 2ul * f), n, (int)r[3], r[4]);\n"
"  else cmd.draw_indexed_primitives(p, c, (device const uint *)(m.ib + 4ul * f), n, (int)r[3], r[4]); }\n";
