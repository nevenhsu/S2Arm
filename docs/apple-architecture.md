# 蘋果專用架構：計劃與 Mac 交接

> 分支 `apple/unify`，從 `dev/nvn-residency` 的 `9e7421626` 開出。換機器時從這份開始讀；Metal 後端先前 1–9 段的細節在 [nvn-modules-plan.md](nvn-modules-plan.md)。

## 範圍

只支援 iPhone / iPad、Mac、Apple TV。這個分支上**安卓與鴻蒙已經移除**：共用原始碼裡的分支、平台殼、Vulkan 後端、打包流程都刪了。要用它們，回到 `main`。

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
| B0 | 把蘋果還在用的檔案搬出 `android/`、`graphics/vulkan/` | 完成 | 見「B 的讀數」 | 重編 |
| B | 刪掉安卓、鴻蒙、Vulkan 回放核心與只服務它們的工具、測試（倉庫主人 2027-01-02 同意：「搬完就刪」） | 完成 | 見「B 的讀數」 | 重跑接手步驟 |
| B2 | 啟動器（macOS / Windows / Linux）拿掉安卓畫面、作業入口與多語系文字 | 完成 | 見「B2 的讀數」 | `swift test` 與 C# 單測 |
| B3 | 文件、授權清單拿掉安卓內容 | 完成 | 連結檢查 0 處失效；`docs_consistency_test` 17 項全過 | — |
| P | Mac、iPhone / iPad、Apple TV 分開建置，啟動器可選要帶哪些核心（例如只帶 Mac） | 完成，還沒在 Mac 打包過 | 見「P：選平台」 | 「P：選平台」最後的三條命令 |
| W | 拿掉 Windows、Linux 的啟動器、安裝包與只服務它們的程式碼（倉庫主人 2027-01-02 同意；Windows 開發、測試要用的保留） | 完成，還沒在 Mac 編過 | 見「W：拿掉 Windows / Linux」 | 該節最後的三條命令 |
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

## B 的讀數

搬走的：蘋果還在用的工具到 `tools/`（例如 `tools/fetch_source.sh`）與 `graphics/nvn/tools/`，測試素材到 `tests/`；逐檔對照見提交 `6a88275a5`、`f0dd99507`。刪掉約 3000 個檔、58 萬行。

- 前處理比對：1292 份蘋果目標的輸出，刪除前後 **0 份不同**（做法同 A2）。所以這一批不影響編進 iPhone、Mac、Apple TV 的原生程式碼。
- 出包作業單測與改動過的門禁單測：和刪除前的同一棵樹在同一台 Windows 上對照，沒有新增的失敗項。這台機器缺 macOS、.NET SDK、`capstone`、`zs|lz4` 一類依賴，很多測試本來就跑不起來，**不能當作全過**。
- 分層檢查：未登記的越界邊 0。另有 2 條「豁免過時」只在 Windows 出現（刪除前就有）。

刻意留下的：

| 留下的 | 原因 |
| --- | --- |
| `graphics/nvn/third_party/vulkan-headers`、`graphics/nvn/gfx/vk/` | Switch 遊戲自己用 Vulkan 時，蘋果版靠它翻成 Metal |
| `graphics/vulkan/` 剩下的 C# 檔 | compat 工程會編進去 |
| `graphics/tools/direct/compiler/`、`dsh/DshVk.cs` 與它們的單測 | 出庫工具的工程引用；DshVk 的輸出蘋果不用，要在有 .NET SDK 的機器上再拆 |
| `tests/vulkan/`、`tests/vulkan_host/`、`tests/shader_cases` | 在 Linux 容器裡用軟體 Vulkan 驗著色器翻譯結果 |
| 改寫器 `runtime/rewriter` 的 `android` / `ohos` 目標 | 位元組金樣測試還包含它們；拆掉要在 Mac 上重跑金樣 |
| `hle_nvn.c` 裡 `s2a_android_*` 的弱引用 | 蘋果上恆為空，拆掉會動到產品程式碼 |
| 原始碼註解裡提到的舊檔名 | 歷史說明，不影響行為 |

