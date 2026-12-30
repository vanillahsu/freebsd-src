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
- **重要實作契約**：官方裝置樹的 `MIPICFG` 就在 `reg` 的索引 `2`（已核對），自行撰寫的節點必須維持這個順序，否則互斥檢查會靜默失效。

### 1.3 與 `rp1_csi` 的共存模型（CAM/DISP 0 vs 1）

由於 `rp1_csi_dsi_enabled()` 是逐節點比對 `MIPICFG` 位址而非全域互斥，兩組連接器可各自獨立運作：

- **允許**：CAM/DISP 0 啟用 `rp1_csi0`（`MIPICFG = 0x40120000`、`RP1_CLK_MIPI0_CFG`、IRQ `47`），同時 CAM/DISP 1 啟用 `rp1_dsi1`（`MIPICFG = 0x40138000`、`RP1_CLK_MIPI1_CFG`、IRQ `48`），反之亦然。
- **禁止**：同一組連接器同時啟用 `rp1_csi` 與 `rp1_dsi`（`rp1_csi` 會因 `MIPICFG` 相同而拒絕 attach；`rp1_dsi` 亦應做反向檢查或避免在無 `MIPICFG` 所有權下改寫暫存器）。

---

## 2. 時脈樹與周邊依賴

### 2.1 `rp1_clk` MIPI 時脈需求與實作規劃

對照 [rp1_clk.c](../../../../sys/arm64/broadcom/bcm2712/rp1_clk.c) 與 [raspberrypi,rp1-clocks.h](../../../../sys/contrib/device-tree/include/dt-bindings/clock/raspberrypi,rp1-clocks.h)：

| 時脈 ID | 名稱 | `rp1_clk.c` 現況 | 備註 |
| --- | --- | --- | --- |
| `RP1_CLK_MIPI0_CFG`（`22`） | `rp1_clk_mipi0_cfg` | **已實作**（`ctrl = 0x0c4`、`div = 0x0c8`、`div_max = 0xff`，`frac = 0`，來源 `rp1_xosc`） | 設定暫存器存取所需的 config clock（`25 MHz`） |
| `RP1_CLK_MIPI1_CFG`（`23`） | `rp1_clk_mipi1_cfg` | **已實作**（`ctrl = 0x0d4`、`div = 0x0d8`、`div_max = 0xff`，`frac = 0`，來源 `rp1_xosc`） | 同上，供 Slot 1 使用 |
| `RP1_PLL_VIDEO_CORE`（`2`）、`RP1_PLL_VIDEO`（`5`）、`RP1_PLL_VIDEO_SEC`（`11`）、`RP1_PLL_VIDEO_PRI_PH`（`43`） | Video PLL 家族 | **未實作** | 供 pixel / DPI clock 分頻使用（`43` 僅 RP1B0） |
| `RP1_CLK_DPI`（`40`）、`RP1_CLK_MIPI0_DPI`（`41`）、`RP1_CLK_MIPI1_DPI`（`42`） | DPI / MIPI pixel clock | **未實作** | 依面板 timing 動態設定 |
| `RP1_CLK_MIPI0_DSI_BYTECLOCK`（`45`）、`RP1_CLK_MIPI1_DSI_BYTECLOCK`（`46`） | DSI byte clock | **未實作** | 標頭註明由 DSI 驅動管理 |

以下依 [rp1_clk.c](../../../../sys/arm64/broadcom/bcm2712/rp1_clk.c) 現有框架列出補齊時的具體實作要點；標註「待核對」的常數與暫存器偏移量尚未出現在本倉庫，實作前須對照 Linux `clk-rp1.c` 與 Pi 5 實機確認。

#### (1) `RP1_PLL_VIDEO*`（Video PLL 家族）

`rp1_clk.c` 已具備通用的 `rp1_pll_clknode_class`（支援 `RP1_PLL_TYPE_CORE`、`RP1_PLL_TYPE_PRI`、`RP1_PLL_TYPE_SEC`），目前僅定義 `PLL_SYS`（`0x8000`）與 `PLL_AUDIO`（`0xc000`）：

