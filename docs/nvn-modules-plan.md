# NVN Metal 後端整理計畫與 Mac 交接

> 換機器時從這份開始讀。這裡的 1–8 段已在 2027-01-02 併入 `main`；接著做的第 9–18 段在分支 `dev/nvn-residency`。上游 S2Arm 已不再維護，一切以 `nevenhsu/S2Arm` 為準。
> nxnative 移植項的來龍去脈在 [nxnative-port-plan.md](nxnative-port-plan.md)，這裡不重複。

## 進度

| 段 | 內容 | 狀態 | 在 Windows 驗過 | 還要 Mac 驗 |
| --- | --- | --- | --- | --- |
| 1 | 文檔更正、Mac 測試腳本、本文 | 完成 | 腳本語法 | 先跑一次基準 |
| 2 | 貼圖池標記視窗抽成純 C 模組 `nvn_pool_mark.h`，附單測 | 完成 | 單測 267 項通過；把「例行登記不保溫」拿掉後單測變紅；語法比對一致 | `make native-test-nvn_pool_mark`；開局約 60 幀後日誌要出現 `pool mark skip active` |
| 3 | 移植項開關集中登記 `runtime/include/s2a_port_sw.h`，8 個；起局日誌印全部取值 | 完成 | 單測 55 項、繞過登記表直接讀環境會變紅；語法比對一致 | `make native-test-port_sw`；日誌要有 `移植開關：` 行 |
| 4 | 著色器變體選擇集中：片元函式的優先序只在 `fs_variant`，關標記只在 `fc_pm_fn` / `fc_pm_now` | 完成 | 語法比對只剩替身標頭的假差異 | 單測 `nvn_color_round`、`nvn_pblend`、`nvn_udc`、`nvn_shader_flight`、`nvn_warm_fb`；遊戲裡看有取樣模擬、整數目標、可編程混合的畫面 |
| 5 | 拆開 `nvn_mtl.m`：29.3k → 14.4k 行，11 個 `.inc` | 完成 | `.inc` 展回原位與拆檔前逐位元組相同；`nvn_mtl_view.py` 產出的共用物件原始碼相同、`nvn_mtl_view.h` 只差空行；語法比對 0 差異；能力雜湊相同 | 兩個平台編譯、全部單測 |
| 6 | MetalFX 時域放大走獨立佇列（`DM_NVN_DLSS_QUEUE`，**缺省關**） | 單測通過（2027-01-01，M1 Pro：開 / 關 × 編碼執行緒有無，加 Metal 3，共 5 組各 15 項），效能未知 | 登記表單測 55 項；語法比對只剩替身的假差異；Metal 4 直接使用處維持 245 | 量效能，見「效能 A/B」 |
| 7 | 效能 A/B 腳本 `tools/port_ab.py` | 完成 | 單測 9 項 | 逐項跑，見「效能 A/B」 |
| 8 | 第一性原理拆解、剃刀審計 | 結論寫好，只刪了 `android-vk` 的每日定時；**其餘刪除與合併還沒動手**，要先由倉庫主人點頭 | 數字都是 2027-01-01 在本倉庫數的 | — |
| 9 | 駐留集由命令緩衝指名（`DM_NVN_RES_CB`，**缺省關**） | 寫完，**還沒編譯過** | 登記表單測 66 項；`nvn_src_test` 查沒有路徑繞過；語法比對只剩替身的假差異；Metal 4 直接使用處維持 245 | `make native-test-nvn_res_cb`（5 組）、`avail_ratchet`；再量效能，判法見 [移植計畫 D6](nxnative-port-plan.md) |
| 10 | 上傳用的短命緩衝改進自己的小駐留集（`DM_NVN_RES_TMP`，**缺省關**） | 寫完，**還沒編譯過** | 登記表單測、`nvn_src_test`；語法比對只剩替身的假差異 | `make native-test-nvn_res_tmp native-test-nvn_up_tex_src`；駐留統計行看 `set commits: long-lived N, upload M` |
| 11 | 反覆重建的小張隨包貼圖重用回收堆（`DM_NVN_PKG_RECYCLE`，**缺省關**） | 寫完，**還沒編譯過** | 形狀表單測 8 項；語法比對只剩替身的假差異 | `make native-test-nvn_churn native-test-nvn_pkg_recycle native-test-nvn_rt_recycle`；記憶體讀數行看 `recycled texture heaps` 的新建數不再一直漲 |
| 12 | 整遍沒用到的深度、模板不載入也不寫回；整張深度清除當成這一遍的結尾；只清模板（或只清深度）的遍不載入另一面（`DM_NVN_NOLOAD_DS`，**缺省關**） | 寫完，**還沒編譯過** | `nvn_cover_core` 的清除規則 11 項；語法比對只剩替身的假差異 | `make native-test-nvn_noload native-test-nvn_noload_geo native-test-nvn_cover_core`；日誌不能出現 `lookahead wrong` |
| 13 | 換繪製目標先扣住，中間沒畫就換回來時同一遍接著畫（`DM_NVN_RT_DEFER`，**缺省關**） | 寫完，**還沒編譯過** | 語法比對只剩替身的假差異。順帶修正：`DM_NVN_UNBIND_DEFER` 扣住空目標時，免載入前瞻不知道同一遍還會接著畫，會漏載入後面才寫的附件 | `make native-test-nvn_noload`；日誌不能出現 `lookahead wrong` |
| 14 | 整張貼圖清除併進延後清除，下一遍掛上它時當載入動作（`DM_NVN_CLEAR_TEX_FOLD`，**缺省關**） | 寫完，**還沒編譯過** | 語法比對只剩替身的假差異 | `make native-test-nvn_lc_order native-test-nvn_clear_tex native-test-nvn_dispatch_clear` |
| 15 | 建在緩衝上的貼圖視圖不再各自進出駐留集，駐留跟著緩衝走（`DM_NVN_RES_TBUF`，**缺省關**） | 寫完，**還沒編譯過** | 登記表單測；語法比對只剩替身的假差異 | `make native-test-nvn_res_tbuf`；開著跑一局加 `DM_RES_CHECK=1`，日誌不能出現 `missing residency` |
| 16 | 同遍回讀的替換表 4 → 16 格：滿了之後後面的貼圖原先靜默跳過，連等著的清除都不落地（修正，無開關） | 寫完，**還沒編譯過** | 語法比對只剩替身的假差異 | `make native-test-nvn_fb_pin native-test-nvn_feedback_snapshot`（新增第 ⑧ 項） |
| 17 | 翻譯器：去掉內嵌片元互鎖時不再誤刪真的寫入（修正，無開關） | 原始碼完成，**預編產物還沒重出** | 改前改後各編一份，156 支程式逐位元組比：153 支相同（其中 3 支兩邊都因比對作業缺網格資料而翻不了），3 支新例的寫入從「被刪」變「留著」 | 見下面第 1 步 |
| 18 | 爭鎖短自旋加兩道閘：有人排隊、或連搶 3 次都輸，就去排隊（修正；`S2A_LOCK_SPIN` **缺省開**，原先會讓幾個核空轉、別的執行緒餓住） | 寫完，**還沒在 Apple 上編譯過** | `lock_gate` 單測 15 項；`thread.c` 以 aarch64 Linux 為目標過語法檢查 | `make native-test-lock_gate native-test-thread_plat`；實玩看偶發長幀有沒有變少 |

