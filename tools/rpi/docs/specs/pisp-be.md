# BCM2712 PiSP Back End ISP 規格（`pisp-be`）

> 日期：2026-12-30
> 狀態：Phase 0 DTB 核對完成；Phase 1 安全骨架 `rpi_pisp.ko` 與 `tools/tools/pisptest` 已實作（預設 `hw.rpi_pisp.enable=0`，僅編譯與模擬驗證）
> 目標硬體：Raspberry Pi 5（BCM2712）內建 PiSP Back End（PiSP BE）ISP（`raspberrypi,pispbe`）
> 依據：`boot-rpi5/bcm2712-rpi-5-b.dtb` 與 `boot-rpi5/bcm2712d0-rpi-5-b.dtb`（`dtc` 反編譯核對）、[`bcm2712.dtsi`](../../../../sys/contrib/device-tree/src/arm64/broadcom/bcm2712.dtsi)、[`bcm2712_iommu.h`](../../../../sys/arm64/broadcom/bcm2712/bcm2712_iommu.h)、[`bcm2712_iommu.c`](../../../../sys/arm64/broadcom/bcm2712/bcm2712_iommu.c)、[`v3d_dmabuf.h`](../../../../sys/arm64/broadcom/bcm2712/v3d_dmabuf.h)、[`rp1_csi.c`](../../../../sys/arm64/broadcom/bcm2712/rp1_csi.c)、[`rpi_hevc.c`](../../../../sys/arm64/broadcom/bcm2712/rpi_hevc.c)。

---

## 1. 動機與定位

在 [secondary-gaps-triage.md](secondary-gaps-triage.md) 中，`brcm,bcm2712-pispbe` 原本因缺少實機與共用基礎而暫緩。目前本分支已具備四個關鍵拼圖，適合正式開立精簡規格：

1. **原生驅動路線已驗證**：`v3d`（[v3d-mesa-interface.md](v3d-mesa-interface.md)）與 `rpi_hevc`（[rpi-hevc-dec.md](rpi-hevc-dec.md)）皆採原生 FreeBSD ioctl + 精簡核心驅動，避免硬搬 Linux V4L2/Media Request。
2. **共用 IOMMU 模組已進樹**：[`bcm2712_iommu.ko`](../../../../sys/modules/bcm2712_iommu/Makefile) 已獨立模組化並以 `EXPORT_SYMS` 匯出四個核心符號，可直接服務同掛於 `iommu2` 的 `hevc_dec` 與 `pisp_be`。
3. **相機輸入鏈已擴展**：[`src/sys/dev/iicbus/sensor/`](../../../../sys/dev/iicbus/sensor/) 已有 `imx219.c` 與 `imx519.c`（另有 `ak7375.c` 對焦鏡頭），`rp1_csi.c` 可輸出 raw Bayer，使用者空間已有 [`rp1cam.c`](../../../tools/rp1cam/rp1cam.c) 與 [`rp1view.c`](../../../tools/rp1cam/rp1view.c)。
4. **跨裝置記憶體共享基礎已存在**：[`v3d_dmabuf.h`](../../../../sys/arm64/broadcom/bcm2712/v3d_dmabuf.h) 已在樹內提供類 `dma-buf` 的 fd/ref/fence 機制（目前已供 `v3d` 與 `rpi_kms` 共用）。

---

## 2. DTB 硬體資源核對（Phase 0）

已透過 `dtc -I dtb -O dts -q` 反編譯 `boot-rpi5/bcm2712-rpi-5-b.dtb`（C0）與 `boot-rpi5/bcm2712d0-rpi-5-b.dtb`（D0）並執行 `diff` 確認：兩版板子的 `pisp_be`、`hevc_dec`、`iommu2`、`iommuc` 節點**完全相同（零差異）**。

### 2.1 `pisp_be@880000` 節點實測值

