#!/bin/bash
# 门禁覆盖：services/S2A.Services/SaveTransfer*.cs tests/save_transfer/
# 存档从电脑推进来、还没起过局就导出：报 save_user 并说清「先进一次游戏」，不留半个备份、不动存档。造的存档根，不要私有数据
set -euo pipefail
cd "$(dirname "$0")/.."
[ "$(uname -s)" = Darwin ] || { echo "环境未就绪：存档目录原语只有苹果实现，要在 Mac 上跑"; exit 75; }
dotnet="${DOTNET:-$HOME/.dotnet/dotnet}"
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
"$dotnet" build tests/save_transfer/SaveTransferTest.csproj -c Release --nologo -v q --artifacts-path "$T/artifacts" -p:GeneratePackageOnBuild=false >/dev/null
B="$T/artifacts/bin/SaveTransferTest/release"
"$dotnet" "$B/SaveTransferTest.dll" --export-unstarted