## 接手步驟（Mac）

分支 `dev/nvn-residency`，從 `main` @ `6d823e7a4` 開出。第 9–18 段都在 Windows 上寫成，**沒有用 Apple SDK 編譯過、沒有在 Metal 上跑過、沒有量過效能**。按順序做：前一步沒過，不要做後一步。

**1. 取分支，重出翻譯器。** 第 17 段改了翻譯器原始碼，預編產物還是舊的，所以要先做。

```sh
git fetch origin && git checkout dev/nvn-residency && git pull --ff-only
bash compat/fetch_base.sh
bash compat/patch_new.sh ampere-interlock-provenance '片元互鎖：只在每條走得到的路徑都是計數器時才去掉訪問，否則真的寫入被一起刪掉（nxnative b9df67b9e，MIT）'
python3 translator/dmsh_chain.py --xfp          # 記下新指紋，與 xlate_affected.tsv 最後一行的舊指紋一起登記成一行 step
bash translator/dmsh_xlate/publish.sh
python3 translator/dmsh_chain.py --update-lock && python3 translator/dmsh_chain.py --header
bash compat/verify.sh && bash tests/xlate_affected_test.sh && bash tests/ampere_isa_test.sh
```

受影響的只有第二代主機、用內嵌片元互鎖的像素著色器。

