# RP1 DesignWare I2S 驅動設計規格（`snps,designware-i2s`）

- **目標硬體**：Raspberry Pi 5（BCM2712 + RP1 南橋）上的 Synopsys DesignWare I2S IP（`snps,designware-i2s`）
- **核心實例**：`rp1_i2s0`（`0x400a0000`，clock producer / master）、`rp1_i2s1`（`0x400a4000`，clock consumer / slave）；硬體另有 `i2s2`（GPIO 28–33 / 42–47 mux，見 `rp1_gpio.c`）
- **預計檔案**：`src/sys/arm64/broadcom/bcm2712/rp1_i2s.c`（並擴充 `rp1_clk.c`、`rp1-common.dtsi` 與 `src/sys/conf/files.arm64`）
- **狀態**：播放（PIO/IRQ）已實作，在 QEMU 以暫存器模型驗證，尚未實機測試（2026-12-25）。錄音、DMA 與需要 I2C 設定的 DAC 還沒做。以下是動工前的設計，以程式碼為準

---

## 1. 現有程式碼基礎與落差盤點

依目前倉庫程式碼（`src/sys/arm64/broadcom/bcm2712/`）盤點結果：

| 元件 | 現況 | 缺口 / 需配合事項 |
| --- | --- | --- |
| `rp1.c` | PCIe BAR 1（`RP1_PERIPH_BASE = 0x40000000u`）掛載為 `simplebus`；依序 attach `fixed-clock` → `raspberrypi,rp1-clocks` → `raspberrypi,rp1-gpio` → `RP1_ORDER_OTHER`；MSI-X 支援 `RP1_NIRQS = 61`（支援 `LEVEL_HIGH` / `EDGE_RISING`）。 | I2S 屬於 `RP1_ORDER_OTHER`，自動於時脈與 GPIO 之後 attach；可直接透過 `bus_alloc_resource_any()` 取得 BAR 1 偏移量與 RP1 IRQ。 |
| `rp1_clk.c` | 僅實作 `RP1_PLL_SYS_CORE`、`RP1_PLL_SYS`、`RP1_PLL_SYS_SEC`、`RP1_PLL_SYS_PRI_PH` 與 12 個周邊時脈（`RP1_CLK_SYS`、`SLOW_SYS`、`UART`、`ETH`、`PWM0/1`、`MIPI0/1_CFG`、`ETH_TSU`、`ADC`、`SDIO_TIMER/ALT_SRC`）。 | **尚未實作 `RP1_PLL_AUDIO*` 與 `RP1_CLK_I2S`**；且 `rp1_periph_set_freq()` 目前僅使用整數除數並將 `frac` 歸零（`WR4(clk, sc->frac, 0)`），無法滿足精準音訊取樣率（如 44.1 kHz）。 |
| `rp1_gpio.c` | 已內建完整 54 pin 的 `rp1_funcs` 對應表，支援 `fdt_pinctrl`（`pins` / `function` / bias / slew / drive-strength）。 | `i2s0` 與 `i2s1` 的 pinmux 函式名稱已就緒（見第 4 節），可直接於 DTS 宣告。 |
| `rp1_pwm.c` | 參考範本：透過 `clk_get_by_ofw_index()` + `clk_set_assigned()` + `clk_enable()` 取得時脈，以 `MTX_DEF` 保護暫存器。 | `rp1_i2s` 可沿用相同的 FDT / `clk` / `simplebus` attachment 模式。 |
| `bcm2712_dma40.h` | **BCM2712 端**的 40-bit DMA 介面（`bcm_dma40_alloc_cyclic()` 等），目前僅供 `bcm2712_hdmi_audio.c` 使用。 | RP1 位於 PCIe 下游，**不能直接用 BCM2712 DMA40 驅動 RP1 內部 DREQ**；RP1 有獨立的 Synopsys DW-AXI-DMAC（`rp1_dma`），目前樹內尚未實作。 |
| `rp1-common.dtsi` | 位於 `src/sys/contrib/device-tree/src/arm64/broadcom/rp1-common.dtsi`，目前包含 `rp1_clocks`、`rp1_i2c0..6`、`rp1_gpio`、`rp1_eth`、`rp1_csi0/1`、`rp1_usb0/1`。 | **尚未定義 `rp1_i2s0`、`rp1_i2s1`、`rp1_dma` 節點**（需透過 DTS/overlay 補齊）。 |
| `bcm2712_hdmi_audio.c` | 樹內既有的 `sound(4)` 驅動範本（`#include <dev/sound/pcm/sound.h>`、`mixer_if.h`、`chn_intr()`、`snd_dbuf`）。 | 可直接沿用 `pcm` 註冊、`channel_if.m` 方法結構與 `sysctl` 診斷慣例。 |

