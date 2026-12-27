# Raspberry Pi 5 (BCM2712) 圖形與顯示架構規格書（VC6 / V3D 7.1 / IOMMU）

> 狀態：Draft（設計規格，尚未開始 Phase 1 實作）
> 基準：`freebsd-rpi5` 目前工作樹（freebsd-src `477d75565ce`，分支 `rpi5-support`）
> 範圍：BCM2712 圖形算繪（V3D 7.1）、顯示管線（VC6 / HVS / MOP / MOPlet / PixelValve / HDMI0/1）、記憶體管理（V3D MMU 與 BCM2712 IOMMU）以及與 `bcm2712_hdmi_audio` 的協作。

## 1. 目標與現況摘要

目前 FreeBSD on Raspberry Pi 5 僅具備韌體提供的靜態 framebuffer（透過 `bcm2835_fbd`）與 `v3d` 底層啟動／自我測試驅動，尚無 3D 加速與動態顯示模式設定（KMS）。

依 `RPI5.md` 的實機測試紀錄（2026-12-25，Pi 5 Model B Rev 1.1，16 GB，`RPI5` 核心）：

- **V3D 7.1 啟動測試**：`v3d` 模組可識別為 **V3D 7.1.10**，連續 6 次自我測試皆通過（MMU fault 觸發、hub 中斷、SMS/PM reset 與恢復）。GPU 核心尚未執行過任何實際 shader/bin/render 工作。
- **HDMI 音訊**：`bcm2712_hdmi_audio` 在 HDMI1 接 1080p60 螢幕時可建立 `pcm0` 並正常播放（透過韌體量測 `M2MC` 時脈為 648 MHz，由 PHY PLL 算出 TMDS 148.5 MHz，N/CTS = 6144/148500，underrun 與 DMA error 皆為 0）。HDMI0 未接螢幕時不建立裝置。
- **顯示輸出**：仰賴韌體建立 framebuffer；若在 `config.txt` 啟用 `vc4-kms-v3d-pi5` overlay，韌體會關閉 framebuffer，導致目前 FreeBSD 失去畫面。

本規格書定義從現行 bring-up 基準演進到完整顯示與 3D 加速的 ABI 選型、分階段里程碑、硬體／暫存器相依與驗證策略。

## 2. 既有程式碼與 DTS 盤點

### 2.1 既有核心驅動與設定

| 檔案路徑 | 現況與關鍵行為 |
|---|---|
| `src/sys/arm64/broadcom/bcm2712/v3d.c` | `brcm,2712-v3d` 驅動（目前僅編為模組，見 `src/sys/modules/v3d/Makefile` 與 `src/sys/conf/files.arm64`）。預設 `hw.v3d.enable=0`，未開啟時不映射或存取任何 V3D 暫存器。提供電源開啟、時脈設定（透過 `bcm2835_firmware`）、SMS reset、4 GB flat MMU page table 配置、hub/core IRQ、cache clean/invalidate、以及透過 `sysctl dev.v3d.0.selftest=1` 觸發的 MMU fault + reset 自我測試。**刻意不檢查 DTS `status` 屬性**（註解說明該節點平時為 disabled）。 |
| `src/sys/arm64/broadcom/bcm2712/v3d_reg.h` | 僅定義啟動測試用到的暫存器：Hub (`V3D_HUB_IDENT1..3`, `V3D_INT_*`, `V3D_GMP_*`, `V3D_MMUC_*`, `V3D_MMU_*`)、Core (`V3D_CTL_IDENT0..2`, `V3D_CTL_SLCACTL`, `V3D_CTL_L2TCACTL`, `V3D_CTL_L2TFLSTA/END`, `V3D_CLE_CT0QBA/EA`, `V3D_PTB_BPOS`, `V3D_ERR_STAT`)、SMS (`V3D_SMS_REE_CS`, `V3D_SMS_TEE_CS`)。 |
| `src/sys/arm/broadcom/bcm2835/bcm2835_wdog.c` | 提供 `bcm2712_pm_v3d_get()` 與 `bcm2712_pm_v3d_set(bool)`，透過 `BCM2712_PM_GRAFX` 的 `BCM2712_PM_GRAFX_V3DRSTN` 位元控制 V3D reset（附帶 `BCM2835_PASSWORD`）。 |
| `src/sys/arm/broadcom/bcm2835/bcm2835_fbd.c` | 支援 `broadcom,bcm2835-fb` / `brcm,bcm2708-fb`。在 `bcm_fb_check_mode()` 對 `brcm,bcm2712` 有特殊處理：已知 BCM2712 韌體回報的 `bpp` 不正確，會改由 `pitch` 反推深度（32/24/16）。 |
| `src/sys/arm64/broadcom/bcm2712/bcm2712_hdmi_audio.c` | 掛載於 `brcm,bcm2712-hdmi0` / `brcm,bcm2712-hdmi1`（需 `hw.bcm2712_hdmi_audio.enable=1` 且節點有 `dmas`）。透過 `bcm_dma40` 走 cyclic DMA 輸出立體聲 IEC 60958 PCM（32 / 44.1 / 48 kHz）。**只讀** `dvp` 暫存器確認 port 未處於 reset 且 108 MHz audio clock 開啟，避免讀取無時脈的 HDMI 暫存器造成系統當機。 |
| `src/sys/dev/drm2/` | FreeBSD 內建舊版 DRM2 子系統，已過時，不支援現代 `v3d`/`vc4` atomic KMS 或 `drm_syncobj`。 |
| `src/sys/compat/linuxkpi/` | 核心僅含基礎 LinuxKPI，不包含現代 `drm-kmod`（需另行與外部 ports/tree 整合）。 |