**2. 編譯。** 這一步最可能出錯，先修到過：

```sh
make host && make -C graphics/nvn mac ios
bash tests/avail_ratchet_test.sh && bash tests/mtl4_ratchet_test.sh
```

**3. 單測。** 腳本會跑全部 NVN 單測，只有新紅才算退步（已知的紅在 `tests/nvn_mac_baseline.tsv`）：

```sh
bash tools/nvn_mac_tests.sh
make native-test-port_sw native-test-lock_gate native-test-thread_plat
```

有新紅時先看這些，它們是這個分支新增或改過的：`nvn_res_cb`、`nvn_res_tmp`、`nvn_res_tbuf`、`nvn_up_tex_src`、`nvn_churn`、`nvn_pkg_recycle`、`nvn_noload`、`nvn_noload_geo`、`nvn_cover_core`、`nvn_lc_order`、`nvn_clear_tex`、`nvn_dispatch_clear`、`nvn_fb_pin`。每項是獨立提交，可以 `git bisect start HEAD 6d823e7a4`。

**4. 全部開著玩一局，先看畫面再談快慢。** 七個新開關一起設成 1，加上 `DM_RES_CHECK=1`：

```sh
export DM_NVN_RES_CB=1 DM_NVN_RES_TMP=1 DM_NVN_RES_TBUF=1 DM_NVN_PKG_RECYCLE=1 DM_NVN_NOLOAD_DS=1 DM_NVN_RT_DEFER=1 DM_NVN_CLEAR_TEX_FOLD=1 DM_RES_CHECK=1
```

- 日誌不能出現 `lookahead wrong`、`missing residency`。
- 畫面有錯就逐個關掉找是哪一個；找到的那個留著缺省關，其他照常往下做。
- 順便看各開關有沒有作用到：`depth / stencil not loaded`、`held target switch`、`texture clear held`、`buffer views left to their buffer`。日誌裡沒有的，換這款遊戲量不出差別，不用量。

**5. 錄一次 Metal System Trace，先於逐項 A/B。** 幀間隔約 19.7 ms，GPU p50 只有 15.55 ms，差的約 4 ms 不知道花在哪，比下面任何單項都大。看那段是在等上屏、等提交，還是 CPU。

**6. 逐項量效能**，判法見「效能 A/B」：

| 怎麼量 | 開關 |
| --- | --- |
| 同一局交替（約 1 ms 的差別也分得出） | `DM_NVN_NOLOAD_DS`、`DM_NVN_RT_DEFER`、`DM_NVN_CLEAR_TEX_FOLD`、`DM_NVN_FDPOS` |
| 整局對整局 | `DM_NVN_RES_TMP`、`DM_NVN_RES_TBUF`、`DM_NVN_PKG_RECYCLE`、`DM_NVN_DLSS_QUEUE`、`DM_NVN_PRIM_LATE`、`DM_NVN_MDI_ICB`、`S2A_LOCK_SPIN`、`S2A_YIELD_PRI` |
| 每次重開遊戲，關、開各至少 10 次，逐次看 | `DM_NVN_RES_CB` |

```sh
S2A_PORT_ALT=DM_NVN_RT_DEFER S2A_FRAMES_TSV=<局目錄>/frames.tsv <照常啟動遊戲>      # 宿主日誌存成 <局目錄>/host.log
python3 tools/port_ab.py alt DM_NVN_RT_DEFER <局目錄>…
```