| 屬性 | `boot-rpi5/bcm2712-rpi-5-b.dtb` / `bcm2712d0-rpi-5-b.dtb` | 備註 |
|---|---|---|
| 節點路徑 | `/axi/pisp_be@880000`（label `pisp_be`） | `status = "okay"` |
| `compatible` | `"raspberrypi,pispbe"` | **注意**：樹內 `bcm2712.dtsi` 宣告 `"brcm,bcm2712-pispbe", "raspberrypi,pispbe"`；驅動 probe 須同時比對 `"raspberrypi,pispbe"` 與 `"brcm,bcm2712-pispbe"` |
| `reg` | `<0x10 0x880000 0x00 0x4000>` | 實體位址 `0x1000880000`，大小 `0x4000`（16 KiB） |
| `interrupts` | `<0x00 0x48 0x04>` | **`GIC_SPI 72`**，`IRQ_TYPE_LEVEL_HIGH` |
| `clocks` | `<0x17 0x07>`（`&firmware_clocks 7`） | `firmware_clocks`（`"raspberrypi,firmware-clocks"`）ID `7`，由 `bcm2835_firmware` mailbox 控制，無獨立 `power-domains` |
| `clocks-names` | `"isp_be"` | 官方 DTB 原文拼作 `clocks-names`（少見複數拼法）；驅動應以 index `0` 取得 clock，勿寫死依賴 `"clock-names"` |
| `iommus` | `<0x49>`（`&iommu2`） | 與 `hevc_dec`（`/axi/codec@800000`）指向**完全相同的 `phandle = <0x49>`** |

### 2.2 共用 `iommu2` 確認

| 節點 | 關鍵屬性 |
|---|---|
| `hevc_dec: /axi/codec@800000` | `iommus = <0x49>`（`&iommu2`），`clocks = <0x17 0x0b>`（ID `11`） |
| `pisp_be: /axi/pisp_be@880000` | `iommus = <0x49>`（`&iommu2`），`clocks = <0x17 0x07>`（ID `7`） |
| `iommu2: /axi/iommu@5100` | `compatible = "brcm,bcm2712-iommu"`、`reg = 0x1000005100`（`0x80`）、`cache = <0x45>`（`&iommuc`）、`aperture-size = <0x01 0x00>`（**4 GiB**）、`#iommu-cells = <0x00>`、`phandle = <0x49>` |
| `iommuc: /axi/iommuc@5b00` | `compatible = "brcm,bcm2712-iommuc"`、`reg = 0x1000005b00`（`0x80`）、`phandle = <0x45>` |

> **差異提醒**：FreeBSD 樹內 `src/sys/contrib/device-tree/src/arm64/broadcom/bcm2712.dtsi` 第 647–652 行的 `isp: isp@1000880000` 目前**缺少 `iommus = <&iommu2>;`** 與 `clocks-names`。Pi 5 實機開機採用 `boot-rpi5/*.dtb`，因此執行期會拿到正確的 `iommus = <0x49>`；若未來補同步 `dtsi`，應一併補齊。

---

## 3. 與既有元件的整合設計

### 3.1 `bcm2712_iommu.ko`（`EXPORT_SYMS` 共用）

[`src/sys/modules/bcm2712_iommu/Makefile`](../../../../sys/modules/bcm2712_iommu/Makefile) 已匯出：
- `bcm2712_iommu_find(device_t consumer)`
- `bcm2712_iommu_map_pages(device_t iommu, uint64_t iova, vm_paddr_t pa, size_t len, uint32_t prot)`
- `bcm2712_iommu_unmap_pages(device_t iommu, uint64_t iova, size_t len)`
- `bcm2712_iommu_flush(device_t iommu)`

`rpi_pisp.ko` 應比照 `rpi_hevc.c` 宣告 `MODULE_DEPEND(rpi_pisp, bcm2712_iommu, 1, 1, 1)`，透過 `OFW "iommus"` 取得 `iommu2`。由於 `pisp_be` 與 `hevc_dec` **共用同一個 `iommu2` 的 4 GiB aperture**，在進入硬體提交階段（Phase 1/2）前必須解決 IOVA 位址區間分配互斥（避免兩個驅動各自從 `0x0` 分配 IOVA 而彼此覆寫 PTE）。建議後續在 `bcm2712_iommu` 補上簡單的 `vmem` 或區間分配器（或由 `bcm2712_iommu` 集中配發 IOVA）。

### 3.2 `bcm2835_firmware` 時脈（clock ID `7`）

- 透過 `firmware_clocks` ID `7`（`"isp_be"`）查詢與啟停時脈。
- **未啟用或無法確認時脈就緒前，不得讀寫 `0x1000880000` MMIO**，避免未上電匯流排存取造成整機當機。

