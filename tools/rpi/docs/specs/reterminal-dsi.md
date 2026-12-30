# Seeed reTerminal（CM4 / BCM2711）MIPI DSI 顯示與觸控 Bring-up 規格

- **目標硬體**：Seeed Studio reTerminal（Raspberry Pi CM4 / BCM2711）內建 5 吋 IPS 觸控螢幕
- **相關檔案**：[reterminal.dtso](../../reterminal.dtso)、[reterm_stm32.c](../../../../sys/dev/iicbus/reterm_stm32.c)（骨架，`backlight(9)`）、[gt911.c](../../../../sys/dev/iicbus/gt911.c)、[mcp23008.c](../../../../sys/dev/iicbus/gpio/mcp23008.c)、[tca64xx.c](../../../../sys/dev/iicbus/gpio/tca64xx.c)（`nxp,pca9554`）、[ltr303.c](../../../../sys/dev/iicbus/sensor/ltr303.c)、[lis3dh.c](../../../../sys/dev/iicbus/sensor/lis3dh.c)、[retermsens.c](../../../tools/retermsens/retermsens.c)；延伸規格見 [bcm2711-dsi.md](bcm2711-dsi.md) 與 [reterminal-stm32.md](reterminal-stm32.md)（BCM2711 MIPI DSI / `ILI9881C/D` 尚未實作）
- **狀態**：Phase 0 overlay／感測器工具與 Phase 1/3 I2C 驅動骨架已加入原始碼樹（感測器、背光與觸控預設關閉），**尚無 reTerminal 實機驗證**

---

## 1. 硬體架構總覽

reTerminal 將 CM4 載板上的顯示、背光與觸控子系統透過內部 MIPI DSI 與 `i2c1` 串接：

| 子系統 | 晶片／介面 | 位址與規格 | 備註 |
| --- | --- | --- | --- |
| **DSI Host** | BCM2711 MIPI-DSI（`brcm,bcm2711-dsi1`） | `dsi@7e700000`（依 [brcm,bcm2835-dsi0.yaml](../../../../sys/contrib/device-tree/Bindings/display/brcm,bcm2835-dsi0.yaml) 定義之 `phy`/`escape`/`pixel` 時脈與單一中斷） | 與 BCM2835/VC4 DSI 家族同源，**不同於** Pi 5 的 RP1 DSI |
| **顯示面板** | 5 吋 720×1280 IPS（`ILI9881C` / `ILI9881D`） | 直向原生解析度 `720×1280` | 需依實際批次確認 panel ID 與 DCS init sequence |
| **協處理器／橋接** | `STM32G030F6` | `i2c1@0x45`（較新韌體／bootloader 為 `0x56`） | 負責面板上電／reset 時序、背光控制，部分版本亦轉發觸控事件 |
| **電容式觸控** | `Goodix GT911` | `i2c1` 上常見位址 `0x5d` 或 `0x14`（亦可能經由 `STM32G030` 代理） | 需搭配中斷（INT）與復位（RST）腳位確認；見 [goodix.yaml](../../../../sys/contrib/device-tree/Bindings/input/touchscreen/goodix.yaml) |

> **註**：`reTerminal` 載板上的其他 `i2c1` 感測器與 RTC（如 `PCF8563`，FreeBSD 已由 [nxprtc.c](../../../../sys/dev/iicbus/rtc/nxprtc.c) 支援）可於 Phase 0 一併作為匯流排連通性對照基準。

---

## 2. 現有 FreeBSD 程式碼缺口與對比

### 2.1 與 BCM2835/BCM2711 既有程式碼的差距