**7. 收尾。** 有收益的改成缺省開並刪開關，沒收益的連優化一起刪；結果填進「效能 A/B」的表，再併進 `main`。

## `nvn_mtl.m` 的分塊

仍是同一個編譯單元，檔案級狀態共用；拆檔只解決「找得到、改得準」，不是獨立模組。每個檔案開頭寫了自己負責什麼。

| 檔案 | 內容 |
| --- | --- |
| `nvn_mtl.m` | 裝置與記憶體池、提交、屏障、繪製遍、著色器載入、參數區塊、繪製與派發、命令執行、上屏 |
| `nvn_texture.inc` | 客體貼圖 → Metal 貼圖：儲存、上傳、回寫 |
| `nvn_desc_pool.inc` | 貼圖 / 取樣器編號 → 物件 |
| `nvn_pool_tex.inc`、`nvn_pool_mark.h` | GPU 自己索引的貼圖池；什麼時候可以關讀取標記 |
| `nvn_variant.inc` | 著色器變體、`pso_desc` |
| `nvn_warm.inc` | 管線預熱 |
| `nvn_lookahead.inc`、`nvn_tile_merge.inc` | 提交內前視；兩遍合併 |
| `nvn_indirect.inc`、`nvn_clear.inc`、`nvn_occlusion.inc`、`nvn_texdump.inc` | 間接繪製；遍內清除；條件繪製與遮擋查詢；診斷輸出 |

- `.inc` 裡只給單測用的程式碼用 `#if NVN_MTL_IN_TEST`，不要寫 `__INCLUDE_LEVEL__`（`tests/nvn_src_test.py` 會擋）。
- 要按文字讀後端原始碼的工具用 `tools/nvn_src.py`，它把 `.inc` 展回原位。
- 下一步要把某塊變成獨立 `.m` 時，先從 `nvn_occlusion.inc`、`nvn_indirect.inc` 這種對外函式少的開始，而且要在能編譯的 Mac 上做。

## 效能 A/B

`python3 tools/port_ab.py list` 列出要判的開關。判法、每組為什麼要 4 局寫在腳本開頭。

有 `S2A_PRIVATE_TOOLS`（`entry_check` 所在目錄）時一條指令跑完，起點快照與手柄錄像的做法見 [對照局模板.md](对照局模板.md)：

```sh
python3 tools/port_ab.py run <款> <快照目錄> <手柄錄像.tsv@起始幀>
```

沒有時手動跑：同一地點、同一段路線，關 / 開交替各 4 局，每局帶 `S2A_FRAMES_TSV=<局目錄>/frames.tsv`，宿主日誌存成 `<局目錄>/host.log`，再判：

```sh
python3 tools/port_ab.py judge DM_NVN_PRIM_LATE --off off1 off2 off3 off4 --on on1 on2 on3 on4 --frames 600-2400
```

