# BCM2711 MIPI DSI 顯示控制器與面板 Bring-up 規格（`brcm,bcm2711-dsi1`）

- **目標硬體**：Raspberry Pi 4 / CM4（BCM2711）內建 MIPI DSI 控制器（主要情境：Seeed Studio reTerminal 5 吋 `720×1280` IPS 面板）
- **相關規格**：[reterminal-dsi.md](reterminal-dsi.md)、[reterminal-stm32.md](reterminal-stm32.md)、[rp1-dsi.md](rp1-dsi.md)
- **參考檔案**：[brcm,bcm2835-dsi0.yaml](../../../../sys/contrib/device-tree/Bindings/display/brcm,bcm2835-dsi0.yaml)、[bcm283x.dtsi](../../../../sys/contrib/device-tree/src/arm/broadcom/bcm283x.dtsi)、[bcm2711.dtsi](../../../../sys/contrib/device-tree/src/arm/broadcom/bcm2711.dtsi)、[bcm2835.h](../../../../sys/contrib/device-tree/include/dt-bindings/clock/bcm2835.h)、[ilitek,ili9881c.yaml](../../../../sys/contrib/device-tree/Bindings/display/panel/ilitek,ili9881c.yaml)、[bcm2835_fb.c](../../../../sys/arm/broadcom/bcm2835/bcm2835_fb.c)、[bcm2835_fbd.c](../../../../sys/arm/broadcom/bcm2835/bcm2835_fbd.c)、[bcm2835_clkman.h](../../../../sys/arm/broadcom/bcm2835/bcm2835_clkman.h)、[files.bcm283x](../../../../sys/arm/broadcom/bcm2835/files.bcm283x)、[RPI4](../../../../sys/arm64/conf/RPI4)、[reterm_stm32.c](../../../../sys/dev/iicbus/reterm_stm32.c)、[reterminal.dtso](../../reterminal.dtso)
- **狀態**：Draft（設計與前置盤點完成；**尚未實作驅動，且尚無 reTerminal 實機驗證**）

> **誠實性註記**：本文件僅記錄本倉庫原始碼與 Device Tree binding 中已核對的事實。**未**在本倉庫出現或未經實機確認的 DSI host 內部暫存器偏移量、D-PHY 時序常數與面板 DCS init sequence，一律標記為待核對項目，不作臆測。

---

## 1. Device Tree Binding 與倉庫現況核對

### 1.1 `brcm,bcm2835-dsi0.yaml` 與 DTS 節點事實

依 [brcm,bcm2835-dsi0.yaml](../../../../sys/contrib/device-tree/Bindings/display/brcm,bcm2835-dsi0.yaml)、[bcm283x.dtsi](../../../../sys/contrib/device-tree/src/arm/broadcom/bcm283x.dtsi)、[bcm2711.dtsi](../../../../sys/contrib/device-tree/src/arm/broadcom/bcm2711.dtsi) 與 [bcm2835.h](../../../../sys/contrib/device-tree/include/dt-bindings/clock/bcm2835.h)：

| 屬性 | Binding 規範（`brcm,bcm2835-dsi0.yaml`） | BCM2711 DTS 實際值（`bcm283x.dtsi` + `bcm2711.dtsi`） | 必填 |
| --- | --- | --- | --- |
| `compatible` | `enum`: `brcm,bcm2711-dsi1`、`brcm,bcm2835-dsi0`、`brcm,bcm2835-dsi1` | `bcm2711.dtsi` 將 `&dsi1` 覆寫為 `"brcm,bcm2711-dsi1"`（基礎 `bcm283x.dtsi` 為 `"brcm,bcm2835-dsi1"`） | 是 |
| `reg` | `maxItems: 1` | `dsi1: dsi@7e700000` 為 `reg = <0x7e700000 0x8c>`（預設 `status = "disabled"`） | 是 |
| `#clock-cells` | `const: 1` | `<1>` | 是 |
| `clocks` | 3 項：DSI PLL（analog PHY）、DSI ESC clock、DSI pixel clock | `<&clocks BCM2835_PLLD_DSI1>`（ID `35`）、`<&clocks BCM2835_CLOCK_DSI1E>`（ID `48`）、`<&clocks BCM2835_CLOCK_DSI1P>`（ID `50`） | 是 |
| `clock-names` | `["phy", "escape", "pixel"]` | `"phy", "escape", "pixel"` | 是 |
| `clock-output-names` | 必須存在（meta-schema 註解預期為 byte / DDR2 / DDR clock） | `"dsi1_byte"`, `"dsi1_ddr2"`, `"dsi1_ddr"` | 是 |
| `interrupts` | `maxItems: 1` | `bcm283x.dtsi` 預設 `<2 12>`；`bcm2711.dtsi` 覆寫 `&dsi1` 為 `<GIC_SPI 108 IRQ_TYPE_LEVEL_HIGH>`（參考：`&dsi0` 為 `<GIC_SPI 100 IRQ_TYPE_LEVEL_HIGH>`） | 是 |
| `power-domains` | `maxItems: 1` | binding 允許但未列為 required（上述兩份 `.dtsi` 節點中未指定） | 否 |

