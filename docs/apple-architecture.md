# 蘋果專用架構：計劃與 Mac 交接

> 分支 `apple/unify`，從 `dev/nvn-residency` 的 `9e7421626` 開出。換機器時從這份開始讀；Metal 後端先前 1–9 段的細節在 [nvn-modules-plan.md](nvn-modules-plan.md)。

## 範圍

只支援 iPhone / iPad、Mac、Apple TV。這個分支上**安卓與鴻蒙不再能建置**：共用原始碼裡它們的分支已經拿掉。要用它們，回到 `main`。

## 為什麼這樣排

1. **要解決什麼**：改一處執行時或 Metal 程式碼時，只需要讀懂蘋果這一條路。
2. **哪些是歷史留下的**：同一個檔裡並排三個平台的實作、核心反向包含 `android/`、為了讓三個平台共用而存在的登記表與守門。
3. **最短路徑**：先把不會編進蘋果產物的程式碼拿掉，再拆模組。反過來做，每次拆分都得連帶搬另外兩個平台的分支。
4. **為什麼不用 Mac 也敢先做第 1 步**：拿掉的全是前處理階段就被丟棄的文字。前處理輸出相同，編譯器看到的就是同一份程式。
5. **最多的等待**：Mac 上的編譯、單測與實機。所以能在 Windows 證明的先做完，要 Mac 的集中成一份清單。

## 進度

| 段 | 內容 | 狀態 | 在 Windows 驗過 | 還要 Mac 驗 |
| --- | --- | --- | --- | --- |
| A1 | 本文、化簡工具 `tools/apple_only.py` | 完成 | 見 A2 | — |
| A2 | 共用原始碼拿掉非蘋果分支；守門 `tests/apple_only_test.sh` 接進門禁與 CI | 完成 | 見「A2 的讀數」 | 接手步驟 1–3 |
| B0 | 把蘋果還在用的檔案搬出 `android/`、`graphics/vulkan/` | 未開始，B 的前提 | 清單見「刪之前要先搬的」 | 搬完重編 |
| B | 刪掉安卓、鴻蒙、Vulkan 目錄與只服務它們的工具 | **等倉庫主人點頭** | 清單見「待刪清單」 | 刪完重跑接手步驟 |
| C1 | FSR 的規劃（裁剪、視口、走哪條路、各遍常數）收成純 C 模組 `nvn_present_fsr_plan.h` | 完成 | 見「C1 的讀數」 | `make native-test-present_fsr_plan native-test-present_fsr` |
| C2 | Metal 裝置 / 佇列 / 駐留集收成一個模組，再把 FSR 的編碼部分拆成獨立編譯單元 | 未開始，等第 9 段在 Mac 編過 | | |
| D | 手機存檔邏輯移出 `pack/jobs/install.py`；工具失敗標記結構化；訊息改成編號加參數 | 未開始 | | |

## A2 的讀數

- 範圍：`tools/apple_only.py` 的 `SCOPE`，665 個檔。化簡前 580 處平台條件或跨平台 include，化簡後 0 處。
- 前處理比對：323 個編譯單元 × 4 種設定（macOS、iOS、tvOS、macOS 加 `S2A_UNIT_TEST`）= 1292 份輸出，化簡前後**0 份不同**。
  - 工具是 clang 22（zig 0.17.1 附帶）的 `-E -P`，`__LINE__` 固定為 0。
  - 本機沒有蘋果 SDK，框架標頭用空檔代替。所以這**不是編譯**，也看不到 `__has_include(<框架>)` 為真的那一邊；化簡不改這類條件，只改平台宏。
  - 兩邊都有同一個預期內的報錯：`ios/tv_host.m` 只給 tvOS 編。
- `tests/apple_only_test.py`：18 條規則樣本、2 條該拒絕的輸入、3000 組隨機條件鏈 × 8 種設定，用獨立寫的展開器對答案。
- 日誌與斷言裡的行號會變，行為不變。

連帶拿掉的測試（測的程式碼已經不在）：

- `runtime/tests/mk/nvn2_codec_avc.mk`：安卓 H.264 解碼檔。
- `runtime/tests/mk/nvn_prog_snap.mk`：鴻蒙 / 安卓的著色器來源快照。
- `tests/android_screen_host_test.sh`：安卓螢幕尺寸。
- `runtime/tests/mk/thread_wait_diag.mk` 後半：安卓的執行緒暫停協定。前半（`t_thread_wait_diag`）照跑。

## C1 的讀數