- **節點與基底位址**：新增 `PLL_VIDEO` 基底偏移量（**待核對**，須與 `PLL_SYS` / `PLL_AUDIO` 同一組 RP1 PLL 暫存器佈局比對），並依既有 `RP1_PLL_BASE` 巨集註冊：
  - `RP1_PLL_VIDEO_CORE`（`RP1_PLL_TYPE_CORE`，父時脈 `rp1_xosc`）
  - `RP1_PLL_VIDEO`（`RP1_PLL_TYPE_PRI`，父時脈 `rp1_pll_video_core`）
  - `RP1_PLL_VIDEO_SEC`（`RP1_PLL_TYPE_SEC`，父時脈 `rp1_pll_video_core`）
  - `RP1_PLL_VIDEO_PRI_PH`（僅 RP1B0）：比照 `rp1_pll_sys_pri_ph` 以 `struct clk_fixed_def` 定義固定 `/2` 分頻（`.mult = 1, .div = 2`，父時脈 `rp1_pll_video`）；須確認是否依晶片 stepping 條件註冊，避免舊版矽片誤掛。
- **泛化 `PLL_AUDIO` 特化邏輯**：
  - `rp1_pll_recalc()` 目前僅對 `sc->base == PLL_AUDIO` 檢查 `PLL_CS_LOCK`（未鎖定時回傳 `*freq = 0`）；若韌體開機後未啟動 Video PLL，`RP1_PLL_VIDEO_CORE` 亦須納入相同檢查，避免讀到殘留 `FBDIV` 而誤算頻率。
  - `rp1_pll_set_freq()` 目前只允許 `sc->type == RP1_PLL_TYPE_SEC` 與 `sc->base == PLL_AUDIO` 變更頻率，其餘視為系統共用唯讀；須擴充允許 `sc->base == PLL_VIDEO` 呼叫 `rp1_pll_set_core()` 與 `rp1_pll_set_pri()`。
  - `rp1_pll_set_core()` 的輸出上限常數（目前硬寫 `PLL_AUDIO_MAX = 1600000000UL`）與逾時訊息（`"audio PLL doesn't lock\n"`）應改為 per-PLL 設定或依 `sc->base` 區分；VCO 允許範圍、鎖定逾時與 `PLL_PWR_DSMPD` 分數模式設定須待核對。
  - `rp1_pll_set_pri()` 已保證 `div1 >= div2`（各 `1..7`），`rp1_pll_set_sec()` 已限制 `PLL_SEC_DIV_MIN..PLL_SEC_DIV_MAX`（`8..19`）並維持 `PLL_SEC_RST` 10 個輸出週期後解除 reset，可直接沿用。

#### (2) `RP1_CLK_DPI` 與 `RP1_CLK_MIPI{0,1}_DPI`（分頻器與 mux 規劃）

`rp1_periph_clknode_class` 已支援 `ctrl`（`CLK_CTRL_ENABLE = 1 << 11`、`CLK_CTRL_SRC_AUX = 1 << 0`、`CLK_CTRL_AUXSRC_SHIFT = 5`）、整數分頻 `div`（`ctrl + 0x4`）與 16-bit 小數分頻 `frac`（高 16 bits `[31:16]`，由 `rp1_periph_recalc()` 與 `rp1_periph_set_freq()` 的 Q16 計算處理）：

- **暫存器與父時脈表（待核對）**：`RP1_CLK_DPI`、`RP1_CLK_MIPI0_DPI`、`RP1_CLK_MIPI1_DPI` 的 `ctrl` / `div` / `frac` 偏移量、`div_max` 以及 `CLK_CTRL_AUXSRC` 對應的父時脈索引陣列（通常涵蓋 `RP1_PLL_VIDEO`、`RP1_PLL_VIDEO_SEC` 與對應槽位的 `RP1_CLK_MIPI{0,1}_DSI_BYTECLOCK`）目前尚未列入 `rp1_periphs[]`，實作前須依官方驅動與 DTB 核對。
- **無 glitchless 切換限制**：`rp1_periph_write_mux()` 在 `sc->sel == 0` 時會先清除 `CLK_CTRL_ENABLE` 停時脈、更新 `AUXSRC`、`DELAY(1)` 後再恢復致能。切換父時脈前，`rp1_periph_set_freq()` 已會在 `old_div < best_div` 時先行寫入較大的除數，避免切換瞬間超頻。
- **分頻策略與 `frac` 支援**：
  - 若目標硬體的 `MIPI{0,1}_DPI` 具備 `frac` 暫存器（`sc->frac != 0`），可透過既有 `div_q16` 路徑支援非整數分頻，並搭配 `CLK_SET_ROUND_DOWN` / `CLK_SET_ROUND_UP` / `CLK_SET_DRYRUN` 控制誤差方向。
  - 若僅支援整數分頻（`sc->frac == 0`），`rp1_periph_set_freq()` 會以 `howmany(pfreq, *fout)` 夾在 `div_max` 內求除數；此時需由 `RP1_PLL_VIDEO` 或 `DSI_BYTECLOCK` 提供可整除（或誤差在面板容許範圍內）的來源頻率。