| 開關 | 要挑什麼場景 | 讀數 | 結論 |
| --- | --- | --- | --- |
| `DM_NVN_POOL_MARK_SKIP` | 大量貼圖池片元 | 2026-12-31、M1 Pro：幀間隔 p50 21.02–21.25 → 19.57–19.82 ms，GPU p50 16.97 → 15.55 ms（局數未記，要照新判法補） | 待補 |
| `DM_NVN_PRIM_LATE` | 多個繪製遍用 `ORDER_PRIMITIVES` | 未運行 | 未判 |
| `DM_NVN_MDI_ICB` | 間接計數繪製很多 | 未運行 | 未判 |
| `DM_NVN_FDPOS` | 全螢幕後處理多、記憶體頻寬緊 | 未運行 | 未判 |
| `DM_NVN_DLSS_QUEUE` | 第二代主機的遊戲、有用時域超分的場景；缺省關，「開」組是 1 | 未運行（nxnative 在 M5 Max 讀到同步提交佔 1.1–1.6 ms） | 未判 |
| `DM_NVN_RES_CB` | 16 GB 以下的機器、記憶體吃緊的遊戲；缺省關，「開」組是 1。每次都重開遊戲，各至少 10 次，逐次看，不只比平均 | 未運行（nxnative 在 M4 16 GB：慢啟動 10/20 → 0/20） | 未判 |
| `DM_NVN_RES_TMP` | 邊跑邊載入貼圖、會卡一下的路線；缺省關。先用 `DM_NVN_RC_LOG=1` 看卡頓幀有沒有對上 1 ms 以上的 commit | 未運行 | 未判 |
| `DM_NVN_RES_TBUF` | 每幀新建緩衝貼圖的遊戲；缺省關。日誌先看 `buffer views left to their buffer` 是不是夠多 | 未運行（nxnative 在 M4 Pro：駐留 commit 每 300 幀 3.97 → 0.39 ms） | 未判 |
| `DM_NVN_PKG_RECYCLE` | 每幀重建貼圖物件的遊戲（駐留統計行 `removed N` 每 300 幀數百次以上）；缺省關 | 未運行 | 未判 |
| `DM_NVN_NOLOAD_DS` | 掛著深度卻不測試的遍很多、畫完才整張清深度的遊戲；缺省關。看 `depth / stencil not loaded` 的張數與 MB，有省才量時間 | 未運行（nxnative 一款遊戲 −9.8 MB/幀） | 未判 |
| `DM_NVN_RT_DEFER` | 每幀遍數多、常常換目標又換回來的遊戲；缺省關。日誌先看有沒有 `held target switch`，再看每幀遍數 | 未運行 | 未判 |
| `DM_NVN_CLEAR_TEX_FOLD` | 每幀用 ClearTexture 清渲染目標的遊戲；缺省關。日誌先看有沒有 `texture clear held` | 未運行 | 未判 |
| `S2A_YIELD_PRI` | 整機 CPU 被其他程式占滿 | 未運行 | 未判 |
| `S2A_LOCK_SPIN` | 多執行緒爭鎖；數值 0 / 20 | 未運行 | 未判 |
| `S2A_DSH_HALF2` | 改值後要重譯著色器；只能用 `judge` | 未運行 | 未判 |

判成「刪除」的，把開關、那條優化和登記表的列一起刪；判成「保留」的，刪開關和列，留優化。

## 下一步的取捨

### 第一性原理拆解

1. **本質上要證明什麼**：同一段遊戲畫面，在 Mac / iPhone 上畫得跟主機一樣，而且每幀更快。程式碼移了幾項不算數。
2. **哪些步驟是本質需要的**：改一處、編譯、跑碰得到那一處的單測、在真機同一段路線量前後差。掃描 nxnative、寫盤點表、開關長期留著、派工到別台機器的門禁，都是習慣或多人團隊留下的。
3. **習慣原本在防什麼**：開關防「移植有害又退不回去」，現在一筆提交就能還原，開關只在 A/B 判完之前有用。派機器的門禁防多人同時合入互相弄壞，現在只有一條開發線。盤點表防重複掃描，留掃描終點和「不移的理由」就夠。
4. **最短路徑**：Mac 上一次做完「基準 → 分支單測 → 兩個平台產物 → 8 個開關逐項 A/B → 刪開關」。少掉的是每移一批就交接一次；仍然足夠，因為每段都是獨立提交，紅了可以二分。
5. **更靠近真實結果的起點**：先在 Mac 錄玩家真的覺得慢的場景，看時間花在哪，再決定移什麼；不要從 nxnative 的提交清單開始。
6. **「做不到」哪些有證據**

   | 判斷 | 依據 | 一小時內的最小實驗 |
   | --- | --- | --- |
   | Windows 編不了 Metal 後端 | 有證據：沒有 Apple SDK | — |
   | MetalFX 獨立佇列會變快 | 推理，加上別的機型的讀數 | `nvn_dlss_queue` 單測過了之後，一個有時域超分的場景各跑 4 局 |
   | 空的拷貝編碼器排得住 MetalFX 前後 | 有證據（M1 Pro）：同一支單測開關設 0，12 輪顏色全對；別的晶片沒量 | — |
   | `.inc` 變成獨立 `.m` 會拖慢熱路徑 | 推理 | 只搬 `nvn_occlusion.inc`，同一段錄影比回放執行緒的 CPU 時間 |
   | 7 個缺省開著的開關都有好處 | 只有 `DM_NVN_POOL_MARK_SKIP` 有讀數 | `port_ab.py run`，一個開關 8 局 |