- FSR 的編碼部分要用裝置、駐留集、參數表、抗鋸齒等約 20 個 `nvn_mtl.m` 內部函式。C2 之前把它拆成獨立編譯單元，只會多出一份很寬的介面，所以這一段只拿出不碰 Metal 的部分。
- 呼叫方只剩一個入口 `present_fsr_plan_make`：回 0 就照原路徑走，回 1 時結構裡有這一幀的全部數字。
- 新舊算式比對：300 萬組隨機輸入（來源、畫布、裁剪、畫幅、翻轉、抗鋸齒），其中 176 萬組成立，101 萬組走面積縮小，逐位元組 0 處不同。
- 單測 `t_present_fsr_plan.c` 31 項全過，期望是手算的；改錯 8 處，8 處都變紅。
- `nvn_mtl.m` 用替身標頭做語法比對，沒有新增診斷。像素結果要在 Mac 跑 `native-test-present_fsr`。

## 接手步驟（Mac）

```sh
git fetch origin && git checkout apple/unify && git pull --ff-only

# 1. 基準：化簡前的提交。它含還沒編譯過的第 9 段，所以先分清楚紅的是哪一邊
git worktree add ../s2arm-base 9e7421626
(cd ../s2arm-base && make host && make -C graphics/nvn mac ios)

# 2. 本分支
make host && make -C graphics/nvn mac ios
bash tests/apple_only_test.sh
bash tools/nvn_mac_tests.sh

# 3. 重點單測：這幾個檔拿掉的行最多
make native-test-thread_wait_diag native-test-nvn2_codec native-test-present_fsr_plan native-test-present_fsr
```

倉庫的 GitHub Actions 目前是關閉的，所以沒有雲端 Mac 的編譯結果，以上都要在本機跑。

基準編得過而本分支編不過，問題在 A2 或 C1（各是一筆提交，可逐筆檢查），請把第一個錯誤記在本文。兩邊一樣紅，看 `nvn-modules-plan.md` 第 9 段。

## B0：刪之前要先搬的

這些不是測試，蘋果的建置或打包現在就在用。直接刪目錄會弄壞 iPhone / Mac 版：

| 使用方 | 用到的檔 |
| --- | --- |
| `services/dav1d/build.sh`、`services/opus/build.sh`、`services/vpx/build.sh` | `android/tools/fetch_source.sh` |
| `services/nxaot.sh` | `graphics/vulkan/cache/ComputeTranslationProfile.cs` |
| `pack/stage_caps.sh`、`pack/orch/stages.py`、`tools/caps_policy.py`、`graphics/nvn/tools/gfx_api.py` | `android/tools/make_pack.py` |
| `launchers/macos/bundle_engine.py`、`pack/jobs/android_export.py` | `android/tools/engine_template.py` |
| `launchers/macos/gui_jobs/main.py` | `android/` 裡 4 個檔（匯出安卓安裝檔的入口） |
| `tests/nvn_src_test.sh` | `android/tools/nvn_cover_table.py`、`android/contracts/direct/nvn-cover-v1.json` |
| `graphics/gate.sh`、`graphics/tools/direct/`、`tools/` 的數個檢查 | 安卓測試與原始碼 |

清單來自掃描程式碼裡寫死的路徑，拼接出來的路徑掃不到；另有約 100 支測試引用這些目錄，刪的時候逐支判斷。

## B：待刪清單

`git ls-files` 的檔數，2027-01-02：

| 路徑 | 檔數 | 說明 |
| --- | --- | --- |
| `android/` | 2376 | 安卓殼、執行時、測試 |
| `ohos/` | 136 | 鴻蒙殼 |
| `graphics/vulkan/` | 148 | 只給安卓 / 鴻蒙的 Vulkan 層 |
| `graphics/nvn/replay/` | 58 | Vulkan 回放核心；連同 `graphics/nvn/tests` 裡測它的部分 |
| `pack/targets/android/` | 4 | 安卓打包 |
| `runtime/src/tdump_linux.c`、`crash_android_fatal.inc`、`runtime/include/s2a_linux_host.h` | 3 | 只剩上面幾個目錄在用 |
| `runtime/tests/support/` 的 `*pause_wait*`、`graphics/nvn/tests/` 的 `prog_snap_mutation_test.py` 與 `t_nvn_prog_snap.c` | | 已沒有入口會跑 |
| `tools/linux_host_lint.py`、`android_fork_ratchet.py`、`shared_matrix.py` 與基線、單測 | | 只在維持三平台並存時有用 |

註：刪之前要逐項確認沒有蘋果建置在引用，尤其是 `graphics/nvn/replay/` 與 `tools/layer_map.tsv` 的登記。刪之前，專測安卓的門禁在本分支會紅，屬預期。

## 規矩

- 範圍內不再寫 `__APPLE__`、`__ANDROID__`、`__OHOS__`、`__linux__` 條件；蘋果平台之間的差別用 `TARGET_OS_IPHONE` / `TARGET_OS_TV`。從 `main` 併入新提交後跑 `python3 tools/apple_only.py strip`，再跑 `bash tests/apple_only_test.sh`。
- 每段獨立提交並推送，同一筆更新上面的進度表。