> **與 Pi 5 的差異**：BCM2711 DSI 屬於 VideoCore / VC4 顯示子系統（`dsi@7e700000`），與 Pi 5 RP1 南橋的 `raspberrypi,rp1dsi`（見 [rp1-dsi.md](rp1-dsi.md)）在暫存器空間、時脈樹與互斥機制上完全不同，不可共用驅動程式碼。

### 1.2 FreeBSD 既有 BCM2835/BCM2711 顯示與時脈缺口

- **Framebuffer（`bcm2835_fb.c` / `bcm2835_fbd.c`）**：
  - 在 [files.bcm283x](../../../../sys/arm/broadcom/bcm2835/files.bcm283x) 中，`bcm2835_fb.c` 為 `optional sc`（`syscons`），`bcm2835_fbd.c` 為 `optional vt`（`vt(4)`）。
  - 兩者皆只匹配 `"broadcom,bcm2835-fb"` 與 `"brcm,bcm2708-fb"`，透過 VideoCore mailbox property（`bcm2835_mbox_fb_get_w_h()`、`bcm2835_mbox_fb_get_bpp()`、`bcm2835_mbox_fb_init()`）取得韌體配置的靜態 framebuffer，預設目標深度 `FB_DEPTH = 24`。
  - `bcm2835_fbd.c` 額外支援從 `/chosen` `bootargs` 解析 `bcm2708_fb.fbswap=1`、讀取 `bcm2835_mbox_fb_get_pixel_order()` 調整 `vt_config_cons_colors()`（24/32 bpp RGB 順序），並提供 `resync` sysctl 重新與 VideoCore 同步。
  - **缺口**：兩者皆無法直接控制 `dsi@7e700000`、下發 MIPI DCS 面板初始化命令、管理面板上電時序或動態切換模式。
- **時脈管理（`bcm2835_clkman.h`）**：
  - [bcm2835_clkman.h](../../../../sys/arm/broadcom/bcm2835/bcm2835_clkman.h) 目前僅定義 `BCM_GPIO0_CLKSRC`、`BCM_GPIO1_CLKSRC`、`BCM_GPIO2_CLKSRC` 與 `BCM_PWM_CLKSRC`，**尚未**支援 `BCM2835_PLLD_DSI1`、`BCM2835_CLOCK_DSI1E` 或 `BCM2835_CLOCK_DSI1P`。
- **核心設定（`RPI4`）**：
  - [RPI4](../../../../sys/arm64/conf/RPI4) 僅在 `GENERIC` 上額外啟用 `device gpiokeys` 與 `device spigen`，尚未包含任何 `brcm,bcm2711-dsi1`、VC4 KMS 或 `ILI9881C/D` 面板驅動。

---

## 2. 設計路線權衡：原生 `brcm,bcm2711-dsi1` + `vt(4)` fbdev vs VC4 KMS 管線

| 評估面向 | 路線 A：最小原生 `brcm,bcm2711-dsi1` + `vt(4)` fbdev | 路線 B：導入／對接 VC4 KMS 顯示管線 |
| --- | --- | --- |
| **工程範圍** | **小至中等**：只需實作 DSI1 時脈控制、最小 DSI host 初始化、DCS 指令傳輸與靜態單一模式 `fb_if` / `fbd` 子裝置。 | **大**：除了 DSI1 與面板外，還需涵蓋 HVS（`hvs@7e400000`）、pixel valve、DRM/KMS atomic modesetting、GEM/DMA 配置與使用者空間合成器介面。 |
| **開機交接（`bcm2835_fbd`）** | 需明確規範誰擁有 `vt(4)` 主控台與顯示輸出：若 `bcm2711-dsi1` 僅在 opt-in tunable 啟用且面板初始化成功後才 attach `fbd`，失敗時可安全保留 `bcm2835_fbd`（HDMI）或序列埠主控台。 | 可由 DRM/KMS 統一接管 scanout，並依 DRM 標準流程卸載或取代 `bcm2835_fbd`；但在管線未完全就緒前，除錯與 fallback 複雜度較高。 |
| **功能上限** | 僅滿足靜態開機 console、`vt(4)` 文字／簡易 fbdev 繪圖與 bring-up 測試圖樣；**不支援**硬體加速、多螢幕熱插拔或現代 Wayland/DRM atomic 應用。 | 支援標準 KMS、雙螢幕（HDMI + DSI）、硬體層級旋轉／合成與 DRM 工具生態。 |
| **對 `bcm2835_clkman` 依賴** | 仍需補齊 `phy` / `escape` / `pixel` 三條時脈設定（或先透過驗證過的 firmware/clock 介面配置）。 | 同樣需要完整的 BCM2711 時脈與 power-domain 管理。 |
| **維護風險** | 程式碼量少、容易與 `reterminal.dtso` 的 opt-in 策略隔離，不影響現有 HDMI 使用者。 | 與 FreeBSD 既有的 VC4/DRM 移植狀態高度耦合，驗證矩陣遠大於單一面板 bring-up。 |

