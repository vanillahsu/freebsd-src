# BCM2712 HDMI KMS 設計規格：Hotplug、Modeset 與真實 Vblank

> 日期：2026-12-31
> 狀態：Draft（介面骨架已加入 `rpi_kms.c`，沒有新功能，尚未存取顯示硬體）
> 目標硬體：Raspberry Pi 5 Model B Rev 1.1（BCM2712）
> 程式碼依據：[`rpi_kms.c`](../../../../sys/arm64/broadcom/bcm2712/rpi_kms.c)、[`rpi_kms_drm.h`](../../../../sys/arm64/broadcom/bcm2712/rpi_kms_drm.h)、[`bcm2712_hdmi_audio.c`](../../../../sys/arm64/broadcom/bcm2712/bcm2712_hdmi_audio.c)。
> 相關規格：[rpi-kms-next.md](rpi-kms-next.md)、[graphics-vc6-v3d-iommu.md](graphics-vc6-v3d-iommu.md)。

本規格聚焦於在既有 [`rpi_kms.c`](../../../../sys/arm64/broadcom/bcm2712/rpi_kms.c) 之上，以最小破壞與可回退（fallback-safe）的方式加入 **HDMI Hotplug（HPD）**、**EDID 讀取**、**解析度切換（Modeset）**與 **真實硬體 Vblank**。所有既有暫存器偏移與函式名稱均已對照 repo 原始碼；**尚未由上游 Linux 原始碼或實機驗證的硬體暫存器位址與位元定義一律不在此臆測填寫**，統一列於第 5 節。

---

## 1. Pi 5 Rev 1.1 已驗證顯示節點（`ofwdump -a`，2026-12-31）

以下節點名稱與位址為 2026-12-31 在 Raspberry Pi 5 Model B Rev 1.1 上透過 `ofwdump -a` 確認存在的顯示相關裝置節點；搭配 repo 內 [`graphics-vc6-v3d-iommu.md`](graphics-vc6-v3d-iommu.md) 記錄的 DTS 屬性整理如下：

| `ofwdump -a` 節點 | 狀態 | 角色 | `graphics-vc6-v3d-iommu.md` 記錄之 `compatible` / 中斷 / 相依 |
|---|---|---|---|
| `hvs@107c580000` | `disabled` | Hardware Video Scaler（Display List 合成） | `brcm,bcm2712-hvs`；`disp_intr`: `2`（`ch0-eof`）、`9`（`ch1-eof`）、`16`（`ch2-eof`）；時脈：`firmware_clocks 4`（`core`）、`16`（`disp`） |
| `mop@7c500000` | `disabled` | Memory Output Pipeline（主輸出管線） | `brcm,bcm2712-mop`；`disp_intr`: `1` |
| `moplet@7c501000` | `disabled` | 次級輸出管線（MOPlet） | `brcm,bcm2712-moplet`；`disp_intr`: `0` |
| `pixelvalve@7c410000` | `disabled` | PixelValve 0（HDMI0 時序產生器） | `brcm,bcm2712-pixelvalve0`；`GIC_SPI 101`（`LEVEL_HIGH`） |
| `pixelvalve@7c411000` | `disabled` | PixelValve 1（HDMI1 時序產生器） | `brcm,bcm2712-pixelvalve1`；`GIC_SPI 110`（`LEVEL_HIGH`） |
| `hdmi@7c701400` | `disabled` | HDMI0 控制器 | `brcm,bcm2712-hdmi0`；`resets = <&dvp 1>`；`ddc = <&ddc0>`；`aon_intr` 含 `hpd-connected`/`hpd-removed` |
| `hdmi@7c706400` | `disabled` | HDMI1 控制器 | `brcm,bcm2712-hdmi1`；`resets = <&dvp 2>`；`ddc = <&ddc1>`；`aon_intr` 含 `hpd-connected`/`hpd-removed` |
| `i2c@7d508200` | `disabled` | DDC0 I2C 控制器（HDMI0 EDID） | `brcm,brcmstb-i2c`；`bsc_irq`: `1`（`GIC_SPI 242`）；97.5 kHz |
| `i2c@7d508280` | `disabled` | DDC1 I2C 控制器（HDMI1 EDID） | `brcm,brcmstb-i2c`；`bsc_irq`: `2`（`GIC_SPI 242`）；97.5 kHz |