### 3.3 `rp1_csi`（`imx219` / `imx519`）輸入鏈

- `rp1_csi.c`（`compatible = "raspberrypi,rp1-cfe"`）僅映射前 `RP1_CSI_NRES` 段（`CSI2`、`DPHY`、`MIPICFG`），**刻意不映射 RP1 上的 `PiSP FE`**，並透過 `video(4)` 輸出 raw Bayer 影格（`CSI2_DT_RAW8` / `CSI2_DT_RAW10`）。
- 因此本規格聚焦於 **memory-to-memory（M2M）** 的 PiSP BE 工作模式：userland（`rp1cam` / `rp1view` 或測試工具）從 `rp1_csi` 取得 `imx219`/`imx519` 的 raw Bayer 影格，交由 `/dev/pisp0` 完成 debayer、色彩校正、白平衡與縮放，再輸出 RGB/YUV 影格。
- `PiSP FE`（前端統計/壓縮，位於 RP1 PCIe 端）列為本規格非目標，待 BE 實機跑通後再視需要獨立評估。

### 3.4 `v3d_dmabuf` 零複製輸出（Phase 3）

- Phase 1–2 先採 per-fd `contigmalloc` / `cdev_pager_allocate` + `mmap`（與 `rpi_hevc.c` 一致），把核心邊界維持到最小。
- Phase 3 再將 `v3d_dmabuf.{c,h}` 抽為 BCM2712 共用模組（或由 `rpi_pisp` 匯入 `v3d_dmabuf_file_get()` / `v3d_dmabuf_file_create()`），讓 `/dev/pisp0` 的輸出 buffer 直接以 fd 交給 `v3d` shader 或 `rpi_kms` scanout，並配合 `rp1view` 達成零複製預覽。

---

## 4. Userland ABI：原生 `/dev/pisp0` ioctl vs Linux V4L2 M2M

| 面向 | **推薦：原生 `/dev/pisp0` ioctl** | 排除：模擬 Linux V4L2 M2M |
|---|---|---|
| Repo 一致性 | 完全沿用 `v3d` 與 `rpi_hevc`（`/dev/hevc0`）模式 | 需額外實作 `vb2`、multi-node subdev/media topology 與 `v4l2_meta_format` |
| 核心複雜度 | 精簡（約 6–7 個 fixed-width ioctl，無內嵌指標） | 極高，與 FreeBSD `video(4)` 並存且維護成本大 |
| Userland 整合 | 直接由 `rp1cam` / `rp1view` / `pisptest` 呼叫；未來需要時可在 userland 包薄適配層 | 理論上可接 libcamera `pisp` pipeline，但 FreeBSD 並無對應完整生態 |

### 擬議 `/dev/pisp0` ioctl 草案（`rpi_pisp_ioctl.h`）

| ioctl | 用途 |
|---|---|
| `PISP_IOC_GET_CAPS` | 查詢硬體版本、最大輸入/輸出解析度、支援格式、IOMMU 狀態與 `clock_hz` |
| `PISP_IOC_CREATE_BUF` / `DESTROY_BUF` | 配置/釋放 raw Bayer 輸入、輸出影格與 config/tiles 參數緩衝區（per-fd 隔離） |
| `PISP_IOC_MMAP_INFO` | 取得緩衝區 `mmap` offset |
| `PISP_IOC_SUBMIT` | 提交單次 BE job（輸入 BO、輸出 BO、config/tiles 結構與寬高/格式，回傳 `job_seq`） |
| `PISP_IOC_WAIT` | 等待 `job_seq` 完成或逾時（預設上限例如 200 ms） |
| `PISP_IOC_RESET` | 軟重設（一般由逾時錯誤恢復自動觸發） |

安全與隔離原則：
- 每個 `open("/dev/pisp0")` 擁有獨立緩衝區表，`close` / `SIGKILL` 時等待進行中 job 結束或 reset 後全數釋放。
- 硬體同一時間只執行一個 job，以 `mtx` 序列化佇列；逾時/錯誤路徑計入 `sysctl dev.rpi_pisp.0.*`。

---

## 5. 安全預設開關

