#!/bin/bash
# 门禁覆盖：services/S2A.Services/SaveTransfer*.cs tests/save_transfer/
# #3245：数据根里存档以外的缓存 / 日志不进存档的数量 / 大小上限（导出不再被它拦），上限对存档范围照旧。造的存档根，不要私有数据
set -euo pipefail
cd "$(dirname "$0")/.."
[ "$(uname -s)" = Darwin ] || { echo "环境未就绪：存档目录原语只有苹果实现，要在 Mac 上跑"; exit 75; }
dotnet="${DOTNET:-$HOME/.dotnet/dotnet}"
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
"$dotnet" build tests/save_transfer/SaveTransferTest.csproj -c Release --nologo -v q --artifacts-path "$T/artifacts" -p:GeneratePackageOnBuild=false >/dev/null
B="$T/artifacts/bin/SaveTransferTest/release"
"$dotnet" "$B/SaveTransferTest.dll" --cache-scope