### 2.2 DTS 節點盤點（`bcm2712.dtsi` 與 `bcm2712-rpi-5-b-base.dtsi`）

以下資訊取自 `src/sys/contrib/device-tree/src/arm64/broadcom/bcm2712.dtsi` 與 `src/sys/contrib/device-tree/src/arm64/broadcom/bcm2712-rpi-5-b-base.dtsi`：

| 節點 / Label | `compatible` | `reg` 位址與大小 | 中斷 (`interrupts` / `parent`) | 時脈 / 重設 / 其他相依 |
|---|---|---|---|---|
| `vc4` | `brcm,bcm2712-vc6` | 無 | 無 | 頂層顯示複合裝置（aggregate/component root） |
| `hvs` | `brcm,bcm2712-hvs` | `0x10 0x7c580000` (`0x1a000`) | `disp_intr`: `2` (`ch0-eof`), `9` (`ch1-eof`), `16` (`ch2-eof`) | `clocks`: `<&firmware_clocks 4>` (`core`), `<&firmware_clocks 16>` (`disp`) |
| `mop` | `brcm,bcm2712-mop` | `0x7c500000` (`0x28`) | `disp_intr`: `1` | 顯示管線 Memory Output Pipeline |
| `moplet` | `brcm,bcm2712-moplet` | `0x7c501000` (`0x20`) | `disp_intr`: `0` | 次級輸出管線 |
| `disp_intr` | `brcm,bcm2711-l2-intc`, `brcm,l2-intc` | `0x7c502000` (`0x30`) | `GIC_SPI 97` (`LEVEL_HIGH`) | `hvs` / `mop` / `moplet` 的 L2 中斷控制器 |
| `pixelvalve0` | `brcm,bcm2712-pixelvalve0` | `0x7c410000` (`0x100`) | `GIC_SPI 101` (`LEVEL_HIGH`) | 對應 HDMI0 管線 |
| `pixelvalve1` | `brcm,bcm2712-pixelvalve1` | `0x7c411000` (`0x100`) | `GIC_SPI 110` (`LEVEL_HIGH`) | 對應 HDMI1 管線 |
| `dvp` | `brcm,brcm2711-dvp` | `0x7c700000` (`0x10`) | 無 | `clocks`: `<&clk_108MHz>`；提供 `#clock-cells = <1>`, `#reset-cells = <1>` |
| `ddc0` / `ddc1` | `brcm,brcmstb-i2c` | `0x7d508200` / `0x7d508280` (`0x58`) | `bsc_irq`: `1` / `2` (`GIC_SPI 242`) | 97.5 kHz I2C，供 EDID 讀取 |
| `hdmi0` | `brcm,bcm2712-hdmi0` | 9 組視窗（見下） | `aon_intr`: `1,2,3,7,8` (`cec-tx/rx/low`, `hpd-connected/removed`) | `resets = <&dvp 1>`, `ddc = <&ddc0>`, `clocks`: `firmware 13 (hdmi)`, `14 (bvb)`, `dvp 0 (audio)`, `clk_27MHz (cec)` |
| `hdmi1` | `brcm,bcm2712-hdmi1` | 9 組視窗（見下） | `aon_intr`: `11,12,13,14,15` (`cec-tx/rx/low`, `hpd-connected/removed`) | `resets = <&dvp 2>`, `ddc = <&ddc1>`, `clocks`: `firmware 13 (hdmi)`, `14 (bvb)`, `dvp 1 (audio)`, `clk_27MHz (cec)` |
| `v3d` | `brcm,2712-v3d` | `hub`: `0x10 0x02000000` (`0x4000`)<br>`core0`: `0x10 0x02008000` (`0x6000`)<br>`sms`: `0x10 0x02030800` (`0x700`) | `GIC_SPI 250` (hub), `GIC_SPI 249` (core0) | `power-domains = <&pm BCM2835_POWER_DOMAIN_GRAFX_V3D>`, `resets = <&pm BCM2835_RESET_V3D>`, `clocks = <&firmware_clocks 5>` |
| **`iommu`** | **目前主線 `bcm2712*.dts*` 中不存在** | — | — | 需確認由 RPi 官方 downstream DTB / overlay 提供（`brcm,bcm2712-iommu`）或需自行補入／同步 DTS |