比照 `hw.bcm2712_iommu.enable=0` 與 `hw.rpi_hevc.enable=0`，新驅動必須遵守：
- `hw.rpi_pisp.enable` 預設為 **`0`**（`CTLFLAG_RDTUN`）。
- 關閉時：不映射 MMIO、不觸碰任何 `0x1000880000` 暫存器、不啟停時脈、不建立 `/dev/pisp0`。
- 啟用但硬體提交暫存器/tiles 格式尚未於實機核對前，比照 `RPI_HEVC_HW_SUBMIT_VERIFIED` 設編譯期防護旗標：`PISP_IOC_SUBMIT` 回傳 `0` 並將 `req->error = EOPNOTSUPP` 寫回（讓 `ioctl` 正確 copyout），且將 `bus_setup_intr()` 與 `intr()` 一併放在 `#if` 內，避免未實作清中斷前註冊準位觸發中斷造成風暴。
- `detach` 時須先檢查 `open_count` / `active_maps`（回傳 `EBUSY`），並使用私有 `struct sysctl_ctx_list sysctl_ctx` 於 `detach` 提早釋放。

---

## 6. 分階段里程碑

| 階段 | 範圍 | 驗收標準 |
|---|---|---|
| **Phase 0：DTB 與依賴核對** | 反編譯 C0/D0 DTB、確認 `iommu2` 共用、`firmware_clocks` ID `7`、整理本規格 | **已完成** |
| **Phase 1：最小 Bring-up 與 `/dev/pisp0` 骨架** | `rpi_pisp.ko`（`hw.rpi_pisp.enable=0` 預設關閉）、probe/attach、時脈查詢、`GIC_SPI 72` 中斷骨架、`/dev/pisp0`（`0660`）、`bcm2712_iommu` 查找、userland `pisptest` smoke test | `RPI5` / `RPI5-NODEBUG` 編譯通過；實機 `kldload` 不當機且 `dev.rpi_pisp.0.*` 可見 |
| **Phase 2：核心 ISP 管線（Debayer / WB / AE）** | 核對 BE 暫存器、tiles 與 config 格式；實作 `PISP_IOC_SUBMIT` / `WAIT` / 逾時恢復；支援 `RAW8`/`RAW10` → RGB/YUV、基礎白平衡（WB）與簡易 AE 統計回饋 | 以 `imx219`（及 `imx519`）實拍 raw 檔輸入 `/dev/pisp0`，輸出色彩正確、無破圖且連續跑 1000 幀無 hang |
| **Phase 3：零複製整合（`rp1_csi` / `rp1view`）** | 抽離/共用 `v3d_dmabuf`、實作 `EXPORT_DMABUF` / `IMPORT_DMABUF` 與 fence 同步；打通 `rp1_csi` → `pisp0` → `rp1view` / `rpi_kms` | 即時預覽無 CPU 整幀拷貝，長時間執行無記憶體洩漏 |

---

## 7. 風險與開放問題

1. **共用 `iommu2` 的 IOVA 衝突與未驗證暫存器**：`bcm2712_iommu.c` 目前 `BCM2712_IOMMU_HW_VERIFIED == 0`，且尚未提供跨裝置（`hevc_dec` + `pisp_be`）的 IOVA 配置器；這是 Phase 2 實機硬體提交前的最大前置阻塞。
2. **無公開硬體手冊（tiles / config 格式）**：PiSP BE 的暫存器序列、Bayer/AWB/CCM/Denoise config 結構與 tile 切割演算法須對照 Raspberry Pi 公開的 `linux` `raspberrypi/pispbe` 與 `libpisp` 實作核對。
3. **16 GB Pi 5 >4 GiB 記憶體限制**：需確認 `pisp_be` 是否強制經由 `iommu2` 存取高於 4 GiB 的實體記憶體，或是否可先以 32-bit `contigmalloc` 作為 Phase 1/2 替代。
4. **時脈與上電順序**：需實機驗證 `firmware_clocks` ID `7`（`isp_be`）的啟停是否足夠，或是否另有隱含的電源域相依。
5. **`bcm2712.dtsi` 與官方 DTB 同步**：`clocks-names`（官方 DTB 拼法）與缺少 `iommus = <&iommu2>;` 的差異需於未來同步 `dtsi` 時修正。
6. **3A（AE/AWB/AF）歸屬**：應全部留在 userland（例如 `rp1cam` / 獨立 daemon），核心驅動只負責搬運統計 buffer 與套用參數。