7. **最多的等待在哪**：在「等 Mac」。這個分支 8 段裡有 6 段、8 個開關裡有 7 個，都停在沒有 Mac 讀數。排第二的是自動流程：`android-vk` 最近 5 次全部在 30 分鐘上限被取消，一次結論都沒有。結構性的改法是把判斷邏輯搬進純 C 標頭（`nvn_pool_mark.h` 的 267 項檢查在任何機器上不到一秒），讓需要 Mac 的只剩真正呼叫 Metal 的部分。

### 剃刀審計

直接刪（動手前逐項確認；`android-vk.yml` 的每日定時已刪，併進 `main` 後才生效，要全量跑時手動觸發）：

| 項目 | 為什麼不需要 |
| --- | --- |
| 門禁裡派到別台機器、合入列車、排隊令牌的部分（`tools/` 有 184 支腳本提到，`tests/` 約 33 支單測只測這套） | 防的是多人多機同時合入；本倉庫沒有那些機器 |
| A/B 判完的移植開關，連同登記表的列 | 判完之後只剩多一條沒人走的路徑 |
| 只在程式碼裡出現的環境開關（宿主與後端共 444 個，其中 203 個在文檔、測試、工具裡都找不到名字） | 沒有人知道要去設它。很多是診斷輸出，每次改到那一塊時順手判一批，不要一次全刪 |

合併：

| 項目 | 併到哪裡 |
| --- | --- |
| 本文與 `nxnative-port-plan.md` | Mac 驗完後，留下的理由寫回程式碼註解，兩份一起刪，只留掃描終點和「不移的理由」 |
| `graphics/nvn/tests` 的 45 支變異測試（4,933 行；判紅共用 `mut_red.py` 的只有 15 支，編譯與替換各寫各的） | 一支執行器加一張「檔案、原文、改成什麼」的表；負對照本身要留 |
| 其餘還在用的環境開關 | 併進 `s2a_port_sw.h` 同一種登記表，起局日誌一行看完 |

保留：

| 項目 | 防住了什麼 |
| --- | --- |
| 連正式原始碼的單測與負對照 | 測試寫了卻測不到東西 |
| `mtl4_ratchet.py` | 這次擋下 11 處繞過包裝直接用 Metal 4 型別 |
| `public_repo_scan.py` | 遊戲檔、金鑰、個資進公開倉庫 |
| `layer_map.py` | 新檔沒有歸屬、跨層引用 |
| 移植開關登記表與「每組至少 4 局」 | 兩組其實相同卻判成有差：每組 2 局時機率三分之一 |
| 每段獨立提交並推送 | 換機器接不上、紅了找不到是哪一段 |

`public_repo_scan.py --base origin/main` 在這個分支會報 116 處 `compliance_copy`：逐行核對過，全是 `nvn_mtl.m` 原樣搬到 `.inc` 的舊行，沒有新增文字。

## Mac 驗證結果（2027-01-01，Apple M1 Pro、16 GB、macOS 27.3.1）

- `make -C graphics/nvn mac ios` 與 `make S2A_CS=1 S2A_MAC_FRONTEND=1 host` 編成。沒有 iPhone 測試，iOS 只驗到編得過。
- 單測 365 支：基準 `655df3298` 紅 3 支，分支紅的是同樣 3 支（`tests/nvn_mac_baseline.tsv`），沒有新紅。整輪之後只再改 `dlss_q_drain` 的等待包裝和測試，重跑了受影響的幾支，沒有再跑整輪。
- 還沒做：開遊戲實玩；8 個開關的效能 A/B。

編譯和執行時才露出來、已修好的：