`hdmi0` 與 `hdmi1` 皆有 9 個 `reg-names`：`hdmi`、`dvp`、`phy`、`rm`、`packet`、`metadata`、`csc`、`cec`、`hd`。其中 `hd`（`0x7c720000`, size `0x100`）為兩個 HDMI port 共用（`bcm2712_hdmi_audio.c` 已以 `RF_SHAREABLE` 映射）。

> **關鍵發現**：`src/sys/contrib/device-tree/src/arm64/broadcom/bcm2712.dtsi` 內**沒有任何 `iommu` 節點**（也無 `brcm,bcm2712-iommu` 字串）。此外 `bcm2712.dtsi` 的 `hdmi0`/`hdmi1` 也未包含 `dmas` 屬性；`bcm2712_hdmi_audio.c` 是依賴執行時期由 RPi 官方 DTB（`boot-rpi5/bcm2712-rpi-5-b.dtb` / `bcm2712d0-rpi-5-b.dtb`）提供的 `dmas` 屬性取得 DMA request line，並依 request line 判斷 SoC stepping（10/17 為 C1，12/13 為 D0）。

### 2.3 硬體與子系統架構圖

```mermaid
flowchart LR
    subgraph CPU["CPU / FreeBSD Core"]
        USERSPACE["Mesa (v3d/vc4) + libdrm"]
        DRM["DRM / KMS ABI"]
        SND["sound(4) / pcm0"]
    end

    subgraph GPU["V3D 7.1 (brcm,2712-v3d)"]
        SMS["SMS (TEE/REE)"]
        HUB["Hub + V3D MMU (4GB flat PT)"]
        CORE["Core0 (CLE / PTB / TFU / CSD)"]
    end

    subgraph DISP["VC6 Display Pipeline (brcm,bcm2712-vc6)"]
        IOMMU["BCM2712 IOMMU (DTS 待補)"]
        HVS["HVS (3 ch EOF)"]
        MOP["MOP / MOPlet"]
        PV0["PixelValve 0"]
        PV1["PixelValve 1"]
        HDMI0["HDMI0 (phy/rm/packet/cec/ddc0)"]
        HDMI1["HDMI1 (phy/rm/packet/cec/ddc1)"]
        HD["HD Shared (0x7c720000)"]
        DVP["DVP (clk/reset)"]
    end

    PM["bcm2835_wdog (PM_GRAFX)"]
    FW["bcm2835_firmware (clocks)"]
    DMA40["bcm2712_dma40"]

    USERSPACE --> DRM
    DRM --> HUB
    DRM --> HVS
    HUB --> CORE
    PM --> SMS
    FW --> HUB
    FW --> HVS
    FW --> HDMI0
    FW --> HDMI1

    IOMMU -.->|"scanout / IOVA"| HVS
    HVS --> MOP --> PV0 --> HDMI0
    HVS --> PV1 --> HDMI1
    DVP --> HDMI0
    DVP --> HDMI1
    SND --> DMA40 --> HD
    HD --> HDMI0
    HD --> HDMI1
```

