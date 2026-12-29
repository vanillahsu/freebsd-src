# FreeBSD on Raspberry Pi 5 開發規格索引

本目錄存放 FreeBSD-CURRENT（基準 `477d75565ce`、`rpi5-support` 分支）移植至 Raspberry Pi 5（BCM2712 + RP1）的後續工程規格與缺口分流文件。

## 規格一覽與狀態

| 文件 | 涵蓋範圍 | 狀態 | 備註 |
|---|---|---|---|
| [graphics-vc6-v3d-iommu.md](graphics-vc6-v3d-iommu.md) | BCM2712 IOMMU、V3D 7.1 3D 加速、VC6 / HVS / HDMI KMS 顯示管線與 `bcm2712_hdmi_audio` 協作 | Draft（待審閱與拍板 ABI） | 工程量最大，前置基線 `v3d` 自我測試已於實機通過 |
| [rp1-i2s.md](rp1-i2s.md) | RP1 `snps,designware-i2s` 與 FreeBSD `sound(4)` 整合、時脈樹、DMA/polling 路徑、pinmux 與 DT overlay | 播放已實作，QEMU 驗證，待實機 | 風險低、獨立性高，可與主線驗證並行推進 |
| [rp1-pio.md](rp1-pio.md) | RP1 `raspberrypi,rp1-pio` 韌體 mailbox IPC、`/dev/pio*` ioctl 介面與核心消費者 | Draft（待審閱） | 依賴官方 DT/overlay 與實機驗證 |
| [bhyve-vgicv2.md](bhyve-vgicv2.md) | FreeBSD arm64 `vmm` / `bhyve` 新增 `vgic_v2.c` 後端以支援 Pi 5（GIC-400） | 已實作，實機測試通過 | 可先於 QEMU 開發驗證，須評估 upstream vs out-of-tree 策略 |
| [ab-update.md](ab-update.md) | 整套系統的 A/B 線上更新:分割區、`tryboot`、試用與退回,參考 Nerves | `tryboot` 已在實機證實，更新、試用、退回在虛擬機與實機成功 | 板子上測 `config.user.txt` 的 `include` 與關機途中當住 |
| [rpi-hevc-dec.md](rpi-hevc-dec.md) | BCM2712 4K60 HEVC 硬體解碼器（`brcm,bcm2712-hevc-dec`）：原生 `/dev/hevc0` ioctl、獨立 `bcm2712_iommu.ko` 與 `hevctest` smoke test | 基礎已實作，編譯驗證通過，待實機 | `RPI5`/`RPI5-NODEBUG` `rc=0`（`bcm2712_iommu.ko` + `rpi_hevc.ko`），`hevctest` 交叉編譯零警告；預設 `enable=0`，待實機驗證 |
| [secondary-gaps-triage.md](secondary-gaps-triage.md) | 次要缺口分流（`pispbe`/額外相機、`rp1-dsi`、USB-C `dwc3` gadget、CM5 eMMC HS200、藍牙音訊）與未驗證驅動清單 | Triage Complete | 建議先完成既有驅動實機驗證，暫不開新 spec |

## 依賴關係與建議路線圖

```mermaid
flowchart TD
    V0["既有驅動實機驗證\n(RPI5.md 清單)"]
    G0["V3D 啟動基線\n(已完成)"]
    G1["graphics-vc6-v3d-iommu.md\n(IOMMU -> V3D -> VC6/HDMI KMS)"]
    I2S["rp1-i2s.md\n(RP1 I2S / sound(4))"]
    PIO["rp1-pio.md\n(RP1 PIO mailbox)"]
    VGIC["bhyve-vgicv2.md\n(arm64 vGICv2)"]
    DSI["rp1-dsi 面板\n(暫緩)"]
    CAM["pispbe / IMX708 / IMX477\n(暫緩)"]
    HS200["CM5 eMMC HS200\n(暫緩)"]
    OTHER["rpi-hevc-dec / USB-C gadget / BT 音訊\n(暫緩或非板級)"]

    G0 --> G1
    G1 -. "顯示 ABI 拍板後" .-> DSI
    V0 -. "imx219 驗證後" .-> CAM
    V0 -. "SD UHS-I 驗證後" .-> HS200
    V0 --> I2S
    V0 --> PIO
```

## 建議執行順序

1. **先補齊實機驗證基線（立即執行）**：依 [secondary-gaps-triage.md](secondary-gaps-triage.md) 第 3 節驗證 `cgem0`、`cywfm`（接收速度／5 GHz）、`rpibt`（連線配對）、`rp1_csi` + `imx219`、`rpi5-nvme-root.sh` 與 GPIO/PWM/ADC/RTC/SD UHS-I。
2. **短週期獨立周邊（可並行）**：推進 [rp1-i2s.md](rp1-i2s.md)，再視實機需求推進 [rp1-pio.md](rp1-pio.md)。
3. **高價值核心架構（獨立排期）**：
   - [graphics-vc6-v3d-iommu.md](graphics-vc6-v3d-iommu.md)：先拍板 LinuxKPI DRM vs 原生最小介面，再依 Phase 1（IOMMU）→ Phase 2（V3D 7.1）→ Phase 3（VC6/HVS/HDMI KMS）推進。
   - [bhyve-vgicv2.md](bhyve-vgicv2.md)：可與顯示線並行，先在 QEMU 驗證 `vgic_v2.c` 後端再上 Pi 5 實機。
4. **暫緩項目重啟條件**：只有在滿足 [secondary-gaps-triage.md](secondary-gaps-triage.md) 列出的前置條件後，才為次要缺口開立獨立規格。