---

## 2. FreeBSD `sound(4)` 整合設計

### 2.1 `pcm` 與 `channel_if.m`

參考 `bcm2712_hdmi_audio.c`，以 `pcm_register()` 註冊 DSP 裝置，並掛載播放（`PCMDIR_PLAY`）與（可選）錄音（`PCMDIR_REC`）通道：

- `channel_init`：保存 `struct snd_dbuf *` 與 `struct pcm_channel *`，配置環形緩衝區（`sndbuf_alloc()` 或 DMA 共享緩衝區）。
- `channel_setformat`：初期支援 `SND_FORMAT(AFMT_S16_LE, 2, 0)` 與 `SND_FORMAT(AFMT_S32_LE, 2, 0)`（對應 DesignWare I2S `TCR`/`RCR` 的 `WLEN` 與 `I2S_TXFFR`/`RXFFR` 32-bit 寫入寬度）；24-bit（`AFMT_S24_LE`）視需求列為第二階段。
- `channel_setspeed`：依目標取樣率（初期鎖定 `44100`、`48000` Hz，擴充 `96000`、`192000` Hz）計算 `i2sclk` 與 `CCR` 分頻比，僅在 `rp1_i2s0`（master）模式調整時脈。
- `channel_setblocksize`：依 DMA period 或 PIO 中斷門檻（TX FIFO trigger level）回報對齊後的 block size，避免 `chn_intr()` 頻率過高。
- `channel_trigger`：
  - `PCMTRIG_START`：先清 FIFO（`TFF`/`RFF`）、啟用 `TER`/`RER` 與通道 `TERx`/`RERx`、設定 `CER`；若使用 DMA 則先備妥描述符再啟動 `ITER`/`IRER` 與 `CER`（避免 underrun）。
  - `PCMTRIG_STOP` / `PCMTRIG_ABORT`：依序停用 DMA/中斷 → 停用 `CER` → 停用 `TER`/`RER`。
- `channel_getptr`：DMA 模式回報環形緩衝區消費偏移（對齊 frame boundary）；PIO 模式回報軟體 ring index。
- `channel_getcaps`：回報支援格式與取樣率清單。

### 2.2 鎖定與中斷模型

- 採 `sound(4)` 慣例的 `CHN_LOCK`（channel lock）保護通道狀態與緩衝區指標，硬體暫存器存取（若為 PIO TX/RX 共用或 `CER`/`IER` 讀改寫）另以 `sc->mtx`（`MTX_DEF`）保護。
- 若使用 `FILTER_HANDLED` + `INTR_TYPE_AV | INTR_MPSAFE` 或 ithread handler：PIO 模式下於 ISR 填滿 FIFO 至水位上限，跨過一個 period 時呼叫 `chn_intr()`；需避免在 spinlock 內呼叫 `chn_intr()`。

---

## 3. 時脈樹（`MCLK` / `BCLK` / `LRCLK`）

`src/sys/contrib/device-tree/include/dt-bindings/clock/raspberrypi,rp1-clocks.h` 已定義以下 ID：

- `RP1_PLL_AUDIO_CORE`（1）、`RP1_PLL_AUDIO`（4）、`RP1_PLL_AUDIO_PRI_PH`（8）、`RP1_PLL_AUDIO_SEC`（10）、`RP1_PLL_AUDIO_TERN`（44，RP1B0）
- `RP1_CLK_AUDIO_IN`（19）、`RP1_CLK_AUDIO_OUT`（20）、`RP1_CLK_I2S`（21）

規劃需求：

1. **補齊 `rp1_clk.c`**：新增 `RP1_PLL_AUDIO_CORE` / `RP1_PLL_AUDIO` / `RP1_PLL_AUDIO_SEC` 與 `RP1_CLK_I2S` 節點定義，並讓 `rp1_periph_set_freq()` 支援 16-bit fractional divider（`sc->frac`），否則 44.1 kHz 家族（11.2896 MHz / 22.5792 MHz）誤差過大。
2. **Master（`rp1_i2s0`）**：
   - `BCLK = sample_rate * frame_bits`（例如 48 kHz × 32-bit × 2ch = 3.072 MHz）。
   - `i2sclk` 一般設為 `BCLK * 1` 或透過 DesignWare `CCR`（Clock Configuration Register）分頻產生 `SCLK`/`WS`；若外部 Codec 需要 `MCLK`（256×fs 或 512×fs），須另由 `RP1_CLK_AUDIO_OUT` 或 `GPCLK` 輸出。
   - **重要**：RP1 上的 `rp1_i2s0` 與 `rp1_i2s1` 為獨立硬體方塊（`i2s0` 為 master、`i2s1` 為 slave），不像舊版 BCM2835/BCM2711 由單一方塊切換角色。