## 3. ABI 與驅動架構方案比較

### 方案 A：LinuxKPI DRM（`drm-kmod` 風格）

在 FreeBSD 上透過 `drm-kmod` 既有的 LinuxKPI DRM 框架（`drm_device`、`drm_gem`、`dma-buf`、`drm_syncobj`、`drm_atomic_kms`），實作或移植與 Linux 上游 UAPI 相容的 `v3d` 與 `vc4`（VC6）驅動。

- **優點**：
  - 使用者空間 **零修改**：直接相容現有 FreeBSD Ports 內的 `libdrm`、Mesa（`v3d` Gallium/Vulkan `v3dv` 與 `vc4`/`kmsro`）、Wayland compositors（sway/labwc/weston）、Xorg modesetting。
  - `dma-buf`、`PRIME`、`drm_syncobj`、atomic modesetting 語意完全成熟，不需重新發明同步與記憶體共享協定。
  - 可持續追蹤 Linux 上游對 BCM2712 V3D 7.1.10 與 VC6（D0 stepping quirks）的修正。
- **缺點**：
  - 建置與維護門檻較高：核心樹本身（`src/sys/compat/linuxkpi/`）沒有完整 DRM 子系統，需在 `drm-kmod` out-of-tree repo 或額外整合層建置，且 arm64 LinuxKPI 的支援成熟度不如 amd64（特別是 `dma_alloc_coherent` / cache flush / non-coherent ARM64 DMA）。
  - 除錯時需同時跨越 FreeBSD 原生驅動（`bcm2712_hdmi_audio`、`bcm2835_firmware`、`bcm2835_wdog`）與 LinuxKPI 抽象層。

### 方案 B：FreeBSD 原生最小 ioctl / 自訂驅動介面 + 修改版 `libdrm` / Mesa

保留 `v3d.c` 為純 FreeBSD 原生驅動，自行定義 `/dev/v3d` 或原生 DRM-like ioctl，並修改 `libdrm` 與 Mesa 適配。

- **優點**：
  - 不依賴 LinuxKPI 或外部 `drm-kmod` 版本耦合，程式碼簡潔、可直接整合在 `src/sys/arm64/broadcom/bcm2712/`。
  - 對 V3D MMU、cache flush（`VM_MEMATTR_UNCACHEABLE`）與 `pmap` 的控制最直接。
- **缺點**：
  - **使用者空間維護成本極高**：FreeBSD Ports 的 Mesa / `libdrm` / Wayland 生態無法直接使用；每次 Mesa 升級都需 rebase 私有 patch，且失去 `v3dv`（Vulkan）與標準 EGL/GBM 支援。
  - 仍需自行重新實作等同 GEM、PRIME/fd sharing、fence/syncobj、atomic KMS 的語意，長期總工作量反而大於方案 A。

### 方案 C（排除）：擴充 `src/sys/dev/drm2`

`src/sys/dev/drm2` 為十餘年前的舊版 DRM 實作，缺少現代 `drm_atomic`、`drm_syncobj` 與 `dma-buf` 支援，無法驅動現代 Mesa `v3d`。明確不採用。

### 建議與決策

| 評估面向 | 方案 A（LinuxKPI DRM / `drm-kmod`） | 方案 B（原生最小 ioctl + 改 Mesa） |
|---|---|---|
| 使用者空間相容性 | 高（免改 `libdrm`/Mesa/Wayland） | 低（需長期維護 fork） |
| 核心實作難度 | 中高（需補 arm64 LinuxKPI/DRM 缺口） | 中（短期快、長期複雜） |
| 長期維護成本 | 低（對齊上游 UAPI 與 quirks） | 極高 |
| 與 `bcm2712_hdmi_audio` 協作 | 可透過既有核心 bus/event 橋接 | 可直接呼叫原生函式 |

**推薦採用方案 A（LinuxKPI DRM / `drm-kmod` 風格）作為正式 ABI 與對外目標架構。**

實務上可採取「**雙層核心、單一 UAPI**」的務實切法：