## B2 的讀數

- 拿掉：安卓平台卡、首頁與批量頁的安卓欄、總控台的安卓手機區、安卓結果頁、控制口 `/android-update` 與 `target=android/harmony`、`s2armctl` 的對應參數、打包腳本裡的安卓引擎、GUI 作業容器 `launchers/macos/gui_jobs/`，以及六種語言裡只給它們用的文字。
- 平台入口收成 `ExportPlatform`（`ios`、`tvos`、`mac`）；`ExportPlatform.included` 決定這個 App 露出哪幾個，P 段會用它。
- 文字鍵：程式碼用到的鍵全部查得到；`check_experience.py` 10485 項全過；占位符不一致 0。
- **沒有編譯過**：這台沒有 Swift 也沒有 .NET SDK。Swift 與 C# 只做過語法解析，以及「刪掉的成員沒有別處還在用」的檢查。Mac 上先跑 `launchers/macos/test.sh`。

## B3：文件裡還會看到安卓字樣的地方

- `notes/`：已發行版本的發行說明，照原樣留著。
- `compat/改动清单.md`：上游補丁清單，跟著 `compat/` 走。
- `docs/设计_回放核心共用.md`：契約 `nvn_backend.h` 的由來，程式碼註解引用它，開頭已加註。
- README 致謝裡對 d2r-mobile 的描述：說的是別人的專案。
- 授權清單只刪掉「檔案已經不在倉庫」的條目。

## P：選平台

打包啟動器時選要帶哪些平台的核心，缺省全帶：

```sh
build/venv/bin/python3 launchers/macos/build_app.py --platforms mac        # 只有 Mac
build/venv/bin/python3 launchers/macos/build_app.py --platforms ios,mac    # iPhone / iPad 加 Mac
build/venv/bin/python3 launchers/macos/build_app.py --platforms tvos       # 只有 Apple TV
```

也可以用環境變數 `S2A_APP_PLATFORMS`，命令列優先。名字寫錯會當場停。

| 選擇 | iOS 殼 | tvOS 殼 | 簽名、傳輸工具 | Mac 宿主 |
|---|---|---|---|---|
| `mac` | 不帶 | 不帶 | 不帶 | 帶 |
| `ios` | 帶 | 不帶 | 帶 | 帶 |
| `tvos` | 帶 | 帶 | 帶 | 帶 |

- 規則只寫在 `pack/jobs/app_platforms.py`，打包、發版簽名和作業層都用它。選擇存在 `engine.json` 的 `platforms`，再抄進 `Info.plist` 的 `S2APlatforms` 給介面讀。
- 介面只列帶了的平台。只帶 Mac 時，手機總控台和設定的 iPhone 頁也不出現。作業層另外會擋下沒帶的平台。
- `tvos` 仍要 iOS 殼：Apple TV 包是從 iPhone 包派生的。
- Mac 宿主一定會帶：部分遊戲出 iPhone 包時，要靠它跑遊戲自帶的解壓與著色器編譯器。不選 `mac` 只是不提供出 Mac 包。
- Intel Mac 照舊不帶 Mac 宿主。舊版啟動器介面（`S2A_APP_FRONTEND=launcher`）不會隱藏平台，但作業層照樣擋。

只編單一平台的核心、不打包啟動器：

```sh
make host                       # Mac
make ios                        # iPhone / iPad
make ios S2A_APPLE_OS=tvos      # Apple TV
```

要在 Mac 驗的：上面三種 `--platforms` 各打包一次、開起來看出包頁列出的平台；`swift test`；再用 `sign_release.sh` 簽一次只有 Mac 的包。

## W：拿掉 Windows / Linux

