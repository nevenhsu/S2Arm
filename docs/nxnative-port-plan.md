# nxnative → S2Arm Mac / iOS 遊戲優化整合計畫與共用進度帳

> **跨機器／跨 AI 共用文檔**：本檔只記「從 nxnative 移植了什麼、還有什麼能移」。2027-01-01 起上游 S2Arm 已不再維護，開發與測試一律以 `nevenhsu/S2Arm`（`origin`）為準，不再同步上游。
> **進行中的重構與 Mac 交接**看 [nvn-modules-plan.md](nvn-modules-plan.md)，從那份開始讀。

## 1. 基準資訊與下次增量起點

| 項目 | 值 | 備註 |
| --- | --- | --- |
| 個人 `S2Arm` 倉庫（`origin`） | `https://github.com/nevenhsu/S2Arm` | 唯一的開發倉庫；新工作從 `origin/main` 開分支 |
| 來源 `nxnative` 倉庫 | `https://github.com/seedds/nxnative` | 另一台電腦可自行 clone 到 `<NXNATIVE_DIR>` |
| 本次掃描起點（同源分叉點） | `86d9ba123967cfe520e556e882dcd4e0ef7ba272`（2026-10-23） | 記載於 `graphics/nvn/SOURCE.sha256` |
| 本次掃描終點（Watermark） | **`5cefc6342`**（2027-01-02） | 已掃 10/23→11/27（2,166 筆）＋ 11/27→12/31（2,264 筆）＋ `28ae8bfb8`→`a6d34a0d8` 增量（4 筆相關，見 C 區末）＋至 `7e2b0d48e`（3 筆：崩潰紀錄、測試、OpenGL 混合，皆非效能項，未移）＋ `7e2b0d48e`→`155bc624b`（僅遊戲設定，無通用 Mac 優化）＋ `155bc624b`→`b70d5eefa`（11 筆，見第 5 節）＋ `b70d5eefa`→`5cefc6342`（62 筆，逐筆判斷見 D7） |
| `s2arm` 基準提交 | `origin/main` @ `6d823e7a4`（2027-01-02） | 已含 `dev/nvn-modules` 的全部移植項 |
| 目前開發分支 | **`dev/nvn-residency`** | 從 `origin/main` @ `6d823e7a4` 開出；`dev/nvn-modules`、`self-pack/nxnative-opt` 都已併入 `main`，不再使用 |

**下次增量掃描指令**（不必從頭掃，只看 Watermark 之後的新提交）：

```sh
git -C <NXNATIVE_DIR> pull --ff-only
git -C <NXNATIVE_DIR> log --oneline 5cefc6342..HEAD -- \
  dm/third_party/ryujinx/src/Ryujinx.Graphics.Shader/ \
  dm/gfx/nvn/ \
  dm/gfx/msl/ \
  dm/host/hle_thread.c \
  dm/host/hle_svc.c \
  dm/host/pad_jc1.h \
  dm/host/hle_hid.c
```

---

## 2. 整合範圍原則與 Commit 規範

1. **整合範圍原則**：凡與 Mac / iOS 實際跑遊戲有關的優化一律納入評估與整合，**不只限於純微基準 FPS**，涵蓋：
   - GPU / CPU 幀時間與卡頓（執行緒鎖/排程、NVN/Metal replay、TBDR load/store、著色器翻譯優化）
   - 動態解析度穩定、畫面品質濾波、全螢幕顯示與呈現節拍
   - 著色器編譯補齊（例如 16 KB payload spill、interlock、格式/遮罩相容性）
   - 記憶體壓力 / 載入速度 / 控制器體感與輸入修正
2. **邏輯 Commit 規範**：
   - 每個獨立優化一個乾淨的邏輯 commit，解決與 `s2arm` 的架構差異與衝突，方便 bisect 或單獨移除。
   - **禁止**在 commit message、程式註解或文件裡寫出具體遊戲名稱或特定主機商標字樣（遵守專案規範）。
   - 修改 `compat/tree/src/Ryujinx.Graphics.Shader/` 後，最後單獨一個 commit 重出 `translator/dmsh_xlate_bin/`、`translator/dmsh_chain.lock`、`graphics/nvn/gfx/nvn/dmsh_chain.h`。
3. **共用進度更新**：每完成一批移植並通過編譯，務必更新本檔（`docs/nxnative-port-plan.md`）的狀態欄、commit SHA、Watermark 與第 5 節進度日誌，一起 push 到目前開發分支。

---

## 3. 候選優化盤點總表（2026-10-23 → 2026-12-31）

狀態代碼：`DONE`（已提交）｜`TODO`（優先待做）｜`DEFER`（二期/需深查）｜`SKIP`（已有等效或不適用）

**`DONE*`＝在 Windows 上寫成。2026-12-31 已在 Mac 上編譯並過單測（第 5 節），但除了貼圖池標記以外，都還沒有開／關對照的效能讀數。**

### A. 第一批核心效能優化（A1–A5 已完成；A6–A7 留待二期）