1. 底層硬體控制（電源、SMS reset、V3D MMU、BCM2712 IOMMU、VC6 HVS/HDMI 暫存器、DVP 協作）保持明確的 FreeBSD 原生函式／介面邊界，先在 `src/sys/arm64/broadcom/bcm2712/` 驗證硬體行為與除錯（可暫用 `sysctl` 或內部測試程式驗證，不對外承諾私有 ioctl ABI）。
2. 對外呈現給使用者空間的 ioctl / GEM / syncobj / KMS 層一律走 `drm-kmod` LinuxKPI DRM（對齊 Linux `DRM_IOCTL_V3D_*` 與標準 `DRM_IOCTL_MODE_*`），避免維護私有 `libdrm`/Mesa fork。

## 4. 分階段里程碑

### Phase 0：現行 `v3d` 啟動測試基準（已完成）

- **交付內容**：現有 `src/sys/arm64/broadcom/bcm2712/v3d.c`、`v3d_reg.h`。
- **已完成驗證**：在 Pi 5 Rev 1.1 上確認 V3D 7.1.10 供電、時脈設定（最小頻率）、SMS power/reset、4 GB flat MMU page table 配置、hub/core IRQ、以及故意觸發未映射位址 `V3D_TEST_VA` (`0x10000000`) 的 MMU PTI fault + reset 恢復流程，6 次自我測試皆通過。
- **退出條件**：已達成。

### Phase 1：BCM2712 IOMMU 與共享記憶體

- **目標**：確認並建立 BCM2712 IOMMU 驅動（若硬體/DTB 啟用），並建立 CPU ↔ V3D ↔ HVS 之間的零拷貝共享記憶體與快取一致性策略。
- **主要工作**：
  1. 確認 Pi 5 官方 DTB（`bcm2712-rpi-5-b.dtb` / `bcm2712d0-rpi-5-b.dtb`）中的 `brcm,bcm2712-iommu` 節點與暫存器配置，決定同步至 DTS 或以 overlay 方式提供。
  2. 釐清 HVS/VC6 scanout buffer 是否經由 BCM2712 IOMMU 轉換 IOVA（相對於 V3D 內建 MMU）。
  3. 設計記憶體配置器：針對 V3D 不會 snoop CPU cache 的特性，確認 `VM_MEMATTR_UNCACHEABLE`（或明確的 cache clean/invalidate + `bus_dmamap_sync`）與使用者空間 `mmap` 屬性一致性，並支援散列頁面（scatter-gather）映射到 V3D 32-bit flat PT（最多 4 GB VA，支援 36-bit PA）。
  4. 驗證大於 4 GB 物理記憶體環境（如 8 GB / 16 GB Pi 5）下，`V3D_MMU_PTE_PA_BITS` (36-bit) 與 HVS/IOMMU 的定址限制。
- **退出條件**：核心內能配置 1+ MB 共享 buffer，完成 CPU 寫入 → V3D 讀取／寫回（或 TFU 測試）→ CPU 讀回資料一致，且無 MMU/IOMMU fault；16 GB RAM 機種上高於 4 GB 的物理頁可正確映射或被安全限制。

### Phase 2：V3D 7.1 算繪與工作提交

- **目標**：透過 LinuxKPI DRM (`drm-kmod`) 暴露 `renderD*` 節點，完成 V3D 7.1 工作排程與同步。
- **主要工作**：
  1. 在 `v3d_reg.h` 補齊 V3D 7.1 所需暫存器（Binner/Renderer CLE `CT0`/`CT1`、PTB overflow pool、TFU、CSD compute、performance counters 或明確回報不支援）。
  2. 實作 GEM BO 建立／映射／釋放、BO reservation / `dma_resv`、以及 `drm_syncobj`。
  3. 實作 job submit 佇列：
     - Bin/Render job（處理 `V3D_CORE_INT_FLDONE`、`V3D_CORE_INT_FRDONE`、`V3D_CORE_INT_OUTOMEM`）
     - TFU (Texture Formatting Unit) job（`V3D_HUB_INT_TFUC`）
     - CSD (Compute Shader Dispatch) job（`V3D_CORE_INT_CSDDONE`）
  4. 實作 GPU hang 偵測與 reset 恢復（沿用 `v3d_reset()` 的 SMS + `bcm2712_pm_v3d_set` 流程，並補上未完成 fence 的錯誤 signaling 與 context guilt 標記）。
  5. 補齊時脈管理：依負載在 min/max clock 之間切換（避免長期鎖在最低頻率）。
  6. 在 arm64 `drm-kmod` 中補齊 `v3d` DRM UAPI ioctl 層，對齊 Linux `DRM_IOCTL_V3D_*`。