| 問題 | 原因 | 修法 |
| --- | --- | --- |
| 後端初始化就 trap | 系統設 `feedbackQueue` 時不加引用，`MTL4CommandQueueDescriptor` 釋放時卻多放一次；抽成 `m4_queue_new` 後每建一條佇列多放一次，第二條就放光 | 描述子只建一份、不釋放 |
| `nvn_dlss.inc` 編不過 | 對無型別的 `id` 呼叫 `reset`，SDK 裡有多個同名方法 | 走 `m4_begin_on`，並補系統版本守衛 |
| `dlss_q_drain` 持核等待 | 直接 `dispatch_sync`，`hlock_lint` 擋下 | `hl_dispatch_sync` |
| 部分單測連結不到符號 | `weak_link_decl.py` 只掃 `.m` / `.c`，登記行隨拆檔進了 `.inc` | 一起掃 `.inc` |
| `avail_ratchet`、`nvn_addr_adhoc`、`nvn_warm_fb` 紅 | 基線按檔名記；測試只讀 `nvn_mtl.m` 的文字 | 基線改檔名（逐符號總數 260，與基準相同）；測試連 `.inc` 一起讀 |
| `port_ab_test` 紅 | macOS 的 `git grep -E` 不認 `\w` | 改成字元集 |
| `nvn_mac_tests.sh` 漏跑 26 支、誤報 1 支 | 拿 `.mk` 檔名當單測名 | 取 `.mk` 裡的目標名 |

基準就紅、與這個分支無關：`nvn_mtl_keepopt` 與 `nvn_rscale`（抓圖顏色差 3–4 階）、`nvn_size_abi`（`tests/direct_resolution_assets/Program.cs` 第 112 行少 `ref`，編不過）；腳本檢查 `ampere_isa`（MSL 摘要不同）、`layer_edge`（2 條分層邊未登記）、`present_settings_env`（編譯那項）。沒跑：`android_runtime_build`、`direct_vk_stage1`、`android_vk_*`（本機沒有安卓 NDK 29.0.14206865）、`present_settings_test`（讀數受顯示器狀態影響）。

## 驗證限制


這份工作先在沒有 Mac 的 Windows 上做，之後在 Mac 上補驗，結果見上一節。

「語法比對」指：用 clang 22 加自製的 Metal 替身標頭，對 `655df3298` 和目前的 `nvn_mtl.m` 各做一次 `-fsyntax-only`，比較兩邊的診斷訊息。替身不完整，兩邊都有同一批假錯誤；能抓到打錯的名字、少掉的宣告、型別不符，抓不到 Metal API 用錯和執行期行為。

在 `655df3298` 上就紅的四支已修好，在 Windows 上全過，Mac 上也全過：

| 檢查 | 原因 | 修法 |
| --- | --- | --- |
| `caps_apple_compat_test` | 夾具在 Windows 寫成 CRLF，雜湊就變了 | 夾具按位元組寫；黃金值沒動 |
| `stage_keys_test.sh` 五項 | `tools/stage_inputs.py` 在 Windows 產生反斜線路徑，閉包是空的（第 ① 項因此空過）；複製出去的系統指令找不到自己的庫 | 倉庫路徑一律用 `/`；指令改用轉發腳本 |
| `graphics_hook_only_test.sh` 的 `inputs track_net` | `csproj_pfx` 同樣產生反斜線 | 一律用 `/` |
| `nvn_cover_table.py --check` | 真的過期：名字表 570 → 779，產生器也沒讀 `nvn2_cmd.h` 的 4 個操作碼，而且沒有測試會跑它 | 補讀標頭、重新產生、接進 `tests/nvn_src_test.sh`；舊的 570 個名字都在，分類有 3 個變動，都是往已實現走 |

`nvn_mtl_view_test.sh` 和 `gate_route_test.sh` 在 Windows 上做不了，在 Mac 上全過。

拆出去的 `.inc` 已加進 `graphics/gate.sh` 的 `NVN_MTL_SRC`，改到它們和改 `nvn_mtl.m` 選中同一批檢查；之後再拆要補進去，`tests/nvn_src_test.py` 會擋漏列。
