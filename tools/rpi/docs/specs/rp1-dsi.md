# RP1 MIPI DSI 顯示面板驅動設計規格（`raspberrypi,rp1dsi`）

- **目標硬體**：Raspberry Pi 5（BCM2712 + RP1 南橋）的兩個 22-pin MIPI CAM/DISP 連接器（Slot 0 / Slot 1）
- **預計檔案**：`src/sys/arm64/broadcom/bcm2712/rp1_dsi.c`（並視階段擴充 `rp1_clk.c`、`rp1_csi.c`、`rpi_kms_drm.h`、`rp1-common.dtsi` 與 `src/sys/conf/files.arm64`）
- **狀態**：Draft（暫緩實作，待 [graphics-vc6-v3d-iommu.md](graphics-vc6-v3d-iommu.md) 拍板顯示 ABI 與取得 DSI 面板實機；見 [secondary-gaps-triage.md](secondary-gaps-triage.md) 第 2.3 節）

---

## 1. 硬體暫存器範圍與 `MIPICFG` 互斥機制

### 1.1 `rp1-common.dtsi` 現有 MIPI 區塊配置

目前 [rp1-common.dtsi](../../../../sys/contrib/device-tree/src/arm64/broadcom/rp1-common.dtsi) **不含** `raspberrypi,rp1dsi` 節點，僅定義 `rp1_csi0` 與 `rp1_csi1`（`compatible = "raspberrypi,rp1-cfe"`，預設 `status = "disabled"`）：

| 連接器 | DT 節點 | 暫存器區塊（BAR 1 `0x40000000` 空間） | 大小 | 中斷（RP1 IRQ） | 時脈（預設 `25000000` Hz） |
| --- | --- | --- | --- | --- | --- |
| CAM/DISP 0 | `rp1_csi0: csi@40110000` | `0x40110000`（CSI2 DMA） | `0x100` | `47`（`IRQ_TYPE_LEVEL_HIGH`） | `RP1_CLK_MIPI0_CFG` |
| | | `0x40114000`（PHY / CSI Host） | `0x100` | | |
| | | **`0x40120000`（`MIPICFG`）** | `0x100` | | |
| | | `0x40124000`（PiSP FE，目前未映射） | `0x1000` | | |
| CAM/DISP 1 | `rp1_csi1: csi@40128000` | `0x40128000`（CSI2 DMA） | `0x100` | `48`（`IRQ_TYPE_LEVEL_HIGH`） | `RP1_CLK_MIPI1_CFG` |
| | | `0x4012c000`（PHY / CSI Host） | `0x100` | | |
| | | **`0x40138000`（`MIPICFG`）** | `0x100` | | |
| | | `0x4013c000`（PiSP FE，目前未映射） | `0x1000` | | |

> 每一組 CAM/DISP 連接器的 D-PHY lanes、`MIPICFG`（`0x40120000` 或 `0x40138000`）、`RP1_CLK_MIPI{0,1}_CFG` 與 RP1 中斷（`47` 或 `48`）皆在 CSI 與 DSI 之間**共用**。
>
> **DTB 已核對（2026-12-30）**：Pi 5 官方裝置樹已內含兩個 `raspberrypi,rp1dsi` 節點，`MIPICFG` 就在 `reg` 索引 `2`，`rp1_csi.c` 既有互斥檢查有效。Pi 5 只需要面板 overlay，不必在基礎 DTS 新增 DSI 節點。

### 1.2 `rp1_csi.c` 中的 `MIPICFG` 暫存器與互斥檢查

依 [rp1_csi.c](../../../../sys/arm64/broadcom/bcm2712/rp1_csi.c)：

- **`MIPICFG` 暫存器偏移量**：
  - `MIPICFG_CFG`（`0x004`）：`MIPICFG_CFG_SEL_CSI`（`1 << 0`）切換共用 lanes 歸屬（置 `1` 為 CSI；DSI 使用時須維持/清除為 `0`）。
  - `MIPICFG_INTE`（`0x02c`）：中斷致能。
  - `MIPICFG_INTS`（`0x034`）：中斷狀態（`MIPICFG_INT_CSI_DMA = 1 << 0`、`MIPICFG_INT_PISP_FE = 1 << 4`）。