- **退出條件**：FreeBSD 實機可透過標準 `libdrm` + Mesa 執行 headless EGL/GLES 或 `v3dv` Vulkan 測試（例如 `glmark2` / offscreen triangle / compute shader），長時間壓力測試與故意製造 GPU hang 後能自動 reset 恢復而不 panic。

### Phase 3：VC6 / HVS / HDMI KMS 取代 `bcm2835_fbd` 並整合 HDMI 音訊

- **目標**：實作 `brcm,bcm2712-vc6` atomic KMS 驅動，提供雙 HDMI 動態模式設定、EDID/HPD、與 `vt(4)` fbdev 接管，並取代 `bcm2835_fbd` 成為預設顯示路徑。
- **主要工作**：
  1. 實作 `disp_intr` / `aon_intr` / `bsc_irq` 相關中斷與 DDC I2C（`brcm,brcmstb-i2c`）讀取 EDID。
  2. 實作 `brcm,brcm2711-dvp` 正式的 clock/reset provider 驅動，取代目前 `bcm2712_hdmi_audio.c` 僅「唯讀」`dvp` 暫存器的權宜作法。
  3. 實作 `hvs`（display list、3 個 EOF 中斷）、`mop`/`moplet`、`pixelvalve0`/`pixelvalve1` 與 `hdmi0`/`hdmi1`（PHY PLL、`rm`、Audio/AVI InfoFrame、CEC 可先 stub）。
  4. 處理與 `bcm2835_fbd` 的交接：當 KMS 驅動成功 attach 並接管 scanout 時，停用/卸載韌體 `fb_info` 並註冊 `vt` DRM fbdev helper；失敗時保留 `bcm2835_fbd` 作為 fallback（或透過 tunable `hw.vc6.enable` 控制）。
  5. **與 `bcm2712_hdmi_audio` 的協作契約**：
     - 統一由 `hdmi0`/`hdmi1` 擁有 `hdmi`/`phy`/`rm`/`packet`/`hd` 暫存器與 `dvp` reset 控制權；避免 KMS 與 audio 驅動同時競爭寫入 `HDMI_RAM_PACKET_CONFIG` 或 `HD_VID_CTL`。
     - KMS 在 mode set / link enable / disable / HPD 事件時通知 audio 驅動：提供即時且準確的 `tmds_rate`（包含 deep color 比例）、link 狀態與 port reset 狀態，取代 audio 驅動目前的靜態偵測與 `tmds_rate` tunable 依賴。
     - 支援開機後熱插拔（HPD）與解析度切換時安全停止／重新啟動 audio stream（先停 `bcm_dma40` 再動 `HD_MAI_CTL` 與時脈，維持現有防 hang 順序）。
     - 整合雙 HDMI 同時輸出時的 `HD`（`0x7c720000`）共用暫存器鎖定。
  6. 處理 BCM2712 C1 vs D0 stepping 差異（例如 `bcm2712_hdmi_audio.c` 已註記的 D0 front porch 讀回為 0 與 `MAI_THR` 差異）。
- **退出條件**：在 Pi 5 實機雙 HDMI 上支援熱插拔、解析度切換、VT console 正常顯示、Wayland compositor（透過 `kmsro` + `v3d`）流暢輸出，且切換解析度或熱插拔後 HDMI 音訊仍可正常播放無 underrun 或系統當機。

## 5. 硬體與暫存器相依細節

### 5.1 V3D 7.1 已知硬體特性與既有實作限制

