# FreeBSD on Raspberry Pi 5 開發規格索引

本目錄存放 FreeBSD-CURRENT（基準 `477d75565ce`、`rpi5-support` 分支）移植至 Raspberry Pi 5（BCM2712 + RP1）的後續工程規格與缺口分流文件。

## 規格一覽與狀態

| 文件 | 涵蓋範圍 | 狀態 | 備註 |
|---|---|---|---|
| [graphics-vc6-v3d-iommu.md](graphics-vc6-v3d-iommu.md) | BCM2712 IOMMU、V3D 7.1 3D 加速、VC6 / HVS / HDMI KMS 顯示管線與 `bcm2712_hdmi_audio` 協作 | Draft（待審閱與拍板 ABI） | 工程量最大，前置基線 `v3d` 自我測試已於實機通過 |
| [v3dv-vulkan.md](v3dv-vulkan.md) | 在 `v3d(4)` 上 bring up Mesa `v3dv`（Vulkan）：`SUBMIT_TFU` / `SUBMIT_CSD` / `SUBMIT_CPU`、`multi_sync`、cache flush 與 syncobj 缺口及 Phase 1–4 計畫 | `desktop-12` 通過 60 分鐘壓力測試；`desktop-13`（`29cbd512552`）四項設定開機為 `1`、目視確認 `vkwsi` 顏色正常 | CSD、multisync、TFU、mipmap、CPU timestamp query、indirect CSD、清除、WSI 與三角形繪圖於 2026-12-30 在 `desktop-12` 通過（60 分鐘約 82 萬個工作無錯誤）；2026-12-31 於 `desktop-13` 目視確認 `vkwsi` 視窗顏色正常；`board-files.sh` 可選納入 `v3dv` 與 ICD；perf query 仍回傳 `EOPNOTSUPP`（見 [v3d-perfmon.md](v3d-perfmon.md)）；大型 3D 遊戲待驗證 |
| [v3d-perfmon.md](v3d-perfmon.md) | `v3d(4)` DRM 效能計數器（`PERFMON_CREATE`/`DESTROY`/`GET_VALUES`）、job `perfmon_id` 綁定與 CPU queue 效能查詢介面 | 安全 ioctl 骨架已入樹（預設關閉） | `v3d.c` 已接線 `v3d_perfmon_ioctl()`（`hw.v3d.perfmon=0` / `V3D_PERFMON_HW_VERIFIED=0`）；三個 ioctl 與 CPU perf query 仍回傳 `EOPNOTSUPP`，`V3D_DRM_PARAM_PERFMON` / `MAX_PERF_COUNTERS` 維持 `0`；UAPI 結構已對齊 Mesa 26.3.3 |
| [rpi-kms-next.md](rpi-kms-next.md) | `rpi_kms` 後續演進：硬體游標（cursor plane）、modeset／hotplug 與 atomic 路線圖 | Draft（工程規劃；已記錄 Rev 1.1 顯示節點） | 盤點目前最小化 DRM KMS（固定開機模式、60 Hz 軟體 timer、無 cursor plane／hotplug）之能力與限制；後端設計見 [bcm2712-hdmi-kms.md](bcm2712-hdmi-kms.md) |
| [bcm2712-hdmi-kms.md](bcm2712-hdmi-kms.md) | Pi 5 Rev 1.1 HDMI KMS 設計規格：`kms_backend_ops` 抽象、DDC EDID／HPD、modeset 與真實 vblank 分階段計畫 | Phase 0 抽象骨架已入樹（保留 framebuffer 複製 fallback） | 依據 `rpi_kms.c`、`bcm2712_hdmi_audio.c` 與實機 `ofwdump -a` 節點整理；待核對上游 Linux `vc4` 暫存器 |
| [rp1-i2s.md](rp1-i2s.md) | RP1 `snps,designware-i2s` 與 FreeBSD `sound(4)` 整合、時脈樹、DMA/polling 路徑、pinmux 與 DT overlay | 播放已實作，QEMU 驗證，待實機 | 風險低、獨立性高，可與主線驗證並行推進 |
| [rp1-pio.md](rp1-pio.md) | RP1 `raspberrypi,rp1-pio` 韌體 mailbox IPC、`/dev/pio*` ioctl 介面與核心消費者 | Phase 1 安全骨架已入樹（預設關閉） | `rp1_pio.c`、`rp1_mbox.c` 與 `rp1_firmware.c` Phase 1 安全骨架已入樹（預設關閉）；待官方 DT／暫存器與實機驗證 |
| [rp1-mbox.md](rp1-mbox.md) | RP1 Mailbox / Firmware 傳輸層設計規格（`rp1_mbox` / `rp1_firmware`）：Cortex-M3 通訊通道、MSI-X 中斷與 `rp1_fw_call()` RPC | Phase 1 安全骨架已入樹（預設關閉） | 與 `bcm2835_firmware` 匯流排域獨立；`rp1_mbox.c` / `rp1_firmware.c` 安全骨架已入樹，`rp1.c` BAR 2（64 KB）與 `shmem@ff00` 已於 Pi 5 Rev 1.1 實機列舉驗證（尚無驅動使用），暫存器配置與 RPC 格式待核對 |
| [bhyve-vgicv2.md](bhyve-vgicv2.md) | FreeBSD arm64 `vmm` / `bhyve` 新增 `vgic_v2.c` 後端以支援 Pi 5（GIC-400） | 已實作，60 分鐘完整 VM 實機通過 | 2026-12-30 於 `desktop-12`（4 vCPU、1 GB RAM）執行 60 分鐘、89 輪磁碟／CPU／網路雙向 64 MB 傳輸通過 |
| [ab-update.md](ab-update.md) | 整套系統的 A/B 線上更新:分割區、`tryboot`、試用與退回,參考 Nerves | `tryboot` 已在實機證實，更新、試用、退回在虛擬機與實機成功 | 板子上測 `config.user.txt` 的 `include` 與關機途中當住 |
| [rpi-hevc-dec.md](rpi-hevc-dec.md) | BCM2712 4K60 HEVC 硬體解碼器（`brcm,bcm2712-hevc-dec`）：原生 `/dev/hevc0` ioctl、獨立 `bcm2712_iommu.ko` 與 `hevctest` smoke test | 基礎已實作，編譯驗證通過，待實機 | `RPI5`/`RPI5-NODEBUG` `rc=0`（`bcm2712_iommu.ko` + `rpi_hevc.ko`），`hevctest` 交叉編譯零警告；預設 `enable=0`，待實機驗證 |
| [pisp-be.md](pisp-be.md) | BCM2712 PiSP BE ISP（`raspberrypi,pispbe`）：共用 `iommu2`、原生 `/dev/pisp0` ioctl、`bcm2835_firmware` clock ID `7`、`rp1_csi` 與 `v3d_dmabuf` 零複製整合及 Phase 0–3 計畫 | Phase 1 `rpi_pisp.ko` 骨架完成（預設關閉） | 預設 `hw.rpi_pisp.enable=0`；`pisptest` 已於軟體模型通過，實機驗證待補 |
| [iommu-hevc-pisp-bringup.md](iommu-hevc-pisp-bringup.md) | BCM2712 `bcm2712_iommu`、`rpi_hevc` 與 `rpi_pisp` 實機 bring-up 檢查清單：啟動順序、共用 4 GiB `iommu2` aperture、編譯期防護解除條件與回退原則 | 唯讀掛載已於 Pi 5 Rev 1.1 驗證 | `iommu0..3`、`rpi_hevc0`（`irq 67`、910 MHz）與 `rpi_pisp0`（`irq 68`、910 MHz）已實機確認；三者仍預設 `enable=0` 且寫入／送出以編譯期巨集封鎖 |
| [bcm2712-iommu-regs.md](bcm2712-iommu-regs.md) | BCM2712 IOMMU 與 HEVC 解鎖前暫存器核對規格（含 16 GB 機器 `pt_pa > 4 GiB` 風險與分階段驗證計畫） | Draft（待核對上游 Linux） | `bcm2712_iommu.c` 已將 L1 頁表 `contigmalloc()` 限制於 4 GiB 以下；待核對 `bcm2712-iommu.c` / `hevc_d_hw.h` |
| [rp1-dsi.md](rp1-dsi.md) | RP1 MIPI DSI 顯示面板（`raspberrypi,rp1dsi`）：`MIPICFG` 互斥契約、`rp1_clk` MIPI 時脈缺口、面板／背光／觸控 I2C 與 `rpi_kms` 整合及 Phase 0–3 計畫 | Draft（待審閱與實體 DSI 面板） | CAM/DISP 0/1 與 `rp1_csi` 互斥；`RP1_PLL_VIDEO*` / `DSI_BYTECLOCK` 尚未實作 |
| [reterminal-dsi.md](reterminal-dsi.md) | Seeed reTerminal（CM4 / BCM2711）內建 5" 720×1280 MIPI-DSI（`ILI9881C/D`）、`STM32G030F6`（`0x45`/`0x56`）背光橋接與 `Goodix GT911` 觸控之 Phase 0–3 bring-up 規格 | Draft（Phase 0 overlay、`mcp23008`、`retermsens` 已完成） | 待實機掃描 `i2c1`/`i2c3` 並確認 STM32 韌體暫存器表 |
| [bcm2711-dsi.md](bcm2711-dsi.md) | BCM2711 MIPI DSI 顯示控制器（`brcm,bcm2711-dsi1`）與 `ILI9881C/D` 面板 bring-up 規格 | Draft（設計與前置盤點完成；尚未實作驅動） | 尚無 reTerminal 實機驗證；`phy`/`escape`/`pixel` 時脈與 DCS init sequence 待核對 |
| [reterminal-stm32.md](reterminal-stm32.md) | Seeed reTerminal `STM32G030F6` I2C 橋接／背光協處理器規格（`reterm_stm32.c`） | Phase 1 安全骨架已入樹（預設關閉） | 預設 `hw.reterm_stm32.enable=0` 且暫存器寫入受 `RETERM_STM32_HW_VERIFIED=0` 鎖定；待核對上游驅動與實機暫存器表 |
| [hailo-enhancements.md](hailo-enhancements.md) | Hailo-8（`hailo`）後續強化規格：錯誤計數 sysctl、DMA 時間戳記、連續記憶體池、`v3d_dmabuf` 零複製與實機驗證計畫 | Draft（`fw_timeouts`/`fw_errors`/`reset_count` 已實作） | 維持 root-only 與單一 DMA 擁有者安全模型 |
| [wifi-cywfm-improvements.md](wifi-cywfm-improvements.md) | `cywfm` Wi-Fi 驅動唯讀盤點與改善建議：WPA3-SAE 就緒狀態、5 GHz TX 波動瓶頸、Join 認證逾時 knobs、IPv6 `radix6` 與 `MMCCAM` 狀態 | Audit Complete（待實機實驗與後續改進） | 唯讀盤點原始碼與既有問題；含下一步 sysctl 實機診斷建議 |
| [secondary-gaps-triage.md](secondary-gaps-triage.md) | 次要缺口分流（額外相機、USB-C `dwc3` gadget、CM5 eMMC HS200、藍牙音訊）與未驗證驅動清單 | Triage Complete | `pispbe` 與 `rp1-dsi` 已獨立開立規格；其餘建議先完成既有驅動實機驗證 |