| 元件 | 現有程式碼 | 現況與缺口 |
| --- | --- | --- |
| **Console / Framebuffer** | [bcm2835_fb.c](../../../../sys/arm/broadcom/bcm2835/bcm2835_fb.c)、[bcm2835_fbd.c](../../../../sys/arm/broadcom/bcm2835/bcm2835_fbd.c) | 僅透過 VideoCore mailbox property 取得韌體靜態 framebuffer（`broadcom,bcm2835-fb` / `brcm,bcm2708-fb`），無法驅動 DSI host、下發 DCS panel init 或動態調整模式與背光。 |
| **觸控螢幕** | [bcm2835_ft5406.c](../../../../sys/arm/broadcom/bcm2835/bcm2835_ft5406.c) | 僅支援 `raspberrypi,firmware-ts`（VideoCore 共享記憶體 polling 讀取 800×480 FT5406），以 `callout` 60 Hz 輪詢餵給 `evdev`（`ABS_MT_*`）。**不支援** I2C `Goodix GT911` 或 `STM32G030` 觸控協定。 |
| **RTC 對照基準** | [nxprtc.c](../../../../sys/dev/iicbus/rtc/nxprtc.c) | 已內建 `PCF8563` 支援，可用於 Phase 0 驗證 `i2c1` 與 overlay 掛載是否正常。 |
| **核心設定與 DTS** | [RPI4](../../../../sys/arm64/conf/RPI4)、[bcm2711-rpi-cm4-io.dts](../../../../sys/contrib/device-tree/src/arm64/broadcom/bcm2711-rpi-cm4-io.dts) | 已加入 [reterminal.dtso](../../reterminal.dtso)、[retermsens.c](../../../tools/retermsens/retermsens.c)、[mcp23008.c](../../../../sys/dev/iicbus/gpio/mcp23008.c)、[tca64xx.c](../../../../sys/dev/iicbus/gpio/tca64xx.c)（`nxp,pca9554`）、[ltr303.c](../../../../sys/dev/iicbus/sensor/ltr303.c)、[lis3dh.c](../../../../sys/dev/iicbus/sensor/lis3dh.c)、[reterm_stm32.c](../../../../sys/dev/iicbus/reterm_stm32.c)（骨架）與 [gt911.c](../../../../sys/dev/iicbus/gt911.c)（`ltr303`、`lis3dh`、`reterm_stm32`、`gt911` 預設關閉，需設定 `hw.<驅動>.enable=1`；`mcp23008`、`tca64xx` 沒有開關，載入後即可使用；**尚無 reTerminal 實機驗證**）；仍**未含** `ILI9881C/D` 或 `brcm,bcm2711-dsi1` 驅動程式碼。 |

### 2.2 與 Pi 5 RP1 DSI 規格（[rp1-dsi.md](rp1-dsi.md)）的差異

| 項目 | Raspberry Pi 5（[rp1-dsi.md](rp1-dsi.md)） | Seeed reTerminal（本規格） |
| --- | --- | --- |
| **SoC / 匯流排位置** | RP1 南橋（PCIe BAR 1 `0x40000000` 空間） | BCM2711 內建 VC4/VideoCore 顯示子系統（`dsi@7e700000`） |
| **Compatible** | `raspberrypi,rp1dsi` | `brcm,bcm2711-dsi1` |
| **資源互斥** | 與 `rp1_csi` 共用 `MIPICFG` 與 D-PHY（Slot 0/1 獨立） | 無 RP1 `MIPICFG` 互斥契約；需留意與 VC4 / HDMI / 韌體 framebuffer 交接 |
| **時脈架構** | `rp1_clk`（`RP1_PLL_VIDEO*`、`RP1_CLK_MIPI{0,1}_DPI`、`DSI_BYTECLOCK`） | `BCM2835` 時脈樹（`phy`、`escape`、`pixel`） |
| **面板與背光橋接** | 泛用 22-pin FPC，視面板而定 | 內建固定 `STM32G030F6`（`0x45` / `0x56`）管理上電、reset 與背光 |
| **顯示後端依賴** | 建議併入 [graphics-vc6-v3d-iommu.md](graphics-vc6-v3d-iommu.md) 的 VC6/KMS ABI | 需在原生 BCM2711 DSI/fbdev 與 VC4 KMS 路徑之間拍板（不可直接套用 RP1 DSI 暫存器） |

> 兩者僅在「**背光與觸控透過 I2C 獨立於 scanout 管線、觸控輸出對接 FreeBSD `evdev`（`mt`）**」的設計原則上可共用經驗，DSI host 與時脈實作完全分開。

---

## 3. 分階段 Bring-up 計畫

### Phase 0：`reterminal.dtso`、`nxprtc` 與 `i2c1` 探測驗證

- **目標**：在不更動顯示管線的前提下，確認 CM4 上 `i2c1` 正常運作並盤點實際硬體位址與韌體版本。
- **工作項目**：
  1. 撰寫 `reterminal.dtso` 啟用 `i2c1` 與既有 RTC（`nxprtc`），確認系統可正常開機且無 I2C 逾時。
  2. 以 `retermsens --scan`（或對應使用者空間 I2C 掃描工具）讀取匯流排裝置，確認 `STM32G030F6` 實際回應位址為 **`0x45`** 還是 **`0x56`**，並記錄韌體版本。
  3. 同步確認觸控晶片在 `i2c1` 上是否直接暴露於 **`0x5d`** / **`0x14`**，或僅能透過 `STM32G030` 存取。
- **完成標準**：保存實機 `dmesg`（`nxprtc` attach）與 I2C 掃描結果作為 Phase 1–3 的唯一硬體基準。

### Phase 1：`STM32G030` I2C Bridge / 背光驅動

