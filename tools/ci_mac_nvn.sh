#!/usr/bin/env bash
# ci_mac_nvn.sh <分片> <分片數>：跑用到生產 nvn_mtl.m 的單測（runtime/tests/mk 裡登記的），每支一行結果，逐支留日誌。
# 結果寫 build/ci-nvn/result-<分片>.tsv（名字 TAB ok|紅 TAB 秒）。紅是否算退步由 tests/nvn_mac_baseline.tsv 判：基準就紅的不擋，新紅才退 1。
set -u
shard=$1 total=$2 out=build/ci-nvn base=tests/nvn_mac_baseline.tsv
mkdir -p "$out"; res=$out/result-$shard.tsv; : > "$res"
mapfile -t all < <(grep -lE 'nvn_mtl|NVN_TEST_LIB|NVN_MTL_VIEW_LIB|nvn/gfx/nvn' runtime/tests/mk/*.mk | xargs -n1 basename | sed 's/\.mk$//' | sort)
new=0 n=0
run_one() {
  local t=$1 s=$SECONDS r=ok
  timeout 420 make NVN_TEST_PREBUILT=1 "native-test-$t" > "$out/$t.log" 2>&1 || r=紅
  printf '%s\t%s\t%s\n' "$t" "$r" "$((SECONDS - s))" >> "$res"
}
export -f run_one; export out res
mine=(); for i in "${!all[@]}"; do [ $((i % total)) = "$shard" ] && mine+=("${all[$i]}"); done
printf '%s\n' "${mine[@]}" | xargs -P 3 -I{} bash -c 'run_one "$1"' _ {}
sort -o "$res" "$res"
while IFS=$'\t' read -r t r sec; do
  n=$((n + 1)); [ "$r" = ok ] && { rm -f "$out/$t.log"; continue; }
  if grep -q "^$t	" "$base" 2>/dev/null; then echo "基準已知紅：$t（$sec 秒）"; continue; fi
  new=$((new + 1)); echo "::group::新紅 $t（$sec 秒）"; tail -n 40 "$out/$t.log"; echo "::endgroup::"
done < "$res"
echo "分片 $shard/$total：登記 ${#mine[@]} 支，跑完 $n 支，新紅 $new 支" | tee -a "${GITHUB_STEP_SUMMARY:-/dev/null}"
[ "$n" = "${#mine[@]}" ] && [ "$new" = 0 ]