- **無 CPU Cache Snooping**：`v3d.c` 已明載 V3D 不會 snoop CPU caches，且 `VM_MEMATTR_WRITE_COMBINING` 不會觸發 cache flush，只有轉成 `VM_MEMATTR_UNCACHEABLE` 才會。Phase 1 若為效能考量改回 cacheable/WC，必須搭配完整的 ARM64 `dcache` clean/invalidate 與明確的 ownership 切換。
- **MMU 限制**：`v3d_reg.h` 定義單層 32-bit PTE flat table，大小 `4 MB`（`V3D_MMU_TABLE_SIZE`），對應 4 GB VA 空間，PTE 支援最多 36-bit PA（`V3D_MMU_PTE_PA_BITS`），實際上限以 `V3D_MMU_DEBUG_INFO` 讀值為準。
- **電源與 SError 風險**：對未供電／無時脈的 V3D 區塊做首次讀取時，`v3d_peek()` 的 `bus_peek_4()` 僅能攔截 synchronous abort，**無法攔截 SError**。因此必須嚴格遵循 `clock on → pm reset release → SMS TEE power up → SMS reset → hub/core init` 順序。
- **Detach / Reset 安全**：停止 GPU 前必須先停 IRQ、clean cache、送出 `V3D_GMP_CFG_STOP_REQ` 並等 `V3D_GMP_STATUS_BUSY` 清零，確認不再存取記憶體後才能釋放 page table；否則會標記記憶體遺失而不敢 `kmem_free`。
- **已知 AXI Client 範圍**：`v3d_axi_client()` 已記錄 L2T (`0x00-0x2f`), CLE (`0x30-0x37`), PTB (`0x38`), PSE (`0x39`), CSD (`0x3a`), TLB (`0x40-0x5f`), MMU (`0x60-0x6f`), TFU (`0x7c-0x7d`), GMP (`0x7f`)，Phase 2 發生 fault 時可直接沿用診斷。

### 5.2 VC6 / HVS / HDMI / DVP 關鍵相依

- **讀取無時脈暫存器會掛死 CPU**：`bcm2712_hdmi_audio.c` 明載在存取 HDMI/HD 暫存器前必須確認：
  1. `BCM2835_FIRMWARE_CLOCK_ID_M2MC` 時脈處於開啟狀態（Pi 5 實測 `GET_CLOCK_RATE` 回報 0，需改用 `GET_CLOCK_MEASURED` 得到 648 MHz）。
  2. `DVP_SW_INIT` 對應 port 的 bit (`1 << (1 + port)`) 為 0（未處於 reset）。
  3. `DVP_MISC_CONFIG` 對應 port 的 bit (`1 << (3 + port)`) 為 0（108 MHz audio clock 開啟）。
- **Packet RAM 共用**：`HDMI_RAM_PACKET_CONFIG` 內其他 slot 目前由韌體管理（`bcm2712_hdmi_audio.c` 僅使用 slot 4）。Phase 3 接管 HDMI 後，KMS 必須接手全部 InfoFrame slot（AVI、SPD、Audio、HDR 等）的排程與同步鎖。
- **Stepping 差異**：`bcm2712_hdmi_audio.c` 已發現 D0 stepping 的 `HDMI_VERTA0` front porch 讀回為 0，以及 `dma_spec` 編號不同（C1: 10/17, D0: 12/13）。KMS 驅動開發時需同時涵蓋 C1 與 D0（`bcm2712d0-rpi-5-b.dtb`）實機行為。

### 5.3 裝置樹與 `config.txt` 相依

- 現行 `bcm2712.dtsi` 缺乏 `brcm,bcm2712-iommu`、`dmas`（hdmi0/1）等屬性。
- 開發與測試期間必須決定：是否引入 RPi 官方 `vc4-kms-v3d-pi5` overlay 的對應節點，並確保在 KMS 尚未就緒前不會破壞 `bcm2835_fbd` 的開機主控台。

## 6. 開放問題與待決策事項

