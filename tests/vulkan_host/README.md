# 測試用的 Vulkan 裝置

`tests/shader_cases/`、`graphics/tools/direct/tests/hmma_equivalence.py` 拿共用著色器翻譯器產出的 SPIR-V，在 Linux 的軟體 Vulkan（lavapipe）上真跑，對讀回的數值。這裡是它們建立裝置要用的程式碼，只給測試用，不進 App。

檔案原本在安卓後端，隨該目錄移除時搬來，內容沒有改動（只改了 include 路徑）。