- **共用 PLL 考量**：若未來同時啟用 Slot 0 與 Slot 1 的 DSI 面板（或並行 DPI 輸出），應確認三者是否共用 `RP1_PLL_VIDEO`；若共用，任一輸出變更 `RP1_PLL_VIDEO_CORE` 頻率可能連帶影響另一組輸出，規劃上應比照 `rp1_i2s_set_freq()` 註明衝突條件，或優先由各自獨立的 `DSI_BYTECLOCK` 分頻驅動。

#### (3) `RP1_CLK_MIPI{0,1}_DSI_BYTECLOCK`（分頻與啟停時序規劃）

[raspberrypi,rp1-clocks.h](../../../../sys/contrib/device-tree/include/dt-bindings/clock/raspberrypi,rp1-clocks.h) 已註明 `45`/`46` 為 *MIPI clocks managed by the DSI driver*，亦即它們是由 DSI D-PHY HS lane 時脈回灌給 `rp1_clk` 的動態時脈，而非一般 `rp1_clk` `ctrl`/`div` 暫存器節點：

- **分工模型**：建議由 `rp1_dsi.c` 在初始化 D-PHY 時對外註冊（或透過介面回報）`RP1_CLK_MIPI{0,1}_DSI_BYTECLOCK` 的頻率與啟停狀態，讓 `rp1_clk.c` 內的 `RP1_CLK_MIPI{0,1}_DPI` 能將其視為有效父時脈來源；在 `rp1_dsi` 尚未 attach 前，`rp1_periph_init()` 既有的 `parents[idx] == NULL` 防護機制可避免停在未實作的父時脈上。
- **頻率與除數換算（以 video mode、2-lane 為基準）**：
  - 假設面板 pixel clock 為 `f_pix`、色深為 `bpp`（例如 RGB888 = `24`、RGB565 = `16`）、lane 數為 `N_lanes`（初期 `2`）：
  - 理論最小 lane bit rate：`f_bit >= f_pix * bpp / N_lanes`（實際需依 burst / non-burst 模式與 blanking overhead 預留餘裕）。
  - 對應 byte clock：`f_byte = f_bit / 8`。
  - 當 `MIPI{0,1}_DPI` 選用 `DSI_BYTECLOCK` 為來源時，所需分頻比約為 `f_byte / f_pix`（例如 2-lane RGB888 且無額外超頻時，理論比值為 `24 / (2 * 8) = 1.5`，需確認 `MIPI{0,1}_DPI` 是否必須依賴小數分頻或提高 `f_bit` 至整數倍）。
- **建議啟停順序（Enable / Disable Sequence）**：
  1. **啟用**：先確認 `RP1_CLK_MIPI{0,1}_CFG`（`25 MHz`）已致能，並清除 `MIPICFG_CFG_SEL_CSI` 取得連接器所有權。
  2. 設定並啟動 D-PHY PLL 至目標 `f_bit`，等待 D-PHY lock 後確保 `DSI_BYTECLOCK` 已穩定輸出。
  3. 在 `CLK_CTRL_ENABLE` 關閉狀態下設定 `MIPI{0,1}_DPI` 的父時脈 mux 與 `div`（及 `frac`，若有），等待切換完成後再致能 `CLK_CTRL_ENABLE`，最後才開啟 scanout / video stream。
  4. **停用（反向）**：停止 scanout / video stream → 清除 `MIPI{0,1}_DPI` 的 `CLK_CTRL_ENABLE` → 視需要將 mux 切回常駐來源（如 `rp1_xosc` 或停用態）→ 關閉 D-PHY PLL。