## 依賴關係與建議路線圖

```mermaid
flowchart TD
    V0["既有驅動實機驗證\n(RPI5.md 清單)"]
    G0["V3D 啟動基線\n(已完成)"]
    G1["graphics-vc6-v3d-iommu.md\n(IOMMU -> V3D -> VC6/HDMI KMS)"]
    I2S["rp1-i2s.md\n(RP1 I2S / sound(4))"]
    PIO["rp1-pio.md\n(RP1 PIO mailbox)"]
    VGIC["bhyve-vgicv2.md\n(arm64 vGICv2)"]
    DSI["rp1-dsi.md\n(RP1 MIPI DSI)"]
    PISP["pisp-be.md\n(PiSP BE ISP)"]
    WIFI["wifi-cywfm-improvements.md\n(cywfm Wi-Fi 盤點)"]
    HEVC["rpi-hevc-dec.md\n(HEVC 解碼 Phase 1/2 骨架)"]
    CAM["額外相機 IMX708 / IMX477\n(暫緩)"]
    HS200["CM5 eMMC HS200\n(暫緩)"]
    OTHER["USB-C gadget / BT 音訊\n(暫緩或非板級)"]

    G0 --> G1
    G1 -. "顯示 ABI 拍板後" .-> DSI
    V0 -. "imx219 驗證後" .-> PISP
    V0 -. "imx219 驗證後" .-> CAM
    V0 -. "SD UHS-I 驗證後" .-> HS200
    V0 --> I2S
    V0 --> PIO
    V0 --> WIFI
```