- **DT 層互斥邏輯 `rp1_csi_dsi_enabled()`**：
  - `rp1_csi_attach()` 會在配置資源前呼叫 `rp1_csi_dsi_enabled(node)`。
  - 此函式從目前 CSI 節點讀取第 `RP1_CSI_RES_MIPICFG`（索引 `2`）組 `reg` 位址，再掃描 `OF_parent(node)` 底下所有 `compatible = "raspberrypi,rp1dsi"` 且 `status = "okay"` 的兄弟節點，比對其第 `2` 組 `reg` 位址是否相同。
  - 若命中，印出 `the connector is used by a display` 並回傳 `ENXIO` 放棄 attach。
- **重要實作契約**：未來新增 `raspberrypi,rp1dsi` 的 DT 節點時，必須確認 `MIPICFG` 位於 `reg` 的索引 `2`；若官方 Linux `rp1.dtsi` 的 `reg` 順序不同，須同步調整 `rp1_csi_dsi_enabled()` 的索引解析，否則互斥檢查會靜默失效。

### 1.3 與 `rp1_csi` 的共存模型（CAM/DISP 0 vs 1）

由於 `rp1_csi_dsi_enabled()` 是逐節點比對 `MIPICFG` 位址而非全域互斥，兩組連接器可各自獨立運作：

- **允許**：CAM/DISP 0 啟用 `rp1_csi0`（`MIPICFG = 0x40120000`、`RP1_CLK_MIPI0_CFG`、IRQ `47`），同時 CAM/DISP 1 啟用 `rp1_dsi1`（`MIPICFG = 0x40138000`、`RP1_CLK_MIPI1_CFG`、IRQ `48`），反之亦然。
- **禁止**：同一組連接器同時啟用 `rp1_csi` 與 `rp1_dsi`（`rp1_csi` 會因 `MIPICFG` 相同而拒絕 attach；`rp1_dsi` 亦應做反向檢查或避免在無 `MIPICFG` 所有權下改寫暫存器）。

---

## 2. 時脈樹與周邊依賴

### 2.1 `rp1_clk` MIPI 時脈需求

對照 [rp1_clk.c](../../../../sys/arm64/broadcom/bcm2712/rp1_clk.c) 與 [raspberrypi,rp1-clocks.h](../../../../sys/contrib/device-tree/include/dt-bindings/clock/raspberrypi,rp1-clocks.h)：

| 時脈 ID | 名稱 | `rp1_clk.c` 現況 | 備註 |
| --- | --- | --- | --- |
| `RP1_CLK_MIPI0_CFG`（`22`） | `rp1_clk_mipi0_cfg` | **已實作**（`ctrl = 0x0c4`、`div = 0x0c8`、`div_max = 0xff`，來源 `rp1_xosc`） | 設定暫存器存取所需的 config clock（`25 MHz`） |
| `RP1_CLK_MIPI1_CFG`（`23`） | `rp1_clk_mipi1_cfg` | **已實作**（`ctrl = 0x0d4`、`div = 0x0d8`、`div_max = 0xff`，來源 `rp1_xosc`） | 同上，供 Slot 1 使用 |
| `RP1_PLL_VIDEO_CORE`（`2`）、`RP1_PLL_VIDEO`（`5`）、`RP1_PLL_VIDEO_SEC`（`11`）、`RP1_PLL_VIDEO_PRI_PH`（`43`） | Video PLL 家族 | **未實作** | 供 pixel / DPI clock 分頻使用（`43` 僅 RP1B0） |
| `RP1_CLK_DPI`（`40`）、`RP1_CLK_MIPI0_DPI`（`41`）、`RP1_CLK_MIPI1_DPI`（`42`） | DPI / MIPI pixel clock | **未實作** | 依面板 timing 動態設定 |
| `RP1_CLK_MIPI0_DSI_BYTECLOCK`（`45`）、`RP1_CLK_MIPI1_DSI_BYTECLOCK`（`46`） | DSI byte clock | **未實作** | 標頭註明由 DSI 驅動管理 |

