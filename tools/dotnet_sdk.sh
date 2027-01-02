#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# 釘版 .NET SDK：bash tools/dotnet_sdk.sh → 最後一行印出 dotnet 路徑。
# 給了 S2A_ANDROID_DOTNET 就用它（變數名是歷史名稱，啟動器發版還在設），版本必須等於釘版；沒給就按 SHA-512 引導到建置快取（S2A_BUILD_CACHE，缺省 ~/.cache/s2arm-build）。
# 使用方：launchers/linux 的發版建置、graphics/tools/direct/vklib/dsh_vklib.py。不支援 Windows 宿主（用本機 dotnet）。
set -euo pipefail
sdk_version=10.0.403   # compat/tree/global.json
if [ -n "${S2A_ANDROID_DOTNET:-}" ]; then
    [ -x "$S2A_ANDROID_DOTNET" ] || { echo "【红】S2A_ANDROID_DOTNET is not executable: $S2A_ANDROID_DOTNET" >&2; exit 1; }
    actual=$("$S2A_ANDROID_DOTNET" --version 2>/dev/null || true)
    [ "$actual" = "$sdk_version" ] || { echo "【红】S2A_ANDROID_DOTNET 是 ${actual}，要求固定 ${sdk_version}；unset 可自动引导" >&2; exit 1; }
    echo "$S2A_ANDROID_DOTNET"; exit 0
fi
# Pinned SDK tarball per host RID; SHA-512 from Microsoft release metadata (builds.dotnet.microsoft.com).
case "$(uname -s)-$(uname -m)" in
Linux-x86_64) rid=linux-x64
    sha=b7b3d8461cf98b07d2552ce9199702fa3ad010ac2671a5f8cd5136f7534e50f6855ba7bbb02b11494563f1d04156276a31cda1103b900e5eecd0d9473dc7b9c5 ;;
Darwin-arm64) rid=osx-arm64
    sha=5893c66b48ea3674c7da18501059d606e96f3672fabe4d5e41762e692c7c83df3ee0b2b9dc5a0786191da2dc413d7335158101c14c935ab217f31ac2529770f3 ;;
*) echo "【红】.NET SDK 引导不支持宿主 $(uname -s)-$(uname -m)（可用 S2A_ANDROID_DOTNET 指定已有 $sdk_version SDK）" >&2; exit 1 ;;
esac
root=${S2A_BUILD_CACHE:-$HOME/.cache/s2arm-build}/dotnet/$sdk_version
if [ ! -x "$root/dotnet" ]; then
    mkdir -p "$root.tmp"
    curl -sSfL --connect-timeout 30 --speed-limit 1 --speed-time 60 --retry 3 --retry-all-errors -o "$root.tgz" \
        "https://builds.dotnet.microsoft.com/dotnet/Sdk/$sdk_version/dotnet-sdk-$sdk_version-$rid.tar.gz"
    if command -v sha512sum >/dev/null 2>&1; then got=$(sha512sum "$root.tgz"); else got=$(shasum -a 512 "$root.tgz"); fi
    [ "${got%% *}" = "$sha" ] || { echo "【红】.NET SDK 下载包 sha512 不符：$root.tgz" >&2; exit 1; }
    tar -xzf "$root.tgz" -C "$root.tmp" && rm "$root.tgz" && mv "$root.tmp" "$root"
fi
echo "$root/dotnet"