## 建議執行順序

1. **先補齊實機驗證基線（立即執行）**：依 [secondary-gaps-triage.md](secondary-gaps-triage.md) 第 3 節驗證 `cgem0`、`cywfm`（接收速度／5 GHz）、`rpibt`（連線配對）、`rp1_csi` + `imx219`、`rpi5-nvme-root.sh` 與 GPIO/PWM/ADC/RTC/SD UHS-I。
2. **短週期獨立周邊（可並行）**：推進 [rp1-i2s.md](rp1-i2s.md)，再視實機需求推進 [rp1-pio.md](rp1-pio.md)。
3. **高價值核心架構（獨立排期）**：
   - [graphics-vc6-v3d-iommu.md](graphics-vc6-v3d-iommu.md)：先拍板 LinuxKPI DRM vs 原生最小介面，再依 Phase 1（IOMMU）→ Phase 2（V3D 7.1）→ Phase 3（VC6/HVS/HDMI KMS）推進。
   - [bhyve-vgicv2.md](bhyve-vgicv2.md)：可與顯示線並行，先在 QEMU 驗證 `vgic_v2.c` 後端再上 Pi 5 實機。
4. **暫緩項目重啟條件**：只有在滿足 [secondary-gaps-triage.md](secondary-gaps-triage.md) 列出的前置條件後，才為次要缺口開立獨立規格。