- **目標**：在獨立、可安全停用的 I2C 驅動中管理面板電源與背光，避免影響 HDMI 或序列埠主控台。
- **工作項目**：
  1. 實作 `STM32G030` `iicbus` 驅動，支援 Phase 0 實測確認的位址（`0x45` / `0x56`）與韌體版本偵測。
  2. 封裝面板上電／下電／reset 時序（power sequencing）與背光亮度 `sysctl`（例如 `dev.<drv>.<unit>.brightness`）。
  3. 加入 **opt-in tunable（預設關閉）**：未明確啟用前不主動變更電源狀態或背光暫存器，確保既有環境與不相同硬體版本安全開機。
- **完成標準**：實機啟用 tunable 後可穩定讀寫韌體版本、切換背光亮度且無匯流排卡死或 I2C NACK 風暴。

### Phase 2：BCM2711 / VC4 MIPI-DSI Host + `ILI9881C/D` 點亮

- **目標**：驅動 `brcm,bcm2711-dsi1` 並完成 720×1280 面板初始化，輸出靜態圖樣與 KMS/fbdev。
- **工作項目**：
  1. 確認 BCM2711 DSI 所需的 `phy`、`escape`、`pixel` 時脈設定與 `dsi@7e700000` 資源映射。
  2. 與 Phase 1 的 `STM32G030` 上電時序串接，下發 `ILI9881C` 或 `ILI9881D` DCS init sequence，先以測試圖樣（純色／彩條）驗證 timing 與極性。
  3. 對接 `vt(4)` fbdev 或 KMS 輸出路徑，並保留失敗時 fallback 至 HDMI / `bcm2835_fbd`（或序列埠主控台）的機制。
- **完成標準**：內建 5 吋螢幕可穩定顯示 720×1280 畫面，無閃爍、撕裂或嚴重色彩／偏移異常。

### Phase 3：`Goodix GT911` / `STM32G030` 觸控驅動（`evdev` MT）

- **目標**：將觸控事件以標準多點觸控協定（`ABS_MT_*`）送入 FreeBSD `evdev`。
- **工作項目**：
  1. 依 Phase 0 結果決定走直接 I2C `Goodix GT911`（`0x5d`/`0x14`）或經由 `STM32G030` 讀取觸控封包。
  2. 參考 [bcm2835_ft5406.c](../../../../sys/arm/broadcom/bcm2835/bcm2835_ft5406.c) 的 `evdev` 註冊方式（`EVDEV_FLAG_MT_STCOMPAT`、`EVDEV_FLAG_MT_AUTOREL`、`INPUT_PROP_DIRECT`、`ABS_MT_SLOT` / `ABS_MT_TRACKING_ID` / `ABS_MT_POSITION_X` / `ABS_MT_POSITION_Y`），並依實際面板方向處理座標映射（`720×1280`）。
  3. 若硬體有獨立中斷腳位則優先採用中斷驅動，否則提供低負擔 polling 模式作為過渡。
- **完成標準**：使用者空間可從 `/dev/input/event*` 讀取正確的單點與多點座標，且與顯示方向一致。

---

## 4. 開放問題與硬體核對清單

在進入 Phase 1–3 實作前，必須於實機或參考設計上確認下列事項：

- [ ] **`STM32G030F6` 韌體 v1.9+ 暫存器映射**：確認 `0x45` 與 `0x56` 兩種位址各自對應的韌體／bootloader 版本、暫存器定義（ID、背光範圍、LCD/觸控 reset 位元、觸控報文格式）是否相容；解鎖條件與安全閘門見 [reterminal-stm32.md](reterminal-stm32.md)。
- [ ] **BCM2711 DSI 實作路徑（原生 vs VC4 KMS）**：拍板要撰寫最小原生 `brcm,bcm2711-dsi1` + fbdev 驅動，或導入／對接 VC4 KMS 顯示管線（以及與 `bcm2835_fbd` 的開機交接策略）；權衡分析見 [bcm2711-dsi.md](bcm2711-dsi.md)。
- [ ] **觸控晶片連線方式與中斷腳位（INT）**：確認實機觸控是直連 `i2c1`（`0x5d` 或 `0x14`）還是由 `STM32G030` 代理，並核對 INT / RST 的 BCM2711 GPIO 腳位編號與觸發準位。
- [ ] **面板實際 IC 變體與方向**：確認實機面板是 `ILI9881C` 還是 `ILI9881D`，以及是否需要預設 90°/270° 旋轉（原生直向 `720×1280` vs 橫向 `1280×720` 使用情境）。
- [x] **`reterminal.dtso` 與 `retermsens` 歸屬**：已納入原始碼樹（[reterminal.dtso](../../reterminal.dtso) 與 [retermsens.c](../../../tools/retermsens/retermsens.c)）；是否進一步編入 `RPI4` / `RPI4-NODEBUG` 核心設定檔或維持獨立模組，待實機驗證後再行決定。
