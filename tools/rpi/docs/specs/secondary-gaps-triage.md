# RPi5 次要缺口分流與前置條件報告

本文件盤點 FreeBSD-CURRENT on Raspberry Pi 5（基準 `477d75565ce`、`rpi5-support` 分支）尚未開立獨立設計規格的剩餘缺口，依據 [RPI5.md](../RPI5.md)、[bcm2712.dtsi](../../../../sys/contrib/device-tree/src/arm64/broadcom/bcm2712.dtsi)、[rp1-common.dtsi](../../../../sys/contrib/device-tree/src/arm64/broadcom/rp1-common.dtsi) 與 [rp1_csi.c](../../../../sys/arm64/broadcom/bcm2712/rp1_csi.c) 整理「暫不開 spec 的理由」與「啟動前必須滿足的前置條件」。

## 1. 總覽與分流判定

| 項目 | 判定 | 主要阻塞點 | 觸發開 spec 的條件 |
|---|---|---|---|
| `rpi-hevc-dec` 硬體解碼 | 暫緩（高成本／低效益） | FreeBSD 缺少 V4L2 stateless codec 架構；DTS 無此節點 | 出現上游或社群 FreeBSD stateless video decode ABI，或確定採自訂 userland ioctl + FFmpeg patch |
| `brcm,bcm2712-pispbe` 與額外感光元件（IMX708 / IMX477） | 暫緩（先驗證現有 IMX219） | `rp1_csi` + `imx219` 尚未實機驗證；`PiSP` 無公開文件且缺使用者空間 3A/ISP pipeline | `imx219` 實機出圖穩定，且取得目標相機模組（CM3 / HQ）實機 |
| `rp1-dsi` 顯示面板 | 暫緩（依賴 KMS 架構） | 與 `rp1_csi` 共用 `MIPICFG` 與中斷；FreeBSD 內附 `rp1-common.dtsi` 無 `raspberrypi,rp1dsi` 節點；缺 DRM/KMS 顯示框架 | [graphics-vc6-v3d-iommu.md](graphics-vc6-v3d-iommu.md) 敲定 DRM/KMS 或原生顯示架構，且取得 DSI 面板實機 |
| USB-C `dwc3` device / gadget 模式 | 暫緩（硬體路徑待確認） | `RPI5.md` 註明尚未確認硬體路徑可行；`dwc3.c` 僅支援 `host`；`bcm2712.dtsi` 無 USB-C gadget 節點 | 完成硬體路由與 DTB 查證（見下方檢查清單），並確認 FreeBSD USB gadget (`usb_template`) 需求 |
| CM5 eMMC HS200 | 暫緩（缺實機） | `bcm2712_sdhci.c` 明列 `SDHCI_QUIRK_BROKEN_MMC_HS200`；無 CM5 硬體 | 取得 CM5 實機，且先行完成 Pi 5 SD 卡 UHS-I (`hw.sdhci_bcm2712.uhs=1/2`) 穩定性驗證 |
| 藍牙音訊（A2DP / SCO） | 不建議開板級 spec | 屬於 FreeBSD 通用藍牙協定棧缺口，非 Pi 5 驅動問題 | FreeBSD 上游補齊 A2DP/SCO 與 `sound(4)` 整合，或改採 userland Bluetooth stack（如 BlueZ-style 替代方案） |

---

## 2. 各項目細節與前置條件

### 2.1 `rpi-hevc-dec`（V4L2 stateless codec 缺口）

- **現況**：FreeBSD 內附的 `bcm2712.dtsi` 未包含 HEVC decoder 節點；`RPI5.md` 也未列入硬體視訊解碼。
- **核心阻塞**：Linux 上的 `rpi-hevc-dec` 依賴 V4L2 stateless decoder API（Media Request API + `vb2` + HEVC slice/SPS/PPS controls），FreeBSD 目前僅有精簡的 `video(4)` / `camsensor_if.m` 供擷取影像，沒有通用的 stateless codec 核心介面。
- **前置條件**：
  1. 先決定要實作 LinuxKPI V4L2 子集，還是自訂 ioctl 並長期維護 FFmpeg/libva 補丁。
  2. 確認實機需求是否優先於 VC6/V3D 顯示與 3D 加速。

### 2.2 `brcm,bcm2712-pispbe` 與額外感光元件（IMX708 / IMX477）