使用者能裝的只剩蘋果平台。Windows 只當開發與測試機。

**刪掉的**

| 內容 | 說明 |
| --- | --- |
| `launchers/windows`、`launchers/linux`、`launchers/shared/launcher_client` | 兩個啟動器、安裝程式、打包腳本 |
| `pack/metal`、`tools/darling-metal` | 在 Linux 上用 Darling 跑蘋果著色器工具 |
| `pack/jobs/linuxenv.py`、`usbmuxd.py` 與各模組裡的 Linux 出包、裝機、簽名分支 | 只給 Linux 安裝包用 |
| `linux-appimage.yml`、`windows-launcher.yml`、`tools/nuget_prefetch.py`、`tools/dotnet_sdk.sh` | 只給兩個啟動器用 |
| 只測上面這些的單測，和只有它們會說的多語系文字（21 條） | |
| README（七種語言）、教學、下載頁、授權清單裡的 Windows / Linux 內容 | |

**搬家**：Impactor 的授權與補丁從 `launchers/windows/third_party/impactor` 搬到 `launchers/macos/third_party/impactor`。Mac 包的 `plumesign` 就是用它編的。

**保留的 Windows 部分（開發、測試要用）**

| 檔案 | 為什麼留 |
| --- | --- |
| `pack/orch/`（含 `oneclick_win.py`、`install_win.py`、`winlong.py`） | 不靠 bash 的出包流程，Windows 上能直接跑；Mac 端的程式也引用它 |
| `pack/jobs/winproc.py`、`winenv.py`、`win_diag.py`，以及作業層裡判斷 `os.name == "nt"` 的分支 | 作業層單測要在 Windows 上跑 |
| `graphics/dsx/dsx_win.py`、`translator/spvc_cli/win`、`build_cli_win.sh` | 在 Windows 編著色器翻譯工具 |
| `tools/win_py_lint.py`、`tools/winsign_probe`、`windows-cleanup.yml` | Windows 上的檢查 |

**保留的 Linux 部分**：CI 的 Ubuntu 機、`tests/vulkan*` 與 `tests/shader_cases` 的容器、讀 `/proc` 和檔案系統的小分支。它們驗的是 Mac 也在用的共用程式碼，不產出 Linux 版本。

**注意**：`Binaries/Prepare` 預編件原本由 Windows 打包腳本產生，現在沒有了。在 Windows 上直接跑 `oneclick_win.py` 會現編，要自備 .NET 10 SDK 與 clang；作業層的 `toolchain.reader` 在 Windows 上仍只認預編的讀取器。

**W 的讀數**

- 作業層單測和刪除前的同一棵樹在同一台 Windows 上對照：170 支，沒有新增的失敗項（少掉的 3 支只測 Linux）。
- 改過的門禁單測逐支在兩棵樹各跑一次對照：沒有新增的失敗項。這台 Windows 本來就紅的（路徑分隔符、沒有 C 編譯器、暫存檔被占用）照舊。
- 體驗規格 10485 / 10485；文件一致性 17 項；分層地圖未覆蓋 0；未登記的越界邊 0；`apple_only_test` 0 紅。
- **沒有編譯過、沒有打包過**：這台沒有 Swift、.NET SDK 與 Mac。

要在 Mac 驗的：

```sh
bash launchers/macos/test.sh
build/venv/bin/python3 launchers/macos/build_app.py --platforms ios,mac
python3 tools/plumesign_build.py build/plumesign
```

## 規矩

- 範圍內不再寫 `__APPLE__`、`__ANDROID__`、`__OHOS__`、`__linux__` 條件；蘋果平台之間的差別用 `TARGET_OS_IPHONE` / `TARGET_OS_TV`。從 `main` 併入新提交後跑 `python3 tools/apple_only.py strip`，再跑 `bash tests/apple_only_test.sh`。
- 每段獨立提交並推送，同一筆更新上面的進度表。