### 2.2 面板、背光與觸控的 I2C 依賴

- `rp1-common.dtsi` 已定義 `rp1_i2c0`–`rp1_i2c6`（`compatible = "snps,designware-i2c"`，預設皆 `status = "disabled"`），實際啟用需透過面板對應的 DT overlay（`*.dtso`）。
- 官方與常見相容 DSI 面板通常還依賴以下周邊：
  1. **面板／橋接控制 MCU**：透過連接器對應的 I2C 匯流排完成上電時序與 reset。
  2. **背光控制（Backlight）**：由面板 I2C MCU 暫存器或獨立 PWM（`rp1_pwm`）控制，需暴露 sysctl 或標準 backlight 介面。
  3. **電容式觸控（Touch）**：多為 I2C 裝置（例如 FT5x06 / Goodix 家族），需獨立 `dev/iicbus/` 驅動或 `evdev` 整合，與顯示 scanout 管線解耦。

---

## 3. 與 `rpi_kms` 及未來 VC6/KMS 的整合路徑

### 3.1 `rpi_kms` 現況限制

依 [rpi_kms.c](../../../../sys/arm64/broadcom/bcm2712/rpi_kms.c) 與 [rpi_kms_drm.h](../../../../sys/arm64/broadcom/bcm2712/rpi_kms_drm.h)：

- `rpi_kms` 目前僅為單一固定模式的最小 DRM 裝置（`KMS_MINOR = 1`），將畫面以 60 Hz 透過 `bcm2712_dma40`（或 CPU fallback）複製到韌體設定的 console framebuffer。
- `rpi_kms_drm.h` 僅定義 `KMS_ENCODER_TMDS`（`2`）與 `KMS_CONNECTOR_HDMIA`（`11`），尚未包含 DSI encoder/connector 常數、多顯示器切換或動態 modeset。
- RP1 DSI 位於 PCIe BAR 1 下游，**無法**直接由 `bcm2712_dma40` 或 BCM2712 HVS/VC6 驅動；需使用 RP1 本身的顯示 scanout/DMA 路徑。

### 3.2 整合策略選項

| 選項 | 作法 | 優點 | 缺點 |
| --- | --- | --- | --- |
| **A. 獨立 RP1 DSI 裝置（過渡方案）** | 新增 `rp1_dsi.c` 與 `KMS_CONNECTOR_DSI` / `KMS_ENCODER_DSI`，透過獨立 DRM node 或最小 framebuffer 介面提供顯示 | 不必等待 VC6/HVS 完整實作；可先驗證 D-PHY 與面板點亮 | 與 `v3d_dmabuf` / compositor 整合需額外橋接；長期可能面臨 ABI 重工 |
| **B. 併入未來 VC6/KMS 框架（建議）** | 待 [graphics-vc6-v3d-iommu.md](graphics-vc6-v3d-iommu.md) 敲定 LinuxKPI DRM 或原生 KMS ABI 後，將 RP1 DSI 作為該框架下的獨立 connector/encoder/crtc 後端 | 統一 `v3d`、`dmabuf`、page-flip 與多輸出管理 | 前期依賴 VC6/KMS ABI 決策 |

> 建議採 **B 為主、A 僅作硬體 bring-up 測試模式**：在 Phase 2 僅以核心 test pattern 驗證硬體點亮，待 KMS ABI 拍板後再對接使用者空間顯示介面。

---

## 4. 分階段計畫

- **Phase 0：前置條件與 DT 核對**
  - 取得實體 DSI 面板（含 FPC 排線與電源接法）。
  - 對照官方 Linux `rp1.dtsi` 確認 `rp1_dsi0` / `rp1_dsi1` 的完整 `reg` 範圍、中斷與 `reg` 索引（驗證與 `rp1_csi_dsi_enabled()` 的相容性）。
  - 確認 [graphics-vc6-v3d-iommu.md](graphics-vc6-v3d-iommu.md) 的 KMS ABI 方向。