- **現況**：
  - `bcm2712.dtsi` 已宣告 `isp: isp@1000880000`（`compatible = "brcm,bcm2712-pispbe", "raspberrypi,pispbe"`、`interrupts = <GIC_SPI 72 IRQ_TYPE_LEVEL_HIGH>`、`clocks = <&firmware_clocks 7>`），但沒有任何 FreeBSD 驅動掛載。
  - `rp1_csi.c` 只映射 `CSI2`、`DPHY`、`MIPICFG` 三段暫存器（`RP1_CSI_NRES`），刻意不映射 `PiSP FE`（`rp1-common.dtsi` 中第 4 段 `0x40124000` / `0x4013c000`），因此僅輸出 raw Bayer，且註明無公開文件、資訊源自 Linux 驅動。
  - [camsensor.h](../../../../sys/dev/iicbus/sensor/camsensor.h) 目前只定義 `CSI2_DT_RAW8`、`CSI2_DT_RAW10`，`rp1_csi_lanes_ok()` 僅支援 **2 lanes** 且不支援 lane reordering；目前僅有 `imx219.c`。
- **前置條件**：
  1. 先完成現有 `rp1_csi` + `imx219` + `rp1cam` 的實機測試（`bars.ppm`、`picture.ppm`）。
  2. **額外感光元件（IMX708 / IMX477）**：在不動 `pispbe` 的前提下，可先擴充 `camsensor_if.m` 支援 4 lanes / `RAW12`（如有需要）並新增單一 sensor 驅動；需先備妥對應相機模組實機與 dtbo。
  3. **`brcm,bcm2712-pispbe`**：需要明確的使用者空間消費者（類似 libcamera IPA / 3A pipeline）與 `PiSP FE` 配套設計；否則單做 backend 驅動沒有實際應用入口。

### 2.3 `rp1-dsi` 顯示面板

- **現況**：
  - FreeBSD 內附 `rp1-common.dtsi` 不含 `raspberrypi,rp1dsi` 節點，僅有 `rp1_csi0` / `rp1_csi1`。
  - `rp1_csi.c` 的 `rp1_csi_dsi_enabled()` 會掃描同層是否有 `status = "okay"` 且共用同一組 `MIPICFG` 位址的 `raspberrypi,rp1dsi` 節點，若有則放棄 attach（`the connector is used by a display`），顯示兩者在硬體上互斥（`MIPICFG_CFG_SEL_CSI`）。
- **前置條件**：
  1. 依賴 [graphics-vc6-v3d-iommu.md](graphics-vc6-v3d-iommu.md) 確定的顯示子系統 ABI（KMS/DRM 或原生 framebuffer/modeset）。
  2. 匯入或撰寫含 `raspberrypi,rp1dsi` 的官方 DT/overlay。
  3. 取得至少一塊官方或相容 DSI 面板與背光/觸控接線供實機除錯。

### 2.4 USB-C `dwc3` device / gadget 模式

- **現況**：
  - `rp1-common.dtsi` 的 `rp1_usb0` / `rp1_usb1` 皆設為 `dr_mode = "host"`，且掛在 PCIe 另一端的 RP1 上。
  - `bcm2712.dtsi` **沒有**任何 USB 控制器節點（USB-C 供電口在 Pi 5 上的實際控制器路徑未出現在 FreeBSD 內附 DT 中）。
  - [dwc3.c](../../../../sys/dev/usb/controller/dwc3/dwc3.c) 目前僅支援 `dr_mode = "host"`（第 464 行起拒絕非 `host` 模式，除非滿足既有 `otg` 條件），且第 307 行明確註記尚未支援非 host 模式。
- **硬體路徑驗證清單**（開 spec 前必須完成）：
  - [ ] 對照 Raspberry Pi 官方 Linux kernel DT（`bcm2712-rpi-5-b.dts`）與韌體 DTB，確認 Pi 5 USB-C 埠實際連線到 BCM2712 內建控制器（非 RP1 的 `rp1_usb0/1`），以及是否需要額外 overlay（如 `dtoverlay=dwc2,dr_mode=peripheral` 或實際 `dwc3` 控制器節點）。
  - [ ] 確認在 U-Boot + FreeBSD FDT 開機下，USB-C PD / VBUS 偵測與角色切換（role switch）是否會被 VPU 韌體攔截或干擾。
  - [ ] 確認 FreeBSD 核心的 USB device 端框架（`usb_template` / `usfs` / `cdce` device mode 等）與目標控制器驅動是否相容。
  - [ ] 在不影響供電穩定性的前提下，驗證獨立供電（如 HAT/GPIO 5V 或 PD splitter）接線方式，避免除錯時斷電。

### 2.5 CM5 eMMC HS200

- **現況**：
  - `bcm2712.dtsi` 的 `sdio1`（`brcm,bcm2712-sdhci`）僅宣告 `mmc-ddr-3_3v`；`sdio2`（Wi-Fi SDIO）在基礎 dtsi 中預設 `status = "disabled"`。
  - [bcm2712_sdhci.c](../../../../sys/arm64/broadcom/bcm2712/bcm2712_sdhci.c) 第 388 行明確設定 `SDHCI_QUIRK_BROKEN_MMC_HS200`，且 `hw.sdhci_bcm2712.uhs` 預設為 `0`（需搭配 `hw.bcm2712_gpio.aon=1`）。