#### (4) 實機必須驗證項目（需 Pi 5 + 實體 DSI 面板）

以下項目無法在無硬體或無面板環境中單靠編譯驗證，必須在 Raspberry Pi 5 接上實體 DSI 面板後確認：

- **`PLL_VIDEO` 與 `DPI` / `MIPI{0,1}_DPI` 暫存器佈局**：以 `bootverbose`（對照 [rp1_clk.c](../../../../sys/arm64/broadcom/bcm2712/rp1_clk.c) attach dump）與 Linux `clk-rp1.c` 核對 `PLL_VIDEO` 基底位址、各 `ctrl`/`div`/`frac` 偏移量、`div_max` 與 `AUXSRC` 索引對應。
- **Video PLL 啟動與鎖定行為**：確認韌體開機後是否停用 `RP1_PLL_VIDEO`、沿用 `PLL_PWR` / `PLL_CS_REFDIV_1` 序列是否能穩定鎖定（`PLL_CS_LOCK`）、實際 VCO 上下限與逾時時間。
- **RP1 stepping 差異**：確認目標板卡是否具備 `RP1_PLL_VIDEO_PRI_PH`（`43`，RP1B0 only），以及舊版 stepping 未註冊或存取該暫存器時的行為。
- **D-PHY `DSI_BYTECLOCK` 與 DPI 分頻同步**：驗證 `MIPI{0,1}_DPI` 以 `DSI_BYTECLOCK` 作為父時脈時，實際輸出頻率、整數／小數分頻精度是否滿足面板 timing，且 mux 切換（非 glitchless）不造成 FIFO underrun、黑屏或閃爍。
- **雙槽獨立性與共時脈影響**：確認調整 Slot 1 的 `RP1_CLK_MIPI1_DPI` / `DSI_BYTECLOCK` 不會干擾 Slot 0 的 `RP1_CLK_MIPI0_CFG` 或 `rp1_csi0` 擷取，並評估未來雙輸出共用 `RP1_PLL_VIDEO` 時的誤差與衝突。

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
  - `rp1_dsi0` / `rp1_dsi1` 的 `reg`、中斷與索引：已對照官方 DTB 核對完成（2026-12-30），與 `rp1_csi_dsi_enabled()` 相容。
  - 確認 [graphics-vc6-v3d-iommu.md](graphics-vc6-v3d-iommu.md) 的 KMS ABI 方向。
- **Phase 1：時脈與 DT 補齊**
  - 於 `rp1_clk.c` 補齊 `RP1_PLL_VIDEO*`、`RP1_CLK_DPI`、`RP1_CLK_MIPI{0,1}_DPI`（必要時含 `RP1_CLK_MIPI{0,1}_DSI_BYTECLOCK`）。
  - 撰寫目標面板的 `*.dtso`（啟用官方裝置樹已有的 `rp1_dsi0` / `rp1_dsi1`、對應 I2C 匯流排與 panel 節點）。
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
- **`rp1_csi_dsi_enabled()` 的 `reg` 索引假設**：目前的官方 DTB 符合（已核對）；日後更新 DTB 時須重新檢查，若 `MIPICFG` 不在索引 `2`，會導致兩驅動同時搶佔同一組 D-PHY 與中斷。
- **I2C 面板生態碎片化**：不同廠商 DSI 面板的電源時序、DCS 初始化命令、背光與觸控 IC 差異極大，單一驅動無法自動涵蓋全部面板。

### 非目標（Non-goals）
- 不支援在開機後動態將同一組連接器於 CSI 與 DSI 之間熱切換（須透過 DT/overlay 與重新開機決定）。
- 初期不支援 4-lane 與 lane reordering。
- 不實作硬體旋轉、縮放或多圖層合成（交由 V3D / compositor 處理）。
- 在 [graphics-vc6-v3d-iommu.md](graphics-vc6-v3d-iommu.md) 拍板 ABI 之前，不重複打造另一套完整的 LinuxKPI DRM 核心框架。
