#!/usr/bin/env bash
# nvn_mac_tests.sh [--base] [-j N] [單測名…]：在 Mac 上跑用到生產 nvn_mtl.m 的單測，每支一行結果、逐支留日誌。
#   不給名字 = runtime/tests/mk 裡登記的全部。結果 build/nvn-mac-tests/result.tsv（名字 TAB ok|紅 TAB 秒）。
#   --base：把這次的紅寫成基準 tests/nvn_mac_baseline.tsv（在重構前的提交上跑一次）。
#   平常跑：基準已知的紅只列出；新紅印日誌尾並退 1。要 bash 4 以上與 timeout（brew install bash coreutils）。
set -u
cd "$(dirname "$0")/.." || exit 2
[ "$(uname -s)" = Darwin ] || { echo "只能在 Mac 上跑（要 Metal）"; exit 2; }
[ "${BASH_VERSINFO[0]}" -ge 4 ] || { echo "要 bash 4 以上：brew install bash"; exit 2; }
command -v timeout >/dev/null || { echo "缺 timeout：brew install coreutils"; exit 2; }
jobs=3 setbase=0 want=()
while [ $# -gt 0 ]; do case "$1" in --base) setbase=1;; -j) jobs=$2; shift;; *) want+=("$1");; esac; shift; done
out=build/nvn-mac-tests base=tests/nvn_mac_baseline.tsv
mkdir -p "$out"; res=$out/result.tsv; : > "$res"
if [ ${#want[@]} = 0 ]; then
  mapfile -t want < <(grep -lE 'nvn_mtl|NVN_TEST_LIB|NVN_MTL_VIEW_LIB|nvn/gfx/nvn' runtime/tests/mk/*.mk | xargs grep -hoE '^native-test-[A-Za-z0-9_]+' | sed 's/^native-test-//' | sort -u)
fi
make -j"$(sysctl -n hw.ncpu)" native-test-prereq > "$out/prereq.log" 2>&1 || { tail -n 60 "$out/prereq.log"; echo "【紅】前置編不過，單測都沒跑"; exit 1; }
run_one() {
  local t=$1 s=$SECONDS r=ok
  timeout 600 make NVN_TEST_PREBUILT=1 "native-test-$t" > "$out/$t.log" 2>&1 || r=紅
  printf '%s\t%s\t%s\n' "$t" "$r" "$((SECONDS - s))" >> "$res"
}
export -f run_one; export out res
printf '%s\n' "${want[@]}" | xargs -P "$jobs" -I{} bash -c 'run_one "$1"' _ {}
sort -o "$res" "$res"
n=$(wc -l < "$res" | tr -d ' ') new=0
if [ $setbase = 1 ]; then
  { grep '^#' "$base"; awk -F'\t' '$2 != "ok" {print $1 "\t" $2}' "$res"; } > "$out/base.tsv" && mv "$out/base.tsv" "$base"
  echo "登記 ${#want[@]} 支，跑完 $n 支；基準寫進 $base（$(grep -vc '^#' "$base") 支紅）"; exit 0
fi
while IFS=$'\t' read -r t r sec; do
  [ "$r" = ok ] && continue
  if grep -q "^$t	" "$base"; then echo "基準已知紅：$t"; continue; fi
  new=$((new + 1)); echo "==== 新紅 $t（$sec 秒，$out/$t.log）"; tail -n 30 "$out/$t.log"
done < "$res"
echo "登記 ${#want[@]} 支，跑完 $n 支，新紅 $new 支"
[ "$n" = "${#want[@]}" ] && [ "$new" = 0 ]