- **前置條件**：
  1. 取得 Compute Module 5（含板載 eMMC）實機與官方 DTB。
  2. 先在 Pi 5B 上完成 `hw.bcm2712_gpio.aon=1` 與 `hw.sdhci_bcm2712.uhs=1/2`（SDR50/SDR104）實機驗證，排除電壓切換與 reboot 卡死風險。
  3. 實測 tuning sequence（CMD21）後，才評估移除 `SDHCI_QUIRK_BROKEN_MMC_HS200`。

### 2.6 藍牙音訊（A2DP / SCO）

- **現況**：`rpibt` 與 `brcm,bcm7271-uart`（`uarta`）已可載入韌體並完成 BLE/Inquiry 掃描；`RPI5.md` 已明言 FreeBSD 原有藍牙協定棧僅支援 `bthidd`、RFCOMM 序列埠與 PPP，沒有藍牙音訊。
- **判定**：這是 **FreeBSD 作業系統層級**的協定棧缺口（缺乏 A2DP profile/AVDTP/SBC/AAC 與 SCO/eSCO 語音通道對接 `sound(4)`），不屬於 Pi 5 SoC/RP1 移植範圍。
- **前置條件**：
  - 先完成 `rpibt` 既有的連線、配對與穩定性驗證（見第 3 節）。
  - 若未來有強烈需求，應另開跨平台的 FreeBSD 藍牙音訊專案，而非放在 `freebsd-rpi5` 硬體規格內。

---

## 3. 現有驅動「已存在但未實機驗證」檢查清單

依據 [RPI5.md](../RPI5.md)，以下項目程式碼或腳本已在倉庫內，**建議優先在實機完成驗證**，再決定是否開立更多新規格：

### 3.1 高優先（直接影響日常可用性與後續 spec 決策）
- [ ] **有線網路（`cgem0` / `rp1_eth`）**：接線測試 DHCP、吞吐量、`rxcsum` 與 `dev.cgem.0.recover` / `rx_moderation_us`。
- [ ] **Wi-Fi（`cywfm`）接收偏慢與 5 GHz 連線問題**：依序單獨測試 `rpi5-wifi-bssid.sh`（5 GHz + `nc` 測速）、`hw.cywfm.f2_block=1`、`hw.cywfm.glom_rx=1`、`hw.cywfm.bus_hs=1`，確認 TCP 重傳與 auth/assoc timeout 原因。
- [ ] **藍牙（`rpibt`）連線與配對**：目前僅測到 BLE 掃描與 13 秒 inquiry；需測配對、`bthidd` 或 RFCOMM，並留意 `net.graph.maxdata` / `maxalloc` 設定。
- [ ] **相機（`rp1_csi` + `imx219` + `rp1cam`）**：啟用 `dtoverlay=imx219`（與 `cam0`），實測 `rp1cam -l`、`rp1cam -t 2 -o bars.ppm`、`rp1cam -o picture.ppm`。
- [ ] **NVMe 根目錄腳本（`rpi5-nvme-root.sh`）**：目前僅在 QEMU 驗證；需在實機測試 NVMe 掛載、`hw.bcm2712_pcie.1.max_payload`（256/512）、`dma32=1`（視卡而定）與拔除/還原流程。

### 3.2 中優先（周邊介面與電源／效能功能）
- [ ] **GPIO / `hw.bcm2712_gpio.aon=1`**：驗證 ACT LED 與 regulator 保護（搭配 `hw.regulator.disable_unused=0`）。
- [ ] **SD 卡 UHS-I（`hw.sdhci_bcm2712.uhs=1/2`）**：備份 SD 卡後由 `1`（SDR50）測起，確認重開機與 `reboot -n` 行為。
- [ ] **PWM（`rp1_pwm`）**：確認輸出波形、頻率與 duty cycle。
- [ ] **ADC（`rp1_adc`）**：讀取 `dev.rp1_adc.0` 各通道與溫度值。
- [ ] **RTC（`rpi_rtc`）**：驗證讀寫時間與 `wakealarm` 定時喚醒（確認電池類型前勿設 `charge_uv`）。
- [ ] **PMIC（`rpi_pmic`）、風扇（`rpi_fan`）、溫度／降頻（`rpi_throttle`）、CPU 頻率（`dev.cpu.0.freq` / `powerd`）**：負載下確認讀數與溫控曲線。
- [ ] **亂數（`random` / `bcm2711-rng200`）與 watchdog（`watchdogd`）**：確認 `watchdogd` 觸發重開機行為。
- [ ] **SPI（`/dev/spigenX.Y`）**：啟用 `dtparam=spi=on` 後驗證基本 loopback，並確認 SPI10 維持不開放。
- [ ] **通用檢查腳本**：完整執行 `sh /root/rpi5-check.sh -t` 並保留基線報告。