3. **Slave（`rp1_i2s1`）**：
   - `BCLK`/`LRCLK` 由外部 Codec/HAT 提供，僅需啟用 `RP1_CLK_I2S` 作為邏輯時脈（`i2sclk`）與正確配置 `CCR`。

---

## 4. DMA 路徑：RP1 DMA vs. PIO/Polling 備援

### 4.1 為什麼不能直接使用 `bcm2712_dma40.h`

`bcm2712_dma40.h` 封裝的是 BCM2712 端 40-bit DMA 控制器（透過 BCM2712 DREQ 與 `bcm_dma40_alloc_cyclic()` 服務 HDMI audio）。RP1 的 `snps,designware-i2s` 位於 PCIe BAR 1 後方，其 TX/RX FIFO 的 DREQ 訊號僅接至 RP1 內部的 **DW-AXI-DMAC（`rp1_dma`）**，因此**無法**直接把 `rp1_i2s` 交給 `bcm2712_dma40`。

### 4.2 分階段策略

- **階段 1（PIO / 中斷驅動備援，先行 Bring-up）**：
  - 使用 DesignWare I2S 內建 TX/RX FIFO（每 lane 深度有限，常見為 8 或 16 words，實作時需讀 `I2S_COMP_PARAM_1` 確認）與 `TXDA`（TX FIFO empty threshold）/ `RXDA`（RX FIFO available）中斷。
  - 在 RP1 MSI-X（`rp1.c`）下由 driver 填入 `TXDMA`/`LTXD`+`RTXD`（或逐通道 `LTHR`/`RTHR`）。
  - 優點：不依賴尚未實作的 `rp1_dma`，可獨立驗證時脈、`pinctrl`、`sound(4)` 與外部 DAC 波形。
  - 風險：在高取樣率（≥96 kHz）或系統負載高時容易發生 underrun/overrun，必須透過 sysctl 記錄 `underruns`/`overruns` 計數器並明確標註為 fallback。
- **階段 2（RP1 DMA 正式路徑）**：
  - 新增 RP1 DW-AXI-DMAC 驅動（例如 `rp1_dma.c`，對應 `snps,axi-dma-1.01a`），提供 cyclic scatter-gather 介面（語意對齊 `bcm2712_dma40.h` 的 `alloc_cyclic`/`sync`/`start`/`stop`/`position`）。
  - `rp1_i2s` 在 `dmas` 屬性存在且 `rp1_dma` 可用時自動走 DMA（寫入 `TXDMA` / 讀取 `RXDMA` 暫存器），並設定 `dma-maxburst = <4>`；否則退回階段 1 的 PIO 中斷模式。

---

## 5. DTS / Overlay 與 Pinmux 需求

`rp1-common.dtsi` 尚未包含 I2S 節點。建議於 `rp1-common.dtsi` 新增基礎節點（預設 `status = "disabled"`），並以 DT overlay（`*.dtso`）針對特定 I2S HAT 啟用與綁定 `pinctrl-0`。

### 5.1 基礎 DTS 節點（草案）

```dts
rp1_i2s0: i2s@400a0000 {
	compatible = "snps,designware-i2s";
	reg = <0x0 0x400a0000 0x0 0x1000>;
	interrupts = <14 IRQ_TYPE_LEVEL_HIGH>; /* RP1_INT_I2S0 = 14 */
	clocks = <&rp1_clocks RP1_CLK_I2S>;
	clock-names = "i2sclk";
	#sound-dai-cells = <0>;
	/* dmas = <&rp1_dma ...>; dma-names = "tx", "rx"; (階段 2 補齊) */
	status = "disabled";
};

rp1_i2s1: i2s@400a4000 {
	compatible = "snps,designware-i2s";
	reg = <0x0 0x400a4000 0x0 0x1000>;
	interrupts = <15 IRQ_TYPE_LEVEL_HIGH>; /* RP1_INT_I2S1 = 15 */
	clocks = <&rp1_clocks RP1_CLK_I2S>;
	clock-names = "i2sclk";
	#sound-dai-cells = <0>;
	status = "disabled";
};
```