1. **ABI 與 tree 歸屬**：`drm-kmod` 的 `v3d` / `vc4`（VC6）是否確定放在外部 `drm-kmod` repository 維護，並在 `freebsd-rpi5` 提供最小底層支援介面？arm64 LinuxKPI 目前仍缺哪些 DMA/cache/sync primitive？
2. **BCM2712 IOMMU 的實際必要性與 DTS 來源**：Phase 1 是否同步更新 `src/sys/contrib/device-tree/` 補入 `brcm,bcm2712-iommu` 節點，或是直接依賴 RPi firmware/DTB 傳入？若 V3D 自帶 MMU 且 4 GB 以上 RAM 經由 36-bit PTE 存取，Phase 1 是否可以先針對 V3D 獨立運作，將 IOMMU 聚焦於 VC6 HVS scanout？
3. **`v3d` 與 `bcm2712_hdmi_audio` 的重構邊界**：Phase 3 中 `hdmi0`/`hdmi1` 裝置只能有一個 driver attach。應將 `bcm2712_hdmi_audio.c` 重構為 KMS HDMI 驅動的子裝置（或 `pcm` child，類似現行架構）？還是維持獨立驅動並透過 `kobj`/callback 介面協調？
4. **C1 vs D0 stepping 涵蓋範圍**：目前實測機型為 Pi 5 Rev 1.1（D0/C1 需確認實機 stepping 輸出）；D0 專屬 quirks（`bcm2712d0.dtbo`）應在 Phase 3 一開始就納入測試矩陣。
5. **開機交接與 fallback 策略**：Phase 3 完成前如何預設維持 `bcm2835_fbd` 可用，且在 KMS 失敗或未接螢幕時仍可透過 UART/SSH 復原？
6. **Cache 屬性效能與正確性權衡**：使用者空間渲染大量貼圖／頂點時，`VM_MEMATTR_UNCACHEABLE` 可能導致嚴重效能瓶頸；Phase 1/2 是否支援 `WRITE_COMBINING` / cacheable BO 搭配明確 `cache_clean`/`invalidate`？

## 7. 測試計畫（QEMU / 模型 vs Pi 5 實機）

| 階段 | QEMU / 暫存器模型可測項目 | Pi 5 實機必測項目 |
|---|---|---|
| Phase 0 | `v3d` 模組載入、DTB 解析、暫存器狀態機與 timeout/錯誤路徑 | 供電、SMS reset、V3D 7.1.10 識別、MMU fault 中斷與 recovery（已完成 6 次通過） |
| Phase 1 | PTE 編碼／解碼單元測試、VA/PA 邊界檢查（>4 GB 頁）、錯誤注入 | 真實 cache coherency（CPU ↔ V3D 資料一致性）、16 GB 機種高記憶體位址映射、IOMMU fault 診斷 |
| Phase 2 | Job queue 狀態機、fence/syncobj timeout、reset 恢復邏輯 | 實機 CLE Bin/Render、TFU、CSD 執行；`libdrm` + Mesa 離屏算繪；故意觸發 GPU hang 後自動恢復與長時間穩定性 |
| Phase 3 | DVP clock/reset 狀態機、EDID 解析、HDMI audio 與 KMS 事件交接狀態機 | 雙 HDMI 輸出、熱插拔（HPD）、解析度切換、VT console 交接、Wayland compositor、`bcm2712_hdmi_audio` 在切換模式與熱插拔後無當機且無 underrun |

> **安全測試原則**：涉及首次存取新硬體區塊（IOMMU、HVS、PixelValve、HDMI PLL）時，應沿用 `v3d.c` 與 `bcm2712_hdmi_audio.c` 的做法：預設 `enable=0` tunable、透過 `nextboot` 單次啟用、接好 UART 序列埠並在關鍵暫存器存取前印出 step 訊息。

## 8. 明確的非目標

- **不支援 Legacy `drm2`**：不對 `src/sys/dev/drm2/` 做任何 BCM2712 擴充。
- **不包含私有長期使用者空間 fork**：不長期維護客製化的 `libdrm` 或 Mesa ABI（方案 B 不作為正式對外路線）。
- **不涵蓋視訊編解碼硬體（HEVC）**：`rpi-hevc-dec` 屬 V4L2 stateless codec 缺口，由 `specs/secondary-gaps-triage.md` 另行評估。
- **不涵蓋 DSI 面板與相機 ISP**：`rp1-dsi`、`brcm,bcm2712-pispbe` 不在本規格範圍內。
- **不強制啟用 HDMI CEC 或 HDR**：Phase 3 以穩定 SDR 輸出、雙 HDMI、熱插拔、解析度切換與音訊協作為先；CEC / HDR / VRR 列為後續獨立項目。
- **不支援 ACPI 開機路徑**：比照 `RPI5.md`，目前僅支援 FDT（Device Tree）開機。