| 序號 | 邏輯 Commit | `nxnative` 提交 | 日期 | 目標 `s2arm` 路徑 | 生效層 | 狀態 | 說明與注意 |
| --- | --- | --- | --- | --- | --- | --- | --- |
| A1 | `perf(nvn): skip empty direct draws and zero-byte buffer copies` | `816889e5` (#3407) | 11-27 | `graphics/nvn/gfx/nvn/nvn_mtl.m` | 宿主（立即） | `DONE` (`a63468fa4`) | `mtl_sub_copy` 補 `if (!n) return;`；空直接 draw（`count <= 0` 且非 indirect/tfc）提早返回。`dispatch()` 在 `s2arm` 已有空 grid 處理並保留 `rp_flush()` 故未動。 |
| A2 | `perf(thread): poll contended ArbitrateLock briefly before sleeping` | `319ec4bdd` (#4453) | 12-26 | `runtime/src/thread.c` | 宿主（立即） | `DONE` (`85d9d978b`) | `ArbitrateLock`（0x1A）進 `G`/condvar 前短自旋最多 20 µs（`S2A_LOCK_SPIN` 可調），帶 2-way owner 快取與 `g_thr_epoch` 失效；已避開同核交接、單核綁定對（相容 Apple `held_core`）、確定性模式、自鎖與已退出 owner。 |
| A3 | `perf(shader): fold constant branches and prune unreachable blocks` | `45c10a737` | 12-25 | `compat/tree/src/Ryujinx.Graphics.Shader/Translation/Optimizations/Optimizer.cs`、`IntermediateRepresentation/PhiNode.cs`、`TransformContext.cs`、`TranslatorContext.cs` | 翻譯器（重譯） | `DONE` (`e9be7e0a8`) | 新增 `Optimizer.FoldConstantBranches` 與 `PhiNode.RetainBlocks`，摺疊常數條件分支、裁剪死區塊與無效 phi、重算支配樹，並將壓縮後的 `context.Blocks` 傳給 `S2AStripStorageStores`。 |
| A4 | `perf(shader): fold constant-selector PRMT and FMNMX abs idioms` | `ae9510146`（PRMT）、`a2e949f67`（#4093 FMNMX） | 12-31 / 12-15 | `compat/tree/src/Ryujinx.Graphics.Shader/Instructions/InstEmitBitfield.cs`、`InstEmitAmpereAlu.cs`、`InstEmitFloatMinMax.cs` | 翻譯器（重譯） | `DONE` (`3eabeac12`) | Maxwell + Ampere 常數 selector `PRMT` 共用 `EmitConstPrmt`（shift+mask 分組與常數摺疊）；`EmitFPMinMaxFolded` 摺疊 `FMNMX(x,x)→x`、`FMNMX(x,-x)→±abs(x)` 與常數 predicate。 |
| A5 | `perf(shader): lower constant-lane quad SHFL to native quad ops` | `11c9ed572` (#4116) | 12-16 | `compat/tree/src/Ryujinx.Graphics.Shader/Translation/Transforms/ShufflePass.cs`、`CodeGen/Spirv/Instructions.cs`、`Instruction.cs`、`InstructionInfo.cs` | 翻譯器（重譯） | `DONE` (`45de315f8`) | 常數 lane 的 quad `SHFL.IDX`/`SHFL.BFLY` 直接轉 `OpGroupNonUniformQuadBroadcast`/`Swap`（MSL `quad_broadcast`/`quad_shuffle_xor`）；已守衛 `S2AWarpLanes >= 4` 與 `SingleLane(context)` 相容 `c565314e6`。 |
| A6 | `perf(shader): native half2 ops and FTZ/NaN elision` | `b39bfa851` | 12-25 | `compat/tree/src/Ryujinx.Graphics.Shader/` | 翻譯器（重譯） | `DONE*` (`ed69362e8`、`c10cd12ec`、`04cb07195`) | 拆成三筆：① 省略已被比較吃掉的 FTZ；② 原生 `half2`（**預設關**，`S2A_DSH_HALF2=1` 開）；③ 取樣座標 NaN 檢查省略與共用。C# 已在 Windows 編譯並用隨機程式與基線對拍，①③ 無錯值差異，② 僅末位／零號差。開 ② 前要在 Mac GPU 驗證，且 `IntOutputs` 尚不認 `half2`。未移：signed-zero 展開（`s2arm` 的 FMNMX 沒有這段）、STG 合併（與上游 PR #3418 衝突）。 |
| A7 | `perf(nvn): elide unused depth loads and route inline updates through arena` | `0c2e1b448`、`1c623e9c0` | 12-29 | `graphics/nvn/gfx/nvn/nvn_mtl.m` | 宿主（立即） | 部分 `DONE*` (`15ba9b25f`)，其餘 `DEFER` | 已移：深度／模板「這次繪製改不改得了內容」的判定（`1c623e9c0`），少寫回未變的附件。未移：① inline update 改走 arena：`s2arm` 會分段提交，段完成就收回 arena 塊，後段仍可能讀前段的延後更新，直接照搬會讀到被重用的記憶體；② `ALWAYS && !dw` 略過深度載入：附掛判定（`pass_ds_need`）與接續判定（`draw()` 內 `S.ds.dt` 數處）要同批改，需能在 GPU 上驗；③ uniform bitmap 錨定：`s2arm` 用自己的索引。 |

### B. 動態解析度 / 畫質 / 著色器編譯補齊 / 渲染與體感體驗優化（C1–C10 已逐項處理）

| 序號 | 邏輯 Commit 規劃 | `nxnative` 提交 | 日期 | 目標 `s2arm` 路徑 | 生效層 | 狀態 | 說明與效益 |
| --- | --- | --- | --- | --- | --- | --- | --- |
| C1 | `perf(nvn): report timestamps on one GPU timeline to prevent false dynamic-res drops` | `c4aa24c57` (PR #2491) | 11-18 | `graphics/nvn/gfx/nvn/nvn_mtl.m` | 宿主（立即） | `DONE*` (`ba11ae2de`) | GPU 等宿主翻譯的空檔不計入時間戳回報。只作用於 profile 設 `gpu_timestamps segment` 的遊戲；沒有就緒時刻、GPU 側等待、前一筆未回報、第二佇列片段一律保守不挪。`t_nvn_cut_busy.m` ⑧ 加了五組手算案例。 |
| C2 | `fix(nvn): enforce Metal whole writeMask on RGB9E5Float attachments` | `9404c516c` | 12-30 | `graphics/nvn/gfx/nvn/nvn_mtl.m` | 宿主（立即） | `DONE*` (`ba288a38f`) | 三處 PSO 建立點共用 `mtl_color_write_mask`；`graphics/metal/gal_state.m` 早有同等處理故不動。`gal_pass.m:621` 是否需要未確認。 |
| C3 | `feat(nvn): filter minified presents with a separable tent kernel` | `fb3ca11af` | 11-25 | `graphics/nvn/gfx/nvn/nvn_mtl.m` | 宿主（立即） | `DONE*` (`e0e308f17`) | 可分離三角濾波，縮小 2:1 內每軸最多 3 次取樣；沒縮小、最近鄰與補幀路徑維持單次取樣（補幀混用兩種濾波會閃）。取樣配對已與精確模型對過；`t_present_aspect.m` ④ 加了期望值。 |
| C4 | `feat(shader): spill task shader payloads past Metal 16 KB through device buffer` | `acbb26c37` (PR #2264) | 11-23 | `compat/tree/src/Ryujinx.Graphics.Shader/`、`graphics/nvn/gfx/nvn/nvn_geometry.inc` | 翻譯器 + 宿主 | `SKIP` | **先前「確認沒有」是誤判**：`s2arm` 已有等效的 payload 中轉（`graphics/tools/direct/dsh/MeshStage.cs` 的 `Relay`、`nvn_geometry.inc` 的中轉緩衝）。 |
| C5 | `fix(nvn): limit fullscreen drawables to native display size` | `78fde7f1e` (PR #4102) | 12-15 | `graphics/nvn/gfx/nvn/nvn_mtl.m` / `platform/` | 宿主（立即） | `DONE*` (`c515b922b`) | 改在 `macos/front_mac.m` 的 `-layout`；全螢幕且 HiDPI 時按面板原生像素等比縮小，`S2A_OUT_W/H` 固定尺寸優先。純 C 判定在 `macos/drawable_fit.h`，單測 `native-test-drawable_fit`。 |
| C6 | `fix(hid): original controller still-offset calibration and assignment fixes` | `a3b5230f2` (PR #2594)、`65df253d0` (PR #4210) | 11-18 / 12-19 | `runtime/src/pad.c` / `platform/` | 宿主（立即） | `DEFER` | 體感控制器靜止零偏自學習與配對 / `SwapNpadAssignment` 修正；需先對照 `s2arm` 現有控制器驅動架構再評估。 |
| C7 | `perf(nvn): hash writable texture edge pages in eight lanes` | `7a2c6988c` (#4447) | 12-25 | `graphics/nvn/gfx/nvn/nvn_mtl.m` / `nvn_dirty.c` | 宿主（立即） | `SKIP` | 不適用：`s2arm` 以頁面寫入追蹤判斷貼圖變更，沒有每次提交的邊界頁雜湊。 |
| C8 | `perf(nvn): flush aliases only on aliased writes & 75% residency RT sweep` | `31c4b2020`、`eeb4d2e2d` | 12-08 / 12-27 | `graphics/nvn/gfx/nvn/nvn_mtl.m` | 宿主（立即） | `DEFER` | ① `s2arm` 的寬鬆屏障只用 `VisibilityOptionDevice`，沒有來源要收窄的 alias flush，無對應開銷可省；若日後驗出 alias 可見性問題再看。② `s2arm` 沒有 `tu_pass`／分級常駐壓力，回收走自己的 `tex_idle_reclaim` 預算；是否加「75% 就快掃被覆寫 RT」要在 8 GB 機上量。 |
| C9 | `perf(shader): fold constant subgroup shuffles in mesh shaders` | `fdf4416bd` | 12-09 | `compat/tree/src/Ryujinx.Graphics.Shader/`、`translator/` | 翻譯器（重譯） | `DONE` (`9133bb03d`) | 落點是 `graphics/tools/direct/dsh/Dsh.cs`（MSL 後處理），用途其實是避開 M1/M2 mesh 後端建管線崩潰。已在 Windows 編譯並測試：18 例手寫期望全過，與來源原函式 20,000 組隨機輸入逐字相同。會改變鏈指紋。 |
| C10 | `perf(nvn): swapchain oldest-active acquire & external fullscreen present queue` | `8bd608faa` (#4290)、`ad0445be2`、`2d0487121` (#4445) | 12-13 ~ 12-25 | `graphics/nvn/gfx/nvn/nvn_mtl.m`、`runtime/src/thread.c` | 宿主（立即） | 部分 `DONE*` (`24aa5e814`) | 已移 yield 保留優先權（`S2A_YIELD_PRI=0` 退回舊行為）。`8bd608faa`：`SKIP`，`s2arm` 的 `AcquireTexture` 以租約避免交出在屏圖。`ad0445be2`：`DEFER`，它是「獨立上屏佇列」的自動啟用，`s2arm` 沒有該佇列，須先移植整套。 |

### C. 更多二期候選（逐項對照 `s2arm` diff 後擇優移植）

| `nxnative` 提交 | 日期 | 主題 | 狀態 | 備註 |
| --- | --- | --- | --- | --- |
| `7973a32a1` (#4741) | 12-31 | `chain/xlate`: NVN2 內聯 fragment shader interlock 轉 Metal raster order groups | `DONE*` (`873315550`) | 片元互鎖（內嵌與呼叫兩種寫法）改成 raster order group。翻譯成 SPIR-V 已測，未動到互鎖的 258 例逐位元組相同；MSL 未編譯。 |
| `46b5a3bb2` (#4740) | 12-31 | `chain`: sparse storage helper 超過 400 次呼叫改 `noinline` | `SKIP` | 不適用：`s2arm` 的鏈沒有 `dmsh_sparse_storage_*` helper。 |
| `ae9510146`（SSBO LICM） | 12-31 | `GlobalToStorage`: 迴圈外提唯讀 SSBO/CB 基底指標 DAG | `DEFER` | 需核對與 `self_prs.tsv` `#3418`/`#3449` 在 `GlobalToStorage.cs` 的合併關係。 |
| `209da1545` | 12-30 | `nvn/mtl`: color clean-clear 省略、`bind_stages` 雜湊快取、全螢幕覆蓋載入省略 | `DEFER` | `s2arm` 已有載入前瞻（`noload_writes`）與寫回前瞻索引（`g_sdx`）；其餘（clean-clear 省略、全螢幕覆蓋省略）需 GPU 測試。 |
| `6ad97d093` | 12-26 | `nvn/mtl`: mipmap copy 合併、減少 `args_dirty_all`、帶寬感知 pass split | `DEFER` | 拆出 `args_dirty_all` 與 `copy_t2t_mip_batch`（不要移 `MTLQ2` 部分）。 |
| `b199ddb26` | 12-25 | `gfx/nvn`: SIMDgroup 向量化 `prim_restart` / `dm_tess_expand` / `fgwarp` Metal kernel | `DEFER` | 對照 `s2arm` 對應的 Metal kernel 檔案。 |
| `ab0365ed7` | 12-24 | `host/memory`: iOS `DM_GUEST_FILE` 空間充裕時跳過 `mincore()` 掃描 | `DEFER` | iOS 專用，對照 `runtime/src/svc_mem.c`。 |
| `7ce52bbc0` | 12-23 | `host/thread`: 20 µs 短睡死區改直呼 `nanosleep` + 4-slot yield backoff | `SKIP` | `s2arm` 的短睡走 kqueue 精確定時，沒有來源那個 20 µs 提早返回；yield 退避已用「同一呼叫點＋間隔」判輪，不靠簽章槽。 |
| `4e4d06cd1` (#4311) | 12-22 | `nvn/pass`: 跨 shader-cache barrier 外提 compute，減少陰影 pass 切斷 | `DEFER` | 逐 diff 比對：前提是 `cs_hoist_try`／`csh_dispatch_ahead`，`s2arm` 完全沒有計算外提。見 D5 第 4 項。 |
| `61b000a36` / `e227582a5` | 12-10 / 12-01 | `nvn/present`: ProMotion 全螢幕 60/30 fps 繞過 `CAMetalDisplayLink`；GPU 降頻拉升 | `DEFER` | 對照 `s2arm` `nvn_backend.h` 平台層節拍源。 |
| `409be941` (#1466) | 11-15 | `host/thread`: 釋放全域鎖 `G` 後再喚醒 condvar | `SKIP` | 已有等效：`wake_flush` 在放掉 `G` 之後才發宿主喚醒。 |
| `c409041e` / `43e816d8` / `736a2ecb` | 11-13 ~ 11-19 | `chain/translator`: shared-load fence 收窄、raw global 查表復用與縮短 | `DEFER` | 需先比對 `s2arm` `GlobalToStorage.cs` 及 `#3418`/`#3449`。 |
| `02ecfc7be` | 12-31 | `gfx/nvn`: ClearTexture 折疊、延後未用的目標切換、回放 CPU | `DONE*` | `DM_NVN_RT_DEFER`、`DM_NVN_CLEAR_TEX_FOLD`，都**Mac 缺省開**，未編譯未量測。回放 CPU 的部分見 D6 第 6 項。沒移：把連續幾張互不相干的清除合成一遍，只省開遍、不省附件流量 |
| `14aae4560` | 12-31 | `xlate`: raw gmem 基底 value-number 與區域內共用查表 | `DEFER` | 增量掃描新增。依賴 `UnifiedGmem`（見 D3 `a7d528c76`），須先決定是否移植該目錄。 |
| `5c583ffc0` | 12-31 | `gfx/gl`: 補齊 ASTC 尺寸與 GL 能力查詢 | `DEFER` | 增量掃描新增。只影響走 GL 的遊戲，需對照 `s2arm` 自己的 GL 層。 |
| `a6d34a0d8` | 12-31 | prewarm 清單 | `SKIP` | 增量掃描新增。來源專屬的預熱資料。 |

### D. 全遊戲通用高收益候選庫（從各類遊戲實測提煉出的通用 Mac / iOS 優化）

> 以下皆為從各類大型 3D / UE / 動作 / 開放世界 / 競速遊戲實測提煉出的**通用宿主與著色器優化**，無需按遊戲逐一指定，接手 AI 可按收益與衝突度批次整合。

#### D1. NVN Replay / 宿主 CPU 熱路徑加速（全遊戲立即受益）
| `nxnative` 提交 | 日期 | 主題 | 狀態 | 備註 |
| --- | --- | --- | --- | --- |
| `5a8368853` | 12-25 | `nvn: cut bindless replay overhead` | `DEFER` | `s2arm` 沒有 `encode_args_patch*`（參數塊就地修補）；要先引入該機制，非單點修改。 |
| `39162f35c` (#4357) | 12-24 | `nvn: accelerate replay pool lookup, arg patching and vis scans` | `DEFER` | 同上；`g_vbp`／`g_ibm` 也不存在。可獨立評估的只有 pool 查表 TLB。 |
| `4ceb4384a` | 12-24 | `nvn: add replay fast paths for format, hmap, sparse, pools, and checks` | 部分 `DONE*` (`354b8a911`) | 已移 16／24 位元組雜湊鍵按字比較（深度模板狀態鍵 24 位元組，每次繪製查）。格式查表與 pool 位址索引增量維護 `s2arm` 已有；sparse 邊界框未評估。 |
| `71acee9c0` (#4340) | 12-23 | `nvn: bound wide pend_last probes and preserve ubo_read cache` | `SKIP` | 已有等效：`g_pend_min/max` 包絡早退＋逐頁區段索引。 |
| `92e8db3f7` (#4364) | 12-23 | `nvn: lower gw_commit wide cutoff and coalesce spans` | `SKIP` | 已有等效：`GW_PAGES` 已是 64，寬寫入以區間記錄。相鄰區間合併未移。 |
| `b0ce0a639` | 12-25 | `host: guard gate fpcr/fpsr writes, fix now_ns init race, and hash wait buckets` | 部分 `DONE*` (`01e98b2fe`) | 已移 `fpcr`/`fpsr` 未變不寫。時基初始化 `s2arm` 是整個結構一次賦值，未改。wait buckets：`DEFER`，`g_wait` 牽涉存檔與凍結，要先量等待鏈長度。 |
| `63947bbe0` | 12-25 | `gfx/nvn: pack deferred encode records into word stream with IMP cache` | `DEFER` | 緊湊打包 deferred encode 紀錄＋ObjC IMP 快取（改動面較大）。 |
| `32ded3d2c` | 12-25 | `gfx/nvn: add VA directory for dirty tracking, streamline queue submit, and fuse mdx compute` | `DEFER` | VA 目錄加速 dirty 追蹤、精簡提交與融合 mdx compute。 |

#### D2. TBDR 頻寬、Pass 合併與 GPU 提交優化（3D 遊戲直接降 GPU 耗時）
| `nxnative` 提交 | 日期 | 主題 | 狀態 | 備註 |
| --- | --- | --- | --- | --- |
| `ae8be8fd1` | 12-30 | `nvn/mtl: coalesce across compute/syncs and trim image and PFV overhead` | `SKIP` | 逐 diff 比對：PFV latch 已有；跨佇列合併建在來源自己的提交結構上，不適用。 |
| `fd7f21648` | 12-30 | `gfx/nvn: release core on blocking waits, batch pool unreg, widen unused-load scan` | `SKIP` | 已有等效：虛擬核心讓出、`nvn_be_unreg_tex_range`、未讀附件不載入（`g_noload_mask`）。 |
| `65ef5cb16` | 12-27 | `gfx/nvn: elide unread/fullscreen loads, index sparse maps, reuse NVN2 arg blocks` | 部分 `DONE*` (`51e94e77e`) | 已移：第一筆畫滿整個目標時不載入舊內容，證明擴充到四邊形與著色器算出的位置（`DM_NVN_FDPOS=0` 關後者）。其餘（稀疏區間表、參數塊跨 pass 重用）結構不同未移。 |
| `ea18e49cd` | 12-28 | `host/nvn: optimize Unreal allocator CPU path and fullscreen stage-in pass load elision` | 部分 `DONE*` (`51e94e77e`) | 同上一列；配置器 CPU 路徑依賴來源的 HLE 結構，未移。 |
| `832bc7b1f` | 12-31 | `gfx/nvn: snapshot pre-fragment depth self-feedback and cache trst prescans` | `SKIP` | `s2arm` 前置階段讀自身深度本來就不拆 pass，移植反而多一次複製。這是正確性修正而非加速：Metal 不保證該讀取的內容，未見實際出錯；若在 Mac 上看到這類深度錯誤再移。 |
| `e586d8d42` | 12-28 | `gfx/nvn: GPU-encoded multi-draw ICB, trst prescan, and RT SBT pooling` | 部分 `DONE*` (`b8689faaa`) | 已移 GPU 編碼大量間接計數繪製（`DM_NVN_MDI_ICB=0` 關）。`trst`、光追 SBT 池在 `s2arm` 沒有對應物。 |
| `d3e1807f3` | 12-05 | `nvn/replay: cut mesh draw overhead` | 部分 `DONE*` (`b6b5e420e`) | 已移：同一個遮擋查詢槽只累加一次。其餘計數遮罩等 `s2arm` 已有。 |
| `e8c93b170` | 12-23 | `gfx/nvn: per-texture ReadTexels write fences and tessellation run hoisting` | `DEFER` | 逐貼圖 fence 要在所有寫入路徑掛鉤，漏一處就讀到舊資料；應在能編譯執行的 Mac 上做。 |

#### D3. 著色器邊界檢查特化與 2-Level gmem_map（GPU 著色器加速）
| `nxnative` 提交 | 日期 | 主題 | 狀態 | 備註 |
| --- | --- | --- | --- | --- |
| `a98616daf`、`52eda669a`、`d7e9b2c7b` | 12-18 ~ 12-27 | `dm_sb_fits` (FC 223): gate static storage-buffer bounds checks & hoist mesh function constants | `SKIP` | `s2arm` 的著色器沒有這個長度檢查，無可省略。 |
| `a7d528c76` | 12-24 | `gfx/nvn, dmsh: unified 2-level gmem_map directory and loop hoisting` | `DEFER` | `s2arm` 的 gmem 池表格式不同，要重做而非移植。 |

#### D4. 記憶體壓力與常駐管理（8 GB Mac / iPhone / iPad 防 OOM 與降卡頓）
| `nxnative` 提交 | 日期 | 主題 | 狀態 | 備註 |
| --- | --- | --- | --- | --- |
| `31410af68` (#4562) | 12-28 | `nvn/memory: count free pages once and release the host port` | `DONE*` (`663f4e13e`) | `s2arm` 同樣的問題在 `runtime/src/hostmem_apple.c`（pool 餘量判斷）與手機端探針，一併修正。Mac 可用記憶體讀數會變小（原本多報）。 |
| `913f7ca49`、`f924e9295` | 12-23 ~ 12-24 | `gfx/nvn: drain critical trims and evict live overwritten IMAGE/render targets` | `DEFER` | 記憶體常駐壓力下排空關鍵 trim 並驅逐已被覆寫的 IMAGE / RT 目標。 |
| `e238f9e64` | 12-28 | `nvn/mtl: split block-row gsb_temp_dst bands and isolate transient residency set` | `DEFER` | 切分 `gsb_temp_dst` 條帶並隔離暫態 residency set，防止 residency OOM。 |

#### D5. 全面重查（2026-12-31，涵蓋 Watermark 前所有標示效能收益的提交）

**本次補上**

| `nxnative` 提交 | 主題 | 狀態 | 備註 |
| --- | --- | --- | --- |
| `ffebfd593` (#1503) | 共享記憶體的位元組／半字寫入改成單次 Metal 寫入，不再跑比較交換迴圈 | `DONE*` (`9814969a4`) | 改寫文字測例 7/7 過；自製的位元組／半字寫入著色器經翻譯器確認輔助函式名稱保留；既有 258 例 SPIR-V 逐位元組不變；MSL 未編譯。主要影響網格著色器。Vulkan 路徑不變。 |
| `be4196e54`（屏障部分） | `ORDER_PRIMITIVES` 不再讓下一個 pass 的頂點工作整個等前一個 pass 的片段 | `DONE*` (`7f6ae4dd6`) | 只在前面沒有寫記憶體時延後，沒被證明安全的繪製仍會等。僅 Metal 4。`DM_NVN_PRIM_LATE=0` 關。迴圈護欄部分不適用。 |

**已有等效，不必移**：緩衝貼圖視圖共享（`0929dd69e`）、虛擬池二分查找（`f4392c29f` 的查找部分）、開 pass 時直接讀 tile（`854cdc0ba`）、有序不等比較（`bd0727334`）、dispatch 依範圍排序（`547c5db64`）、pool 標記用普通載入（`04811a634`）、可見性環（`b5150895f`）。

**`s2arm` 沒有、值得做，但要在 Mac 上做（依建議順序）**

1. **`c0fdbda57` 穩態關閉貼圖池讀取標記**（`DONE*`，`e26f6985e` / `dee6e1d6d`）。加上函數常量 218、PSO 鍵、渲染／網格／計算特化與預熱，開局及串流時保留標記、每 30 幀探測一次。`s2arm` 的原尺寸讀取與圖像寫入需要精確標記，因此保留這些原子操作。僅 Mac 可用 `DM_NVN_POOL_MARK_SKIP=1` 開啟，預設維持標記；有回收額度或貼圖預建／更新待辦時也保持標記。已註冊但首遇的貼圖仍可能要等探測幀，須在實玩跑動／轉鏡確認才可決定預設啟用。來源的 active-RT uncompressed alias 延後同步沒有相同的 `ua_prepare_bindless` 機制，未移植。來源 24.27 → 15.78 ms 為其自家實測，尚無本專案實玩數字。
2. **`9751ca41a`、`e99012d29` 等：把連續畫到同一貼圖不同層／面／級的 pass 合成一個分層 pass**（`sm_scan`、`fsm_plan`、`rg_plan`）。`s2arm` 沒有。改動大，牽涉管線建立與 vertex amplification。
3. **`c0e1cb61e` 深度快照只複製用到的範圍**、WriteTexels 分段。
4. **計算外提**（`cs_hoist_try` 系列，含 `4e4d06cd1`）。範圍判錯會改變讀寫順序。
5. **幾何著色器批次轉網格**。`s2arm` 已有自己的幾何連段，先量是否仍是瓶頸。

**不做**：光線追蹤屬新增功能，不用它的遊戲不會變快。`1de6f8f48`（巢狀延後釋放提早一次提交）只省少量記憶體，但 `s2arm` 的內層貼圖可能仍被較新的提交使用，不移。

**只讀過提交說明、未逐行對照**：`c3fb27969`、`83493e948`、`c4c63f588`、`8653238e8`、`6ad97d093`、`209da1545`、`b199ddb26`、`ffb06d603`、`992245621`、`3ace3df33`、`50f80dc40`、`d78add2f3`、`b57b457cf`、`9164462f1`，以及呈現節拍類 `650aeb8f4`、`972f59a95`、`4d207f338`、`61e97458d`、`60284e790`。

#### D6. 2027-01-02 新增：按「現在卡在哪」排的四項

來源混合：`83a74d7dd`、`e238f9e64`、`02ecfc7be` 在先前掃過的範圍裡、這次重新判斷，其餘來自 `b70d5eefa` 之後；後者的逐筆判斷見 D7。表裡的讀數都是 nxnative 在別的機型、別的遊戲上量的，本倉庫還沒量。

| 順序 | `nxnative` 提交 | 做什麼 | 來源讀數 | 狀態 | 本倉庫的情況與下一步 |
| --- | --- | --- | --- | --- | --- |
| 1 | `83a74d7dd`（PR #2715）、後續 `5f0c79dd1` | 駐留集由每個命令緩衝指名，不掛在佇列上 | M4 16 GB：掛佇列時 20 次啟動有 10 次掉進慢狀態（其中 9 次 22.8–36.1 fps），逐個指名時 0/20（54.1–56.0 fps）；M2：5/5 對 0/4。每次指名約 0.7 µs。原因不明 | `DONE*`（開關 `DM_NVN_RES_CB`，**Mac 缺省開**） | 覆蓋全部 Metal 4 命令緩衝、舊佇列、稀疏上傳、MetalFX 佇列、上屏與補幀。Metal 3 不變。單測 `nvn_res_cb`。Mac 上先過單測再量，判法見下 |
| 2 | `76d0dcd35`、`5a2455986`（貼圖回收池部分）、`e238f9e64` | 減少貼圖上傳造成的駐留集進出 | 駐留集 commit 每 300 幀 1,685.9 → 9.9–15.5 ms；回收池讓 commit 600 → 0–2 次 | 短命緩衝的獨立駐留集 `DONE*`（`DM_NVN_RES_TMP`，**Mac 缺省開**）；回收池 `DONE*`（`DM_NVN_PKG_RECYCLE`，**Mac 缺省開**） | 本倉庫每次從大池上傳貼圖都建一個零拷貝緩衝、加進駐留集、之後再移出（`nvn_texture.inc`）。「貼圖上傳後那一下卡頓來自這裡」只是推理。先用 `DM_NVN_RC_LOG=1` 跑一段會卡的路線：卡頓幀沒有對上長的 commit，這兩個開關就不用開、也不留。來源的回收池直接把退役的貼圖物件給下一個序號，靠它的擁有者登記證明沒人還拿著；本倉庫沒有那份登記，改成只重用底下的堆（`rh_place_cap`），舊貼圖最後一個引用消失才放回。`76d0dcd35` 改的是回寫路徑，不能直接搬 |
| 3 | `5a2455986`（深度部分）、`02ecfc7be` | 減少繪製遍切換與附件讀回 | 整張清掉時省深度讀回 −9.8 MB/幀；清除合併加延後切換 599 → 409 MB/幀，GPU 8.53 → 8.01 ms（含同批其他改動） | `DONE*` | 深度部分 `DONE*`（`DM_NVN_NOLOAD_DS`，**Mac 缺省開**）：原本只有顏色會免載入，`ds_scan` 又只在 `DM_NVN_TBDR=1` 時跑，所以把深度、模板併進 `pass_color_unwritten`。延後換目標（`DM_NVN_RT_DEFER`）和貼圖清除併入下一遍（`DM_NVN_CLEAR_TEX_FOLD`）也寫好了，**Mac 缺省開**。三個都沒編譯、沒量。`DM_NVN_UNBIND_DEFER` 已有、Mac 缺省開，之前兩款的回放沒有差別，因為都沒用到那種寫法。先量每幀附件流量，再選場景 |
| 4 | `e3e0bac65` | 影片類神經放大的卷積改用 Winograd | M2 MacBook Air 播片 50 → 60 fps | `SKIP` | 查過程式碼，不適用：來源是把「遊戲自己的影片放大網路」跑快。`s2arm` 缺省根本不派發這種網路（`nvn_tensor.inc`：中間層跳過，出口層用 MetalFX 空間放大頂替），所以沒有這筆 GPU 時間可省；移進來反而每幀多約 14 ms GPU（來源在 M2 MacBook Air 的讀數），換到的是畫質。辨識用的著色器雜湊也只認三個模型。要做忠實畫質時再開，起點是 `DM_NVN_TENSOR_NATIVE` |

**`DM_NVN_RES_CB` 怎麼判**：慢狀態在啟動時就決定，同一局裡切換看不出來，要重開遊戲才會變。不為它專門重開很多次：開著正常玩，沒變差就啟用（[AGENTS.md](../AGENTS.md)「验证要省」），之後有哪次啟動特別慢再看那次的日誌。

- 「關」組從沒掉進慢狀態：這台機器重現不了，只能判代價，不能說它有用。
- 代價看駐留統計行的 `named on N command buffers in X ms, longest Y ms`。
- 可以同時用 `sample` 或 Instruments 看慢的那幾次有沒有 `IOGPUScheduler::freeToWireSysMemory`、`IOGPUMemory::prepare_memory_slow`。

**其他會影響每幀工作量的項目（2、3）反過來**：整局對整局的差可以到 4 ms，約 1 ms 的效果要在同一局裡交替才量得出來（見 [性能测量口径.md](性能测量口径.md)）。`tools/port_ab.py alt` 一局就能判；平常不用量，懷疑變差時才量。

還沒解釋的讀數：幀間隔約 19.6–19.8 ms，GPU p50 只有 15.55 ms，差的約 4 ms 不知道花在哪。這個差比上面任何單項都大，Mac 上錄一次 Metal System Trace 就能分出是等上屏、等提交，還是 CPU。

還沒讀的只剩 `184fbe4c6` 的著色器部分（迴圈上界、池讀取外提），它在這次掃描範圍之前。

#### D7. `b70d5eefa`→`5cefc6342` 逐筆判斷（2027-01-02）

移植了的（都還沒用 Apple SDK 編譯、沒量效能）：

| `nxnative` 提交 | 移了什麼 | 在本倉庫 |
| --- | --- | --- |
| `5a2455986` | 沒用到的深度不載入；小張貼圖重用回收堆（D6） | `DM_NVN_NOLOAD_DS`、`DM_NVN_PKG_RECYCLE`（都**Mac 缺省開**） |
| `fd263e30c` | 只清一面的遍不載入另一面；緩衝貼圖視圖不單獨進駐留集 | 前者併入 `DM_NVN_NOLOAD_DS`，後者 `DM_NVN_RES_TBUF`（都**Mac 缺省開**） |
| `ff26d9085` | 回讀替換表滿了之後不再靜默跳過 | 4 → 16 格，修正、無開關 |
| `b9df67b9e` | 互鎖計數器的來源要每條路徑都成立才去掉訪問 | 翻譯器修正；預編產物待 Mac 重出 |
| `ef1b0ec72` | 爭鎖自旋的兩道閘 | 修正。**先前移植的 `S2A_LOCK_SPIN` 缺省開，帶著同一個問題** |

沒移的：

| `nxnative` 提交 | 判斷 | 理由 |
| --- | --- | --- |
| `fd263e30c` 其餘、`5a2455986`（`ubd` 檢查）、`899eaa841`（回放 CPU） | `DEFER` | 加快的是 nxnative 自己的參數快取與衝突檢查快取，本倉庫沒有那套快取。要先在 Mac 取得本倉庫回放執行緒的熱點 |
| `899eaa841`（間接資料屏障延後） | `DEFER` | 本倉庫只延後 `ORDER_PRIMITIVES`（`DM_NVN_PRIM_LATE`），那項也還沒判。先有它的讀數再決定 |
| `a0ee91f5e` | `DEFER` | 熱邊界頁與跨提交合併是 nxnative 的機制；相對時間等待本倉庫已用單調鐘截止與 kqueue |
| `3a0739906` | `DEFER` | 影像浮點原子加、間接命令緩衝編譯失敗的退路：本倉庫編譯失敗時已退回逐筆遮罩並記住結果；其餘要先有用到的遊戲 |
| `b5bb344c9` | `SKIP` | 本倉庫的貼圖替身只在回收時由 GPU 拷貝，沒有每幀建替身的工作。閒置回收只在超過預算時做，從最久沒用的放起，放夠就停，不會在暫停回來時整批清掉 |
| `917325c21` | `SKIP` | 修的是「有一條路徑追不到來源就多查一次整池表」，本倉庫有已知來源時不會加那次查表 |
| `3156292fc`、`0e0260966` | `SKIP` | 分層遍的層數本來就取各附件剩餘層數的最小值，多層清除另開一遍（`pass_clears`）。`DM_NVN_CLEAR_TEX_FOLD` 在分層遍不接手單層清除，已加判斷 |
| `063621120`、`8ebea782f`、`03dcd3bcd`、`faa81e33d` | `SKIP` | 修 nxnative 自己的池緩衝切分與延後釋放，本倉庫沒有 |
| `1aed85e06`、`8edd7eef6`、`df603cbf9`、`033b68e00` | `SKIP` | 熱邊界頁輪詢；本倉庫靠寫入保護追蹤，沒有把頁降級 |
| `302059748` | `SKIP` | 已有等效：管線歸檔的根目錄已排除備份 |
| `b9f254d7f`、`8134a03b0`、`563c7f260`、`70f6f2b3f`、`f47832cff`、`5cefc6342`、`2616e52a8` | `SKIP` | 非效能項：結構瘦身、nxnative 的系統服務替身、手把、存檔大小、啟動器帳號、音訊輸出、測試埠號 |
| 其餘 | `SKIP` | 拆檔與搬移、打包與重寫工具、遊戲設定、預熱清單、測試，沒有宿主行為改動 |

### E. 已排除項目（`s2arm` 已有等效或不適用，無需重查）

| `nxnative` 提交 | 日期 | 主題 | 排除原因 |
| --- | --- | --- | --- |
| `bde2a33eb` | 12-18 | 拿掉 `SupportsRenderScale` | **不適用**：`s2arm` 的寬螢幕（`graphics/widen/`）與解析度縮放（`nvn_rscale.inc`）依賴 `support_buffer.render_scale`。 |
| `d9f05398` (#2657)、`f539b2dc` (#3060) | 11-15 / 11-21 | 整包 `MTL4Archive` 預讀與延遲寫入 | **架構不同**：`s2arm` 用 `pso_archive.h` 逐管線歸檔。 |
| `c7e74a1f` | 11-24 | `treg_t` 快取 view type / pixel format | **已有等效**：`s2arm` `nvn_mtl.m` 已有 `treg_note_cached`。 |
| `184fbe4c6`（gmem 回收） | 12-30 | 回收 `g_gmem_buf` | **已有等效**：`s2arm` `nvn_mtl.m` 已有 `g_gmem_rec`。 |
| `1c623e9c0`（`ubd_hits`） | 12-29 | `ubd_hits` 排除 | **已有等效**：`s2arm` 已有 `g_ubx_hi` 前綴最大界。（同一提交的模板寫入判定比 `s2arm` 原有的細，已另行移植，見 A7。） |
| `60ee926e9` / `6ad97d093`（MTLQ2） | 12-26 | 移除/調整 `DM_NVN_MTLQ2` | **策略不同**：`s2arm` 上游 #2474 已於 Mac 預設開啟第二條 Metal 佇列。 |
| `1edad367a`、`8be2d719f`、`4303ffa88` | 12-21 ~ 12-26 | `own_res_t` / `nvn_owner.m` 重構 | **架構分歧過大**：`s2arm` 無 `own_res_t` 體系。 |

---

## 4. 接手執行 SOP（任何電腦適用）

1. **同步兩個 Repo（必做起手式）**：
   ```sh
   # ① S2Arm repo（origin 是唯一來源）
   git -C <S2ARM_DIR> fetch origin
   git -C <S2ARM_DIR> checkout dev/nvn-residency
   git -C <S2ARM_DIR> pull --ff-only

   # ② nxnative repo（若尚未 clone，先 git clone https://github.com/seedds/nxnative <NXNATIVE_DIR>）
   git -C <NXNATIVE_DIR> pull --ff-only
   git -C <NXNATIVE_DIR> log -n 3 --oneline
   ```
   若 `nxnative` 已超過目前 Watermark（`5cefc6342`），先用第 1 節指令補掃新增提交並更新本檔。
2. **依序實作待辦項目（先 D6，再依 D5 的建議順序，以及 `ad0445be2` 的上屏佇列）**：
   - 用 `git -C <NXNATIVE_DIR> show <sha>` 核對完整 diff，解決與 `s2arm` 的架構差異與衝突。
   - 每項一個乾淨的邏輯 commit（遵守不含遊戲名／商標字樣規範）。
3. **若有改動 `compat/tree/src/Ryujinx.Graphics.Shader/`，重出翻譯器預編產物**：
   ```sh
   cd <S2ARM_DIR>
   bash translator/dmsh_xlate/publish.sh
   python3 translator/dmsh_chain.py --update-lock
   python3 translator/dmsh_chain.py --header
   ```
   單獨 commit `translator/dmsh_xlate_bin/`、`translator/dmsh_chain.lock`、`graphics/nvn/gfx/nvn/dmsh_chain.h`。
4. **更新本檔（`docs/nxnative-port-plan.md`）與推送**：
   - 將完成的項目狀態改為 `DONE (<commit sha>)`，更新第 5 節進度日誌與 Watermark。
   - 推送：`git -C <S2ARM_DIR> push`。

---

### Mac 驗證狀態

2026-12-31 已在 M1 Pro 上做完（細節見第 5 節日誌）：Mac 與 iOS 宿主編譯通過、預編產物重出、`compat` 補丁與 `xlate_affected` 登記補齊、20 項 Mac 單測全過。**還沒做的只有實機畫面檢查與逐項效能 A/B**（只有貼圖池標記有讀數），清單與指令在 [nvn-modules-plan.md](nvn-modules-plan.md)。

---

## 5. 整合進度日誌（共用紀錄）

| 日期 | 執行者 / 備註 | 完成項目 | `self-pack/nxnative-opt` HEAD | `nxnative` Watermark |
| --- | --- | --- | --- | --- |
| 2026-12-31 | 第一批整合（本機） | 全量盤點 `86d9ba1239`→`28ae8bfb8`；完成 A1–A5（空 draw/0-byte copy、`ArbitrateLock` 短自旋、常數分支摺疊、PRMT/FMNMX 摺疊、原生 quad SHFL）並重出 `dmsh_xlate_bin`/`dmsh_chain.lock`（`0be3f28548fd`）；加入自打包配置 `branch:self-pack/nxnative-opt`；補齊 C1–C10 類別（含動態解析度、畫質濾波、16 KB payload spill、8-lane 貼圖頁雜湊、alias flush、75% 常駐 RT 回收、mesh shuffle 摺疊等）並將本共用文檔推上 `origin/self-pack/nxnative-opt` | `7aa6e621c`（+ 本次更新） | `28ae8bfb8` |
| 2026-12-31 | 第二批整合（Windows，**宿主改動未編譯**） | 增量掃描至 `a6d34a0d8`；完成 A6（half2 預設關）、C1–C3、C5、C9、C10（yield）、A7／D1 的可獨立部分、`31410af68`；C4、C7、`8bd608faa`、`409be941`、`7ce52bbc0`、`46b5a3bb2`、`71acee9c0`、`92e8db3f7` 查明已有等效或不適用；其餘 D 區維持 `DEFER`。D2、D3 只讀過提交說明，未逐行對照 diff | `15ba9b25f`（+ 本次文檔更新） | `a6d34a0d8` |
| 2026-12-31 | 第三批整合（Windows，**宿主改動未編譯、效能未量**） | 完成 `7973a32a1`；D2、D3 逐 diff 比對完，移植可獨立部分（`b6b5e420e`、`b8689faaa`、`51e94e77e`）；全面重查並補上 `ffebfd593`、`be4196e54` 屏障部分；其餘大項與建議順序見 D5 | `7f6ae4dd6`（+ 本次文檔更新） | `7e2b0d48e` |
| 2026-12-31 | Mac 驗證收尾（M1 Pro） | 修正 `thread.c` `ld32` 前置宣告與 `nvn_mtl.m` `mesh_wait_note_pass` `g_mem_since` 守衛；Mac 與 iOS 宿主編譯通過；重出 `dmsh_xlate_bin`/`dmsh_chain.lock`（`xlate_source` `0bff2fd4ef4ff792`）；生成 `compat` 補丁並通過 `compat/verify.sh`；補 `xlate_affected.tsv` `step` 行（`5d39ba7d7a6870b9`）並通過 `xlate_affected_test.sh`；20/20 項 Mac 單測全綠（含 `widen_unit` 1166/1166、`t_nvn_producer_barrier` 正負對照），並驗證共享位元組寫入與 `raster_order_group` Metal 著色器可編成 AIR | 本次 checkpoint | `7e2b0d48e` |

| 2026-12-31 | Mac 第四批收尾 | `c0fdbda57` 採樣標記特化 Mac 試驗開關；Mac 宿主及 iOS 殼編譯通過；`dmsh_pool_arrays_test` 12/12、`t_nvn_pool_tex` 54/54、`t_nvn_aq_room` 正負對照、`xlate_affected_test` 通過；M1 Pro GPU 執行生成的 MSL 特化，預設 seen=520/exact=512，關採樣標記 seen=512/exact=512。翻譯器指紋 `c6c479b371e9483a`。與 #3440 的早測合併保留 `late` 入口及 sampler-emulation 遮罩，本機 rerere 可重用。實玩及效能待測，沒有 iPhone 測試。 | `dee6e1d6d` | `155bc624b` |
| 2026-12-31 | Mac 正式版自打包 | `upstream/main` `96c8bfcd7` ＋ #3418、#3440、#3449、#3644、#3645 ＋ `dee6e1d6d`；合併結果 `45d36dee4`，版本 0.8.6 / 16432 / BuildID `45d36dee-655e2ed2`，新宿主 `b56b08dde430`。合併後重出翻譯器 `077d68d1a39ef8f5`，pool array 12/12、受影響表與 792 份 compat 補丁核對通過，已安裝並驗過簽名及宿主視窗符號。等實玩跑動／轉鏡與同一遊戲包的開關 A/B。 | `dee6e1d6d` | `155bc624b` |
| 2026-12-31 | 實機 A/B 驗證與 `pool_mark_off` 修正 | 實機固定路線測得 `nvn_be_reg_tex` 每幀例行貼圖重註冊（~73 次/幀）會讓 `pool_mark_warm(2)` 鎖死 `pool_mark_off()` 永遠回傳 0。修正 `nvn_mtl.m`（`cc2671262`）：移除 `nvn_be_reg_tex` `!same` 的無條件 `pool_mark_warm(2)` 與 `pool_mark_off()` 對未排空 `g_pdirty` 的預檢（保留 `g_pleft`、回收／首遇未建圖 `pool_mark_warm(2)` 與每 30 幀探測），`t_nvn_pool_tex` 54/54 通過。同宿主（`109af1d409f1`）重測 7 支重譯池貼圖片元著色器（同視角 96 draws 含 3 筆）：`PSO_FC_PM_OFF` 實際建出 22 條管線並於第 1408 幀啟用，OFF→ON 穩態幀時間 p50 **21.02–21.25 ms → 19.57–19.82 ms**（46.0–46.7 → 49.2–50.8 FPS，+3.8 FPS）、GPU p50 **16.97 → 15.55 ms**（-1.42 ms / -8.4%）、GPU p95 **19.85 → 16.53 ms**（-3.3 ms / -16.7%），跑動與轉鏡截圖畫面均無異常。 | `cc2671262` | `155bc624b` |
| 2026-12-31 | 兩項開關預設開啟並驗證 | `S2A_DSH_HALF2=1` 補齊 `Dsh.cs` `IntOutputs` `half` 辨識，通過 `ampere_isa_test.sh` 336/336、M1 Pro GPU 針對 `HADD2`/`HMUL2`/`HFMA2`/`HMNMX2`（含 sat/max/zero/NaN）讀回逐位元一致（MSL -900 B），以及 205/205 真實著色器零錯翻譯。已將 `DM_NVN_POOL_MARK_SKIP`（Mac）與 `S2A_DSH_HALF2`（MSL）改為預設開啟（皆留 `=0` 退路，`eea01b1ac`），重出翻譯器鎖檔與受影響表（指紋 `958a48b11a7c6b11`，`cd2d770ec`），通過 `dmsh_pool_arrays_test` 12/12 與 `xlate_affected_test` 並推上 `origin/self-pack/nxnative-opt`。 | `cd2d770ec` | `155bc624b` |
| 2027-01-01 | 增量掃描（Windows，**宿主改動未編譯**） | `155bc624b`→`b70d5eefa` 11 筆。移植 1 筆：`f89d14ef6` 裡 MetalFX 獨立佇列那一部分，重寫成兩個事件、整份駐留集，開關 `DM_NVN_DLSS_QUEUE` 缺省關；同一筆裡參數區塊與預掃描的加速未移（改的是 nxnative 自己的結構，要先在 Mac 取得本倉庫的熱點讀數）。不移 2 筆：`e6854355a`（空訊息佇列輪詢退避等，收益與本倉庫的讓步改動重疊）、`efd836dfc`（依賴 nxnative 的池緩衝生命週期）。遊戲設定 3 筆、`nvn_mtl.m` 拆檔 5 筆（`2b815c3ac`、`617dbe466`、`d2cddd60b`、`68b727879`、`b70d5eefa`）無行為改動；之後掃描要先把純搬移和行為改動分開看。**待 Mac 確認**：nxnative 記載「只有屏障、沒有工作的編碼器排不了次序」，本倉庫 `dlss_eval` 走原路時前側正是空的拷貝編碼器；單測 `nvn_dlss_queue` 在開關關著時若紅，就是這個問題。 | 分支 `dev/nvn-modules` | `b70d5eefa` |
| 2027-01-02 | 研究與移植（Windows，**宿主改動未編譯、效能未量**） | 新增 D6 四項；做完第 1 項 `DM_NVN_RES_CB`（缺省關）。語法比對沒有新的實質錯誤；登記表單測、原文檢查、聲明視圖產生都過；Metal 4 直接使用處維持 245。**待 Mac**：編譯、`native-test-nvn_res_cb`、`avail_ratchet` | 分支 `dev/nvn-residency` | `b70d5eefa`（之後 55 筆只讀了一部分） |
| 2027-01-02 | 其餘全部移植，一次交接（Windows，**宿主改動未編譯、效能未量**） | 做完 D6 第 2、3 項，第 4 項查明不適用；`b70d5eefa`→`5cefc6342` 全部判完（D7），另移 5 筆。修正 3 處：回讀替換表滿了靜默跳過、翻譯器誤刪互鎖著色器的寫入、爭鎖自旋餓住別人。`port_ab.py` 補上同局交替。Mac 步驟見 [nvn-modules-plan.md](nvn-modules-plan.md)「接手步驟」 | 分支 `dev/nvn-residency` | `5cefc6342` |
