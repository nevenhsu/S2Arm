#!/usr/bin/env bash
# vp9audit：宿主侧 VP9 可表示性审计（测量工具，不进产品）。解一段 IVF（编码器默认参数生成、
# 无游戏资源），按 McVp9Backend+真压缩头 的同款判门把每帧重打包、送进第二个 libvpx 解码器，
# 逐像素比对原解码输出；不可表示的帧归桶并按 Vp9NativePath.Fallback 语义终结本段到下一关键帧。
# 用法：build.sh [out]   → 产出 <out>/vp9audit（缺省 build/vp9audit）；钉住版
# libvpx 源码包缓存里没有就自动取（tools/fetch_source.sh，版本与 sha256 同 services/vpx/build.sh）。
set -euo pipefail
repo_dir=$(cd "$(dirname "$0")/../.." && pwd -P)
out=${1:-$repo_dir/build/vp9audit}
line=$(grep -m1 -E '^VER=[0-9.]+; SHA=[0-9a-f]{64}$' "$repo_dir/services/vpx/build.sh") || { echo 'services/vpx/build.sh no VER/SHA'; exit 1; }
eval "$line"
. "$repo_dir/tools/fetch_source.sh"   # 缓存命中不联网
src_tar=$(s2a_source_fetch "libvpx-$VER.tar.gz" "https://github.com/webmproject/libvpx/archive/refs/tags/v$VER.tar.gz" "$SHA") || { echo "取不到钉住版 libvpx 源码包"; exit 1; }
work=$(mktemp -d); trap 'rm -rf "$work"' EXIT
mkdir -p "$work/src" "$work/obj" "$out"
tar xzf "$src_tar" -C "$work/src"
mv "$work/src"/libvpx-* "$work/src/libvpx"
host_target=$(cc -dumpmachine | sed -E 's/^(aarch64|arm64)-apple-darwin.*/arm64-darwin23-gcc/;s/^x86_64-apple-darwin.*/x86_64-darwin23-gcc/')
host_target=${host_target:-generic-gnu}
(cd "$work/obj" && CC=cc "$work/src/libvpx/configure" --target="$host_target" \
  --disable-vp8-encoder --disable-vp9-encoder --enable-vp8-decoder --enable-vp9-decoder \
  --disable-examples --disable-tools --disable-docs --disable-unit-tests --disable-webm-io \
  --disable-libyuv --enable-static --disable-shared > configure.log 2>&1 && make -j"$(sysctl -n hw.ncpu)" > make.log 2>&1) \
  || { echo "libvpx host build failed — 看 $work/obj/*.log"; exit 1; }
cc -std=c11 -O2 -I"$work/src/libvpx" -I"$work/obj" -o "$out/vp9audit" \
  "$repo_dir/tests/vp9audit/vp9audit.c" "$repo_dir/tests/vp9_native_frame/hdr.c" \
  "$work/obj/libvpx.a" -lm
echo "$out/vp9audit"