> **註記**：
> - 在 `boot-rpi5/` 的 C0 與 D0 兩份裝置樹中，上述顯示與 DDC 節點以及中斷控制器 `7d510600`、`7c502000`、`7d517000` **全部都是 `status = "disabled"`**。`ofwdump -a` 會列出停用節點，「節點存在」不代表驅動可以直接掛上；也不能靠 `vc4-kms-v3d-pi5` 啟用，它會關掉韌體畫面（見 [RPI5.md](../RPI5.md#L571)）。
> - 新驅動的 `probe` **不可以用 `ofw_bus_status_okay()` 擋掉這些節點**，應改用 tunable 控制且預設關閉（範例：[bcm2712_hdmi_audio.c](../../../../sys/arm64/broadcom/bcm2712/bcm2712_hdmi_audio.c) 的 `hdmi_audio_probe()` 與其上方註解）。存取暫存器前仍必須照第 2.1 節檢查時脈。
> - `hdmi@7c701400` 與 `hdmi@7c706400` 的 `hd` 暫存器區塊由雙埠共用；[`bcm2712_hdmi_audio.c`](../../../../sys/arm64/broadcom/bcm2712/bcm2712_hdmi_audio.c) 目前以 `RF_ACTIVE | RF_SHAREABLE` 對應 `RES_HD`。未來 KMS 驅動若同時與音訊驅動啟用，必須維持 `hd` 的共享存取協調，不可互相覆寫對方的控制位元。

---

## 2. 既有 `bcm2712_hdmi_audio.c` 已驗證的 HDMI 狀態檢查邏輯

[`bcm2712_hdmi_audio.c`](../../../../sys/arm64/broadcom/bcm2712/bcm2712_hdmi_audio.c) 在「不干擾韌體畫面」的前提下，已實作一組安全讀取 HDMI0/HDMI1 狀態的流程。由於**在時脈未開啟時讀取 HDMI 暫存器可能導致 CPU 當機（hang）**，KMS 端在 Phase 1 探測硬體時必須沿用相同的檢查順序。

### 2.1 三段式安全檢查順序

1. **`hdmi_audio_check_clock()`**（可睡眠，透過 `hdmi_audio_fw_clock()` 呼叫 `bcm2835_firmware_property_quiet()`）
   - 依序查詢 `BCM2835_FIRMWARE_CLOCK_ID_M2MC` 的 `GET_CLOCK_STATE`（若韌體支援，確認 `BCM2835_FIRMWARE_CLOCK_STATE_ON` 且非 `NO_CLOCK`）與 `GET_CLOCK_RATE`。
   - Pi 5 上即使韌體已顯示畫面，`GET_CLOCK_RATE` 仍可能回傳 `0`，此時會退回查詢 `BCM2835_FIRMWARE_TAG_GET_CLOCK_MEASURED` 確認時脈確實在跑。
2. **`hdmi_audio_check_dvp()`**（呼叫 `hdmi_audio_dvp_read()`，僅讀不寫）
   - 先透過 `hdmi_audio_map_dvp()` 由 DT `resets` 屬性確認 parent 相容於 `brcm,brcm2711-dvp` 並映射暫存器。
   - 檢查 `DVP_SW_INIT`（`0x04`）的 `DVP_SW_INIT_PORT(port)`（`1 << (1 + port)`）不為 1（port 未處於 reset）。
   - 檢查 `DVP_MISC_CONFIG`（`0x08`）的 `DVP_MISC_NO_CLK(port)`（`1 << (3 + port)`）不為 1（108 MHz 時脈已開啟）。
3. **`hdmi_audio_check_link()`**（確認該埠已有有效 HDMI 輸出）
   - `HD_VID_CTL(port)`（`0x44 + port * 4`）已設定 `VID_CTL_ENABLE`（`1U << 31`）。
   - `HDMI_SCHEDULER_CONTROL`（`0x0e8`）符合 `SCHEDULER_HDMI`（`(1 << 0 | 1 << 1)`，requested 與 active 皆為 1）。
   - `HDMI_RAM_PACKET_CONFIG`（`0x0c4`）已設定 `RAM_PACKET_ENABLE`（`1 << 16`）。

### 2.2 已定義並讀取的暫存器（`bcm2712_hdmi_audio.c`）

| 區塊（`reg-names`） | 暫存器巨集 | 偏移 | 既有用途與已驗證位元 |
|---|---|---|---|
| `dvp` | `DVP_SW_INIT` | `0x04` | 僅讀；`DVP_SW_INIT_PORT(port)` = `1 << (1 + port)` |
| `dvp` | `DVP_MISC_CONFIG` | `0x08` | 僅讀；`DVP_MISC_NO_CLK(port)` = `1 << (3 + port)` |
| `hd`（共用） | `HD_VID_CTL(port)` | `0x44 + port * 4` | 檢查 `VID_CTL_ENABLE`（`1U << 31`）是否已有影像 |
| `hdmi` | `HDMI_SCHEDULER_CONTROL` | `0x0e8` | 檢查 `SCHEDULER_HDMI`（`1 << 0 \| 1 << 1`） |
| `hdmi` | `HDMI_RAM_PACKET_CONFIG` | `0x0c4` | 檢查 `RAM_PACKET_ENABLE`（`1 << 16`）；啟停音訊 packet slot 4 |
| `hdmi` | `HDMI_RAM_PACKET_STATUS` | `0x0cc` | 輪詢 slot 4 active 狀態 |
| `hdmi` | `HDMI_HORZA` / `HDMI_HORZB` | `0x0ec` / `0x0f0` | 由 `hdmi_audio_rate_plausible()` 讀取水平時序反推合理更新率 |
| `hdmi` | `HDMI_VERTA0` / `HDMI_VERTB0` | `0x0f4` / `0x0f8` | 同上，讀取垂直時序（註解指出 D0 stepping 的 front porch 讀值為 0） |
| `hdmi` | `HDMI_DEEP_COLOR` | `0x18c` | 僅在 `hdmi_audio_regs_sysctl()` 傾印供除錯 |
| `hdmi` | `HDMI_HOTPLUG` | `0x1c8` | **僅在 `hdmi_audio_regs_sysctl()` 傾印；位元定義尚未在 repo 內驗證或使用** |
| `phy` | `PHY_PLL_REFCLK` | `0x01c` | 比對 `PLL_REFCLK_54MHZ`（`0x2036`） |
| `phy` | `PHY_PLL_POST_KDIV` | `0x028` | 比對 `PLL_POST_KDIV_1`（`0x9`） |
| `phy` | `PHY_PLL_VCOCLK_DIV` | `0x02c` | `PLL_VCODIV_EN`（`1 << 10`）、`PLL_VCODIV_MASK`（`0x3ff`） |
| `phy` | `PHY_PLL_CFG` | `0x044` | `PLL_CFG_PDIV_MASK`（`0xf`） |
| `rm` | `RM_OFFSET` | `0x018` | `RM_OFFSET_MASK`（`0x7fffffff`），供 `hdmi_audio_pll_rate()` 換算 TMDS 頻率 |

### 2.3 TMDS 頻率反推與除錯介面

- **`hdmi_audio_find_tmds_rate()`**：依序嘗試 tunable（`hw.bcm2712_hdmi_audio.%d.tmds_rate`）→ PHY PLL 計算（`hdmi_audio_pll_rate()`，54 MHz 參考時脈、VCO 8–12 GHz）→ 韌體時脈（`BCM2835_FIRMWARE_CLOCK_ID_PIXEL_BVB` / `PIXEL`），並以 `hdmi_audio_rate_plausible()` 驗證是否符合 24/25/30/50/60/75/100/120 Hz 常見更新率。
- **`hdmi_audio_regs_sysctl()`**：掛在 `dev.bcm2712_hdmi_audio.<unit>.regs`（`CTLFLAG_SKIP`），安全檢查通過後才會傾印上述暫存器，可作為 Phase 1 實機比對韌體初始狀態與 HPD 行為的基準工具。
- **`hdmi_audio_parse_dma()`**：可依 DT `dmas` request line 辨識 SoC stepping（`10`/`17` 為 C1、`12`/`13` 為 D0），此資訊與上述 `HDMI_VERTA0` front porch 差異一樣，後續寫入模式設定時須納入考量。

---

## 3. `rpi_kms.c` 的後端抽象介面（Backend Ops）

目前 [`rpi_kms.c`](../../../../sys/arm64/broadcom/bcm2712/rpi_kms.c) 的所有顯示邏輯皆寫死為單一 console framebuffer 複製後端（`sc->screen`、`sc->mode`、`KMS_PERIOD` 軟體計時器與 `kms_dma_copy()`／CPU `memcpy()`）。為避免直接將硬體暫存器存取混入 core ioctl，建議在 `rpi_kms.c` 內部引入一組輕量 `struct kms_backend_ops`：

```c
struct kms_backend_ops {
	uint32_t	(*detect)(struct kms_softc *sc);
	int		(*get_modes)(struct kms_softc *sc,
			    const struct kms_mode **modesp, uint32_t *countp,
			    uint32_t *mm_widthp, uint32_t *mm_heightp);
	int		(*check_mode)(struct kms_softc *sc,
			    const struct kms_mode *mode);
	int		(*set_mode)(struct kms_softc *sc,
			    const struct kms_mode *mode);
	int		(*enable_vblank)(struct kms_softc *sc);
	void		(*disable_vblank)(struct kms_softc *sc);
};
```

（`connector_id`、`crtc_id` 參數將於 Phase 3 支援雙輸出時再加入，目前與 [`rpi_kms.c`](../../../../sys/arm64/broadcom/bcm2712/rpi_kms.c) 單一輸出實作一致。）

### 3.1 與既有 `rpi_kms.c` 函式的掛鉤點

| 既有函式 | 目前行為 | 掛鉤後行為（有 backend ops 時） |
|---|---|---|
| `kms_get_connector()` | 呼叫 `detect()` 與 `get_modes()`（framebuffer 後端回傳 `KMS_CONNECTED`、單一 `&sc->mode`、`mm_width = mm_height = 0`） | 硬體後端可回傳真實 `connection`、解析度清單與實體尺寸 |
| `kms_set_crtc()` | 先呼叫 `check_mode()`（只檢查、無副作用並回傳其錯誤碼；`count_connectors != 1` 回傳 `EINVAL`），於 `kms_wait_idle()` 與重新確認 `sc->master == client` 後才呼叫 `set_mode()`；失敗時不動 `sc->x`/`sc->y`/`sc->dpms` 且不呼叫 `kms_set_next()` | 硬體後端於 `set_mode()` 套用目標 mode；`mode_valid == 0` 經 `kms_off()` 停用輸出（`kms_fb_covers()` 目前仍用 `sc` 舊尺寸，支援切換解析度時須改用新模式尺寸） |
| `kms_worker()` | 以 `kms_sleep_until(..., sc->start + seq * KMS_PERIOD)` 進行 60 Hz 軟體計時 | 在 `enable_vblank()` 成功時改由硬體 vblank IRQ 更新 sequence / 時間戳並喚醒 `kms_worker`；否則退回既有 `KMS_PERIOD` 軟體計時器 |
| `kms_wait_vblank()` | 依 `kms_seq()`（`sbinuptime()` 除以 `KMS_PERIOD`）推算序列號並 `kms_sleep_until()` | 硬體 vblank 啟用期間改讀硬體計數器並以 `enable_vblank()`/`disable_vblank()` refcount 控管中斷開關 |
| `kms_off()` | 呼叫 `kms_wait_idle()` 與 `kms_console_release()` | 額外確保 `disable_vblank()`；若目前為硬體 modeset，視策略保留最後 mode 或交還韌體 console |
| `kms_load()` | 綁定 `kms_fb_backend_ops`、`kms_check_console()` + `pmap_mapdev_attr()` + `kms_dma_init()` | 依 tunable（例如 `hw.rpi_kms.hw_modeset`，預設 `0`）決定是否掛載硬體 backend；**未啟用或探測失敗時自動選用既有 `kms_fb_backend_ops`（韌體 framebuffer copy fallback）** |

### 3.2 保留既有 Fallback 行為的保證

預設實作 `kms_fb_backend_ops` 直接封裝現行行為：

- `detect`：回傳 `KMS_CONNECTED`。
- `get_modes`：回傳 `kms_mode_init()` 產生的單一 `&sc->mode`，`mm_width = mm_height = 0`。
- `check_mode`：僅接受與 `sc->mode` 寬高相符的請求，其餘回傳 `EINVAL`（無副作用）。
- `set_mode`：直接回傳 `0`（行為與現行 `kms_set_crtc()` 完全一致）。
- `enable_vblank` / `disable_vblank`：回傳 `EOPNOTSUPP` / 空函式，讓 `kms_worker()` 維持既有的 `KMS_PERIOD = SBT_1S / 60` 計時器、`bcm2712_dma40` 搬運與失敗自動退回 CPU `memcpy()` 的路徑。

此設計確保在硬體 modeset 尚未完成、或使用者未開啟 tunable、或無可用顯示硬體節點時，`rpi_kms` 的既有行為零回歸。

---

## 4. 漸進式實作階段

### 前置工作：缺少的中斷控制器與 DDC I2C 驅動

| 用途 | 節點 | `compatible` | 目前狀況 |
|---|---|---|---|
| 熱插拔（`aon_intr`） | `7d510600`，SPI 239 | `brcm,bcm2711-l2-intc`、`brcm,l2-intc` | **沒有驅動**，節點停用 |
| HVS（`disp_intr`） | `7c502000`，SPI 97 | `brcm,bcm2711-l2-intc`、`brcm,l2-intc` | **沒有驅動**，節點停用 |
| DDC（`bsc_irq`） | `7d508380`，SPI 242 | `brcm,bcm7271-l2-intc` | 有驅動（`bcm2712_l2.c`），節點啟用 |
| DDC I2C | `7d508200`、`7d508280` | `brcm,brcmstb-i2c` | **沒有驅動**，節點停用 |
| vblank | PixelValve，SPI 101、110 | — | 直接接到 GIC，不需要 L2 控制器 |

- `bcm2712_l2.c` 的 `bcm2712_l2_probe()` 只接受 `brcm,bcm7271-l2-intc`，也會拒絕停用的節點。
- **不要只在 `bcm2712_l2.c` 加上 `brcm,bcm2711-l2-intc` 字串**：兩種控制器的暫存器大小不同（`0x10` 與 `0x30`），配置與清除中斷的方式須先對照上游查證後再實作。
- Phase 1 第一版可以先**輪詢 HPD**，不必等 `brcm,bcm2711-l2-intc` 中斷驅動完成，但 `HDMI_HOTPLUG`（`0x1c8`）位元定義仍必須先查證。
- Phase 1 讀取 EDID 需要先補上 `brcm,brcmstb-i2c` 驅動（目前沒有）。

### Phase 1：EDID over DDC I2C + HPD 狀態與事件

- **目標**：在不接管 HVS/PixelValve 掃描輸出的前提下，讓 `rpi_kms` 具備真實螢幕辨識與熱插拔狀態回報。
- **工作項目**：
  1. **DDC I2C 讀取**：為 `i2c@7d508200`（HDMI0）與 `i2c@7d508280`（HDMI1）建立或重用 `brcm,brcmstb-i2c` 讀取路徑，自標準位址 `0x50` 讀取 128–256 bytes EDID（含 checksum 驗證與 E-DDC segment 選配）。
  2. **EDID 解析與 mode 清單**：解析實體尺寸（`mm_width`/`mm_height`）、preferred mode 與 DTD/CEA 時序，接入 `get_modes()`；未讀到時退回 `sc->mode`。
  3. **HPD 狀態檢查**：先依第 2.1 節順序確認時脈與 DVP 狀態，再讀取已驗證的 HPD 來源（`aon_intr` 的 `hpd-connected`/`hpd-removed` 中斷或經上游核對後的 `HDMI_HOTPLUG` 狀態位元），接入 `detect()`。
  4. **熱插拔事件與重探測**：在狀態改變時更新快取的 mode 清單並透過事件機制通知 userland（FreeBSD 端對接方式見 [rpi-kms-next.md](rpi-kms-next.md) 第 3.1 節）。
- **驗收門檻**：啟用 Phase 1 後，未修改 HVS/PV 任何暫存器的情況下，拔插 HDMI 線可正確切換 `KMS_CONNECTED` / `KMS_DISCONNECTED`，並取得實際螢幕的解析度清單與尺寸；原有畫面輸出與 `bcm2712_hdmi_audio` 不受影響。

### Phase 2：HVS / PixelValve Modeset 與真實 Vblank IRQ

- **目標**：支援動態解析度切換，並以硬體 vblank 中斷取代 `kms_worker()` 的 `KMS_PERIOD`（60 Hz）軟體計時器。
- **工作項目**：
  1. **HVS / MOP / PixelValve 初始化與接管**：在 tunable 明確開啟時，接管 `hvs@107c580000`、`mop@7c500000` / `moplet@7c501000`、`pixelvalve@7c410000`（或 `7c411000`）與對應的 HDMI controller。
  2. **Modeset 序列（`set_mode`）**：實作時脈設定（pixel/TMDS/PHY PLL）、PixelValve 時序暫存器、HDMI formatter/packet 與 HVS Display List（dlist）更新；切換失敗時須安全回滾，必要時停用硬體 backend 並提示重建 console。
  3. **真實 Vblank IRQ**：**優先使用 PixelValve 中斷（`GIC_SPI 101` / `110`，直接接到 GIC，不需 L2 控制器）**，HVS `disp_intr` `ch*-eof` 列為備案；由 ISR 記錄單調時間戳與遞增硬體 frame counter，並喚醒 `kms_worker()` 送出 `KMS_EVENT_VBLANK` / `KMS_EVENT_FLIP_COMPLETE`。
  4. **零複製預留**：將 `kms_fb` 的實體/IOVA 位置與 HVS dlist 對接評估納入本階段後期，避免雙重搬運；在此之前仍可保留 `kms_dma_copy()`。
- **驗收門檻**：可在實機切換至少兩種模式（例如 `1920x1080` ↔ `1280x720`）；`KMS_WAIT_VBLANK` 回報的間隔與目前模式真實 `vrefresh` 一致，而非固定 60 Hz 軟體計時；未開啟 tunable 時仍維持 fallback。

### Phase 3：DPMS PHY 控制與多 Connector（HDMI0 + HDMI1）

- **目標**：將電源管理與顯示拓撲擴展至完整的雙 HDMI 輸出。
- **工作項目**：
  1. **真實 DPMS PHY 控制**：取代 [`kms_set_property()`](../../../../sys/arm64/broadcom/bcm2712/rpi_kms.c) 目前僅 `memset(sc->screen, 0, ...)` 清黑的做法，依 `kms_dpms_states`（`On` / `Standby` / `Suspend` / `Off`）實際啟停 HDMI TMDS PHY、infoframe 與輸出時脈。
  2. **多物件拓撲重構**：將 [`rpi_kms.c`](../../../../sys/arm64/broadcom/bcm2712/rpi_kms.c) 內寫死的單一列舉 `KMS_ID_CRTC`、`KMS_ID_ENCODER`、`KMS_ID_CONNECTOR`、`KMS_ID_PLANE` 重構為 per-CRTC / per-connector 陣列，支援同時列舉與驅動 HDMI0 與 HDMI1（並保留與未來 `rp1_dsi` 共用抽象的彈性）。
  3. **與音訊驅動協作**：模式切換或 DPMS 關閉時通知 `bcm2712_hdmi_audio` 重新確認 `hd` / `hdmi` 連結與更新 `tmds_rate` / `N` / `CTS`，避免音訊 FIFO 在無輸出時卡住或使用錯誤取樣時脈。
- **驗收門檻**：DPMS 切換為 `Off` 時螢幕進入真正無訊號待機（而非全黑亮背光），切回 `On` 可穩定恢復；雙螢幕同時接上 HDMI0 與 HDMI1 時可分別查詢 EDID、獨立設定解析度與 page-flip。

---

## 5. 進入硬體 Modeset 實作前尚需確認的上游 Linux 事實

在撰寫任何 HVS / PixelValve / HDMI 暫存器寫入程式碼之前，**必須**先從對應 BCM2712 / VC6 支援的 Linux 核心原始碼（特別是 `drivers/gpu/drm/vc4/`）確認下列事實：

| 上游檔案 | 待確認項目（未確認前不得臆測偏移或位元） |
|---|---|
| `vc4_hdmi.c` | 1. **HPD 與 `HDMI_HOTPLUG`（`0x1c8`）**：BCM2712 的 `HOTPLUG` 暫存器實際 bit 定義、`aon_intr`（`hpd-connected`/`hpd-removed`）的 ack/clear 與 debounce 流程。<br>2. **TMDS PHY 初始化與關斷序列（DPMS）**：BCM2712 28nm PHY 的 PLL 上電、reset 釋放、lock 等待、預加重（pre-emphasis）與斷電步驟，以及 `rm`（rate manager）完整參數計算公式。<br>3. **Scrambling / HDMI 2.0 與深色（deep color）**：`HDMI_HORZA`/`HORZB`/`VERTA0`/`VERTB0` 在 BCM2712 D0 stepping 的已知差異（例如 front porch 讀值行為）與寫入格式。<br>4. **Firmware / `hd` 共用暫存器**：與 `bcm2712_hdmi_audio` 共用 `HD_VID_CTL` 時，哪些位元僅由 KMS 寫入、哪些需原子讀改寫。 |
| `vc4_hvs.c` | 1. **BCM2712 HVS 暫存器佈局與版本差異**：VC6（`hvs@107c580000`）相較 VC4/VC5 的 `SCALER_DISPCTRL`、`SCALER_DISPLIST*`、`SCALER_DISPSTAT*` 與 dlist 記憶體位址/大小。<br>2. **Display List（dlist）格式**：BCM2712 64-bit/多 word dlist descriptor 欄位定義（線性 ARGB8888/XRGB8888、stride、alpha、clipping 與結尾標記）。<br>3. **`eof` 中斷與雙緩衝同步**：`disp_intr` 上 `ch0-eof`/`ch1-eof`/`ch2-eof` 的致能/清除暫存器，以及安全切換 dlist（避免 tearing 或 underrun）的時序規則。<br>4. **MOP / MOPlet 角色**：`mop@7c500000` 與 `moplet@7c501000` 在 BCM2712 顯示管線中的初始化與中斷處理需求（是否必須寫入特定控制位元）。 |
| `vc4_crtc.c` | 1. **PixelValve 暫存器與時序換算**：BCM2712 `pixelvalve0` / `pixelvalve1` 的 `PV_CONTROL`、`PV_HORZA/B`、`PV_VERTA/B`、`PV_V_CONTROL`、`PV_INTEN`、`PV_INTSTAT` 實際偏移與位元定義（確認是否與 BCM2711 相容）。<br>2. **FIFO 與 clock divider**：不同解析度/更新率下 pixel clock 與 PixelValve FIFO / mux 設定，以及 `VC4_PV_MUX` 在 HDMI0/HDMI1 與 HVS channel 之間的對應。<br>3. **Vblank 中斷來源選擇**：確認是以 PixelValve `VFP_START` / `VSYNC_START` 還是 HVS `ch*-eof` 作為 `rpi_kms` vblank 與 flip-complete 的基準，以及停用 crtc 時的 drain 順序。 |
| 平台與記憶體（DT / IOMMU） | 1. **VC6 IOMMU 需求**：確認 HVS 掃描 `v3d_dmabuf` 實體/分散頁時，是否必須先完成 BCM2712 IOMMU（見 [graphics-vc6-v3d-iommu.md](graphics-vc6-v3d-iommu.md)）或是否可先以連續記憶體驗證。<br>2. **DDC I2C 驅動相依**：結論：**目前 repo 內沒有 `brcm,brcmstb-i2c` 驅動**（`i2c@7d508200` / `7d508280` 且節點為停用狀態），Phase 1 需補上驅動或最小 polling I2C 傳輸層。 |