> **已核對確認**：對照官方 Linux `rp1_mfd.h` 與 `clk-rp1.c`，`RP1_INT_I2S0 = 14`、`RP1_INT_I2S1 = 15`（緊接在 `rp1_i2c0..6` 的 IRQ 7–13 之後），且 `RP1_CLK_I2S` 的 `auxsrc` 0..2 為 `xosc`、`pll_audio`、`pll_audio_sec`（`ctrl = 0x0b4`、`div_int = 0x0b8`、`div_int_max = 0xff`），已同步寫入 `rp1-common.dtsi`。

### 5.2 Pinmux（對照 `rp1_gpio.c`）

依 `rp1_gpio.c` 的 `rp1_funcs[]` 表，GPIO 18–27 已定義 `i2s0`（func 2）與 `i2s1`（func 4）：

| Pin | `i2s0` (func 2) | `i2s1` (func 4) | 常見 40-pin Header I2S 用途 |
| --- | --- | --- | --- |
| `gpio18` | `i2s0` | `i2s1` | BCLK（Bit Clock） |
| `gpio19` | `i2s0` | `i2s1` | LRCLK / WS（Frame Sync） |
| `gpio20` | `i2s0` | `i2s1` | DIN（SDO from Codec / RX） |
| `gpio21` | `i2s0` | `i2s1` | DOUT（SDI to Codec / TX） |
| `gpio22`–`gpio27` | `i2s0` | `i2s1` | 額外 TX/RX data lanes（最多 4 bidirectional） |

Overlay 中只需設定 `pins = "gpio18", "gpio19", "gpio20", "gpio21"; function = "i2s0";`（並視需要設定 `bias-disable;`），`rp1_gpio_configure_pins()` 即可自動套用。

---

## 6. 驗證計畫

1. **Attach 與暫存器讀寫**：啟動後確認 `dmesg` 出現 `rp1_i2s0`、讀取 `I2S_COMP_VERSION` / `I2S_COMP_PARAM_1` / `I2S_COMP_PARAM_2` 並與 Synopsys DW-I2S spec 比對 FIFO 深度與支援位元寬度。
2. **時脈與波形量測**：以邏輯分析儀或示波器量測 GPIO18（BCLK）與 GPIO19（LRCLK），確認 48 kHz（BCLK = 3.072 MHz）與 44.1 kHz（BCLK = 2.8224 MHz）頻率與誤差（目標 < ±0.1%）。
3. **聲音播放測試**：`cat /dev/sndstat` 確認裝置出現；以 `mpg123` / `play` / 正弦波 WAV（S16_LE / S32_LE、48 kHz / 44.1 kHz）輸出至 I2S DAC（如 PCM5102A），檢查 `sysctl` 的 `underruns` 計數與聽覺失真。
4. **長時間穩定度**：連續播放 1 小時以上（含高 CPU 負載情境），紀錄階段 1 PIO 模式 vs. 階段 2 DMA 模式的 underrun 數與 CPU 使用率差異。
5. **Pinmux 衝突檢查**：確認啟用 `i2s0` 時不會與 `spi1`、`pwm0` 或 `rp1_gpio` 既有使用者衝突。

---

## 7. 待決問題（Open Questions）

1. **IRQ 與 DREQ 編號**：需以官方 Raspberry Pi `rp1.dtsi` 核對 `rp1_i2s0` / `rp1_i2s1` 的實際 RP1 MSI-X IRQ 編號、位址範圍與 `rp1_dma` DREQ 編號。
2. **階段 1 是否先做 PIO**：要直接啟動 `rp1_dma.c` 開發，還是先以 PIO 中斷模式完成 `rp1_i2s.c` + `rp1_clk.c` 音訊驗證？
3. **`rp1_clk.c` fractional divider 與 `RP1_PLL_AUDIO` 策略**：是否允許動態調整 `RP1_PLL_AUDIO`（需確保不影響其他 audio 區塊），或先固定 `RP1_PLL_AUDIO` 並啟用 `RP1_CLK_I2S` 16-bit 小數分頻？
4. **Simple-audio-card / Codec 控制模型**：若目標 HAT 需要 I2C Codec 初始化（如 WM8960、TAS5805M），FreeBSD 端要採用獨立小驅動、`i2c(8)` userland script，或規劃簡化的 codec/DAI 綁定？
5. **錄音（`PCMDIR_REC`）與多通道（>2ch）優先序**：第一版是否僅交付立體聲播放（`rp1_i2s0` TX），還是同步涵蓋 RX 與 `rp1_i2s1` slave 模式？