- **Phase 1：時脈與 DT 補齊**
  - 於 `rp1_clk.c` 補齊 `RP1_PLL_VIDEO*`、`RP1_CLK_DPI`、`RP1_CLK_MIPI{0,1}_DPI`（必要時含 `RP1_CLK_MIPI{0,1}_DSI_BYTECLOCK`）。
  - 於 `rp1-common.dtsi` 加入 `status = "disabled"` 的 `rp1_dsi0` / `rp1_dsi1` 節點，並撰寫目標面板的 `*.dtso`（啟用對應 I2C 匯流排與 panel 節點）。
- **Phase 2：最小硬體 Bring-up（`rp1_dsi.c`）**
  - 完成 `probe`/`attach`、`MIPICFG_CFG` 切換（清除 `MIPICFG_CFG_SEL_CSI`）、D-PHY 初始化與 DCS command/init sequence。
  - 以靜態測試圖樣（純色／彩條）驗證 scanout、DPI timing 與背光開關。
- **Phase 3：KMS 與周邊整合**
  - 對接 `rpi_kms`（`rpi_kms_drm.h` 擴充）或最終 VC6/KMS 框架，支援 framebuffer / `v3d_dmabuf` 與 page-flip。
  - 補齊背光調節與 I2C 觸控驅動。

---

## 5. 測試計畫（需實體 DSI 面板）

> 以下測試皆必須在 Raspberry Pi 5 實機接上實體 DSI 面板後執行；無面板環境僅能驗證編譯與 `rp1_csi` 互斥邏輯的 FDT stub。

1. **Attach 與時脈驗證**：啟用目標面板 overlay 開機，確認 `dmesg` 正確掛載 `rp1_dsi` 且 `RP1_CLK_MIPI{0,1}_CFG` 與 `RP1_CLK_MIPI{0,1}_DPI` 頻率符合面板 timing。
2. **互斥負面測試（同 Slot）**：刻意在同一連接器（例如 Slot 0）同時設 `rp1_csi0` 與 `rp1_dsi0` 為 `status = "okay"`，確認 `rp1_csi0` 印出 `the connector is used by a display` 並回傳 `ENXIO`，未破壞顯示輸出。
3. **雙槽共存測試（不同 Slot）**：CAM/DISP 0 接 `imx219`（`rp1_csi0`）、CAM/DISP 1 接 DSI 面板（`rp1_dsi1`），確認顯示正常且 `rp1cam -o picture.ppm` 仍可擷取影像，兩者 IRQ（`47` / `48`）互不干擾。
4. **畫面與穩定度**：確認 test pattern（及 Phase 3 的 KMS/console 輸出）無明顯閃爍、撕裂、色彩錯位或偏移；連續運作至少 1 小時觀察無中斷風暴或 hang。
5. **背光與觸控（若面板具備）**：驗證背光亮度切換與關閉/喚醒，以及 I2C 觸控座標與方向對應。

---

## 6. 風險與非目標（Non-goals）

### 風險
- **缺乏公開硬體文件**：RP1 DSI / D-PHY 與 `MIPICFG` 暫存器細節無公開 datasheet，須參考 Linux 驅動實作，bring-up 除錯成本高。
- **`rp1_csi_dsi_enabled()` 的 `reg` 索引假設**：若匯入的官方 `rp1_dsi` DT 節點中 `MIPICFG` 不在索引 `2`，會導致兩驅動同時搶佔同一組 D-PHY 與中斷。
- **I2C 面板生態碎片化**：不同廠商 DSI 面板的電源時序、DCS 初始化命令、背光與觸控 IC 差異極大，單一驅動無法自動涵蓋全部面板。

### 非目標（Non-goals）
- 不支援在開機後動態將同一組連接器於 CSI 與 DSI 之間熱切換（須透過 DT/overlay 與重新開機決定）。
- 初期不支援 4-lane 與 lane reordering。
- 不實作硬體旋轉、縮放或多圖層合成（交由 V3D / compositor 處理）。
- 在 [graphics-vc6-v3d-iommu.md](graphics-vc6-v3d-iommu.md) 拍板 ABI 之前，不重複打造另一套完整的 LinuxKPI DRM 核心框架。