### 建議策略

在尚未取得 reTerminal 實機與完成 `STM32G030F6` 暫存器驗證前，建議先採用 **「兩階段」策略**：

1. **Bring-up 階段優先評估路線 A（或韌體先點亮 + 驗證 `bcm2835_fbd`）**：降低初期變數，先用最小路徑確認 `phy`/`escape`/`pixel` 時脈、`STM32G030F6` 上電時序與 `ILI9881C/D` DCS init 能穩定出圖。
2. **正式產品／桌面情境再評估路線 B**：待硬體基準確立且明確需要多輸出、硬體旋轉或 Wayland/DRM 生態時，再規劃對接 VC4 KMS 顯示管線，並保留明確的 `bcm2835_fbd` fallback 機制。

---

## 3. `ILI9881C` vs `ILI9881D` 面板 Bring-up 需求

### 3.1 Device Tree 與解析度基準

- **原生解析度**：依 [reterminal.dtso](../../reterminal.dtso) 與 [reterminal-dsi.md](reterminal-dsi.md)，reTerminal 內建 5 吋 IPS 面板為**原生直向 `720×1280`**。
- **Binding 現況**：倉庫內已包含 [ilitek,ili9881c.yaml](../../../../sys/contrib/device-tree/Bindings/display/panel/ilitek,ili9881c.yaml)，但**未包含** `ilitek,ili9881d` 的 YAML binding。`ilitek,ili9881c.yaml` 的關鍵規範如下：
  - `compatible`：必須為「特定面板型號」搭配 `"ilitek,ili9881c"` 兩項字串。
  - 必填屬性：`compatible`、`power-supply`、`reg`。
  - 可選屬性：`backlight`、`port`、`reset-gpios`、`rotation`。

### 3.2 `ILI9881C` 與 `ILI9881D` 核對重點

| 項目 | `ILI9881C` | `ILI9881D` | Bring-up 處理原則 |
| --- | --- | --- | --- |
| **Repo DT binding** | 有 [ilitek,ili9881c.yaml](../../../../sys/contrib/device-tree/Bindings/display/panel/ilitek,ili9881c.yaml) | 倉庫內無獨立 YAML binding | 實機確認實際 IC 變體後再定案 DT `compatible` |
| **解析度與方向** | 原生直向 `720×1280` | 原生直向 `720×1280` | 兩種變體皆以實機畫面與面板規格書為準 |
| **DCS init sequence** | **待核對**（倉庫無 init sequence） | **待核對**（不可直接假設與 `ILI9881C` 完全相同） | 實作前須依上游 Linux 對應面板驅動與實機批次確認 |
| **Power / Reset** | 由載板 `STM32G030F6` 控制（見下節） | 同左 | 不可假設 BCM2711 GPIO 直連 panel `reset-gpios` |

### 3.3 與 `reterm_stm32.c` 的上電時序串接

[reterm_stm32.c](../../../../sys/dev/iicbus/reterm_stm32.c) 目前為 Phase 1 安全骨架，受雙重閘門保護（詳見 [reterminal-stm32.md](reterminal-stm32.md)）：

- 執行期開關：`hw.reterm_stm32.enable=0`（預設關閉，未開啟前不進行暫存器存取）。
- 編譯期開關：`RETERM_STM32_HW_VERIFIED=0`（在實機核對 `0x45` / `0x56` 韌體暫存器映射表前，禁止寫入）。

未來 DSI host 與面板驅動在上電／下電時必須遵守以下抽象順序（實際延遲毫秒數與暫存器位元須待實機核對）：

