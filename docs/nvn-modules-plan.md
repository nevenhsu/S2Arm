# NVN Metal 後端整理計畫與 Mac 交接

> 換機器時從這份開始讀。分支 `dev/nvn-modules`，從 `origin/main` @ `655df3298` 開出。上游 S2Arm 已不再維護，一切以 `nevenhsu/S2Arm` 為準。
> nxnative 移植項的來龍去脈在 [nxnative-port-plan.md](nxnative-port-plan.md)，這裡不重複。

## 進度

| 段 | 內容 | 狀態 | 在 Windows 驗過 | 還要 Mac 驗 |
| --- | --- | --- | --- | --- |
| 1 | 文檔更正、Mac 測試腳本、本文 | 完成 | 腳本語法 | 先跑一次基準 |
| 2 | 貼圖池標記視窗抽成純 C 模組 `nvn_pool_mark.h`，附單測 | 完成 | 單測 267 項通過；把「例行登記不保溫」拿掉後單測變紅；語法比對一致 | `make native-test-nvn_pool_mark`；開局約 60 幀後日誌要出現 `pool mark skip active` |
| 3 | 移植項開關集中登記 | 未開始 | | |
| 4 | 著色器變體選擇集中 | 未開始 | | |
| 5 | 拆開 `nvn_mtl.m` | 未開始 | | |
| 6 | MetalFX 提交移出編碼執行緒 | 未開始 | | |
| 7 | 效能 A/B 清單與腳本 | 未開始 | | |
| 8 | 第一性原理拆解、剃刀審計 | 未開始 | | |

## 接手步驟（Mac）

```sh
git fetch origin && git checkout dev/nvn-modules && git pull --ff-only
brew install bash coreutils          # 已有就跳過

# 1. 基準：在重構前的提交上跑一次，記下哪些單測本來就紅
git worktree add ../s2arm-base 655df3298
cp tools/nvn_mac_tests.sh ../s2arm-base/tools/ && cp tests/nvn_mac_baseline.tsv ../s2arm-base/tests/
(cd ../s2arm-base && bash tools/nvn_mac_tests.sh --base)
cp ../s2arm-base/tests/nvn_mac_baseline.tsv tests/

# 2. 這個分支：只有新紅才算退步
bash tools/nvn_mac_tests.sh

# 3. 兩個平台的正式產物
make -C graphics/nvn mac ios
make host
```

有新紅時按段往回找：每段是獨立提交，`git bisect start HEAD 655df3298` 配 `bash tools/nvn_mac_tests.sh <單測名>`。

## 驗證限制

這份工作在沒有 Mac 的 Windows 上做。純 C 的部分用 clang 22 編譯並執行過單測；碰到 Metal 的部分沒有真正編譯過，表上「還要 Mac 驗」就是指這個。

「語法比對」指：用 clang 22 加自製的 Metal 替身標頭，對 `655df3298` 和目前的 `nvn_mtl.m` 各做一次 `-fsyntax-only`，比較兩邊的診斷訊息。替身不完整，兩邊都有同一批假錯誤；能抓到打錯的名字、少掉的宣告、型別不符，抓不到 Metal API 用錯和執行期行為。