1. 透過 `reterm_stm32` 開啟面板供電並釋放 LCD reset（待 `RETERM_STM32_HW_VERIFIED=1` 後實作）。
2. 初始化 `brcm,bcm2711-dsi1` 的 `phy` / `escape` / `pixel` 時脈與 D-PHY。
3. 以 LP（Low-Power）模式透過 DSI 下發確認過的 `ILI9881C` 或 `ILI9881D` DCS init sequence（包含離開 sleep 與開啟 display）。
4. 切換至 HS video mode 開始輸出像素（先以純色／彩條測試圖樣驗證）。
5. 最後透過 `reterm_stm32` 的 `backlight(9)` 介面逐步開啟背光，避免初始化過程出現閃白或殘影。

### 3.4 預設旋轉方向與觸控協調

- **預設方向**：建議驅動層維持面板**原生直向 `720×1280`** 作為預設基準，避免在核心 framebuffer 層額外引入 CPU 軟體旋轉開銷與座標語意混淆。
- **橫向使用情境（`1280×720`）**：若使用者空間或桌面環境需要 90°/270° 橫向顯示，必須同步調整觸控座標映射。如 [reterminal.dtso](../../reterminal.dtso) 註解所述，直連 `GT911` 時需搭配 `touchscreen-swapped-x-y` 與 `touchscreen-inverted-x` / `touchscreen-inverted-y`（且依 DT binding 慣例，軸反轉先於 X/Y 交換套用）。

---

## 4. 分階段 Bring-up 計畫

1. **前置階段（已完成，無硬體）**：完成 DT binding 核對、`reterminal.dtso` overlay、`reterm_stm32.c` 安全骨架與本規格文件。
2. **階段 1（實機基準與 STM32 解鎖）**：在 reTerminal 實機完成 `i2c1` 掃描、確認 `STM32G030F6` 位址（`0x45` vs `0x56`）與韌體版本、解鎖 [reterminal-stm32.md](reterminal-stm32.md) 所列暫存器檢查項目並驗證背光與 reset 控制。
3. **階段 2（DSI 時脈與 Host 初始化）**：補齊 `bcm2835_clkman` 所需的 `BCM2835_PLLD_DSI1`、`BCM2835_CLOCK_DSI1E`、`BCM2835_CLOCK_DSI1P` 控制，實作 `brcm,bcm2711-dsi1` 暫存器映射與 opt-in attach 機制。
4. **階段 3（面板點亮與測試圖樣）**：依實機 IC（`ILI9881C` 或 `ILI9881D`）下發經核對的 DCS init sequence，先輸出靜態純色／彩條確認 timing、極性與色彩順序（RGB/BGR）。
5. **階段 4（`vt(4)` / KMS 整合與 fallback）**：決定接回 `vt(4)` fbdev（與 `bcm2835_fbd` 明確交接／fallback）或推進至 VC4 KMS 管線，並與觸控座標方向完成聯調。

---

## 5. 開放硬體與暫存器驗證清單

在撰寫任何 `brcm,bcm2711-dsi1` 或面板驅動程式碼前，必須透過官方文件、上游 Linux 驅動或 reTerminal 實機確認下列項目：

- [ ] **DSI1 暫存器定義**：核對 `dsi@7e700000`（長度 `0x8c`）內各控制、FIFO、DCS 傳輸、時序與 D-PHY 暫存器偏移量與位元定義（本倉庫目前不含這些定義）。
- [ ] **BCM2711 DSI1 時脈配置**：確認 `BCM2835_PLLD_DSI1`（`35`）、`BCM2835_CLOCK_DSI1E`（`48`）、`BCM2835_CLOCK_DSI1P`（`50`）在 BCM2711 CPRMAN 的實際暫存器偏移、分頻公式與鎖定序列，以及是否與 HDMI 共用 PLL。
- [ ] **Power Domain 需求**：確認 `brcm,bcm2711-dsi1` 是否需要透過 VideoCore mailbox 或 power-domain 介面先啟用顯示電源域才能存取 `0x7e700000`。
- [ ] **實際面板 IC 與 DCS init sequence**：確認實機批次使用的是 `ILI9881C` 還是 `ILI9881D`，並保存經實機驗證的 DCS 初始化命令序列、lane 數、pixel clock 與 porch timing。
- [ ] **上電／下電／Reset 時序**：確認 `STM32G030F6` 控制面板電源與 reset 的實際暫存器與所需等待延遲（同步更新至 [reterminal-stm32.md](reterminal-stm32.md)）。
- [ ] **GIC 中斷驗證**：在 BCM2711 上確認 `<GIC_SPI 108 IRQ_TYPE_LEVEL_HIGH>` 實際對應的 DSI1 中斷來源與清除方式。
- [ ] **與 `bcm2835_fbd` 的開機交接**：實測同時連接 HDMI 與啟用 DSI1 時，`vt(4)` console 綁定順序與 DSI1 init 失敗時的 fallback 行為是否安全。
