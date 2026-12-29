# BCM2712 HEVC 硬體解碼器規格（`rpi-hevc-dec`）

> 日期：2026-12-30
> 狀態：Phase 1 / 基礎骨架已實作並通過編譯驗證（`RPI5`、`RPI5-NODEBUG` 皆 `rc=0`）；尚未於 Pi 5 實機驗證
> 目標硬體：Raspberry Pi 5（BCM2712）內建 4K60 HEVC / H.265 stateless 解碼器（`brcm,bcm2712-hevc-dec`）
> 依據：`boot-rpi5/bcm2712-rpi-5-b.dtb` 與 `bcm2712d0-rpi-5-b.dtb`（`dtc` 反編譯核對）、`src/sys/contrib/device-tree/src/arm64/broadcom/bcm2712.dtsi`、`src/sys/arm64/broadcom/bcm2712/`（`v3d_dmabuf.*`、`v3d_sync.*`、`rp1_csi.c`、`hailo`）、以及 Linux 上游 `rpi-hevc-dec` 公開資料。

---

## 1. 為什麼現在值得重新評估

在 [secondary-gaps-triage.md](secondary-gaps-triage.md) 中，`rpi-hevc-dec` 原本列為「暫緩」，主因是 FreeBSD 缺少 Linux V4L2 stateless codec 架構。但這幾天本分支已經建立三個關鍵基礎：

1. **原生介面路線已驗證成功**：[v3d-mesa-interface.md](v3d-mesa-interface.md) 走原生 FreeBSD ioctl 而非硬搬 LinuxKPI，成功跑通 `v3d` + Mesa + Wayland 桌面。
2. **原生緩衝區共享基礎已在樹內**：`src/sys/arm64/broadcom/bcm2712/v3d_dmabuf.{c,h}` 與 `v3d_sync.{c,h}` 已提供類似 Linux `dma-buf` / `sync_file` 的跨裝置記憶體與同步介面，未來有機會將解碼後的影格零複製（zero-copy）交給 `v3d` / `rpi_kms` 顯示。
3. **影像與 AI 管線已就緒**：`rp1_csi` + `rp1cam` / `rp1view` 與 `hailo` 都證明本 repo 能以「小而乾淨的核心驅動 + userland 工具／薄適配層」穩定落地。

---

## 2. 硬體資源與管道架構

### 2.1 MMIO 與 DTS（BCM2712）

`src/sys/contrib/device-tree/src/arm64/broadcom/bcm2712.dtsi` 第 199 行已有 `ranges = <0x00000000  0x10 0x00000000  0x80000000>;`，但**目前尚未包含 HEVC codec 節點**。

已透過 `dtc` 反編譯 `boot-rpi5/bcm2712-rpi-5-b.dtb` 與 `bcm2712d0-rpi-5-b.dtb` 核對完成（兩版板子的 `hevc_dec` 節點完全相同）：

| 區塊 / 屬性 | 實測值（`boot-rpi5/bcm2712-rpi-5-b.dtb`） | 說明 |
|---|---|---|
| 節點路徑 | `/axi/codec@800000`（label `hevc_dec`） | `/axi` `ranges`/`dma-ranges` 已涵蓋 `0x10_00000000` 空間 |
| `compatible` | `"brcm,bcm2712-hevc-dec", "raspberrypi,hevc-dec"` | 對應 Linux `drivers/media/platform/raspberrypi/hevc_dec/` |
| `reg` (`hevc`) | `0x1000800000`，大小 `0x10000`（64 KiB） | HEVC 主暫存器區塊 |
| `reg` (`intc`) | `0x1000840000`，大小 `0x1000`（4 KiB） | 解碼器專屬中斷控制器（Phase 1 / Phase 2 中斷匯整） |
| `interrupts` | `<0x00 0x62 0x04>` | **`GIC_SPI 98`**，`IRQ_TYPE_LEVEL_HIGH` |
| `clocks` | `<&firmware_clocks 11>`（`0x0b`，`clock-names = "hevc"`） | 由 VideoCore 韌體 mailbox（`bcm2835_firmware`）控制，無獨立 `power-domains` 屬性 |
| `iommus` | `<&iommu2>`（`/axi/iommu@5100`） | `reg = 0x1000005100`（`0x80`），`cache = <&iommuc>`（`0x1000005b00`，`0x80`），**`aperture-size = 4 GiB`**（`<0x01 0x00>`） |

> **關鍵發現（共用 `iommu2`）**：`/axi/pisp_be@880000`（`raspberrypi,pispbe`）也掛在同一個 `iommu2`（phandle `0x49`）上，代表未來只要補上精簡的 `bcm2712_iommu`（`iommu2` + `iommuc`），就能同時解鎖 HEVC 解碼與 PiSP BE ISP。

### 2.2 Stateless 兩階段解碼管線

BCM2712 的 HEVC 硬體是 **stateless** 解碼器，不包含韌體迴圈也不解析容器（MP4/MKV）。userland 必須先拆解 SPS/PPS、slice header、scaling list 與參考影格列表（RPS），再逐張送交硬體執行：

```text
Userland (位元流解析 / SPS / PPS / Slice Params / Reference Frames)
   │
   ▼  submit job（bitstream BO + params + DPB refs）
┌───────────────────────────────────────────────────────────────────┐
│ Phase 1（CABAC / Syntax Parsing）                                 │
│   輸入：壓縮 HEVC slice bitstream + 參數暫存器                    │
│   輸出：內部工作緩衝區（PU / Coeff / VP 緩衝區）                  │
│   完成：intc Phase 1 IRQ                                          │
├───────────────────────────────────────────────────────────────────┤
│ Phase 2（Reconstruction / MC / Deblocking / SAO）                 │
│   輸入：Phase 1 輸出 + 參考影格 Y/UV + ColMV（時間運動向量）      │
│   輸出：重建後 Y/UV 影格（通常為 Broadcom tiled 格式，待核對）    │
│   完成：intc Phase 2 IRQ                                          │
└───────────────────────────────────────────────────────────────────┘
   │
   ▼  done / fence signal（未來可匯出 v3d_dmabuf 零複製顯示）
```

> **記憶體配置關鍵點**：
> - `PU`（Prediction Unit）、`ColMV`（Collocated Motion Vectors）與 `VP`/coeff 緩衝區在 4K 10-bit 下體積不小；Linux 上游曾討論這些內部工作緩衝區對 CMA（連續記憶體池）的壓力。
> - FreeBSD 端應確認是否需透過 `busdma` 40-bit/32-bit 限制配置連續記憶體（或走 `bcm2712-iommu` 分頁映射，待核對硬體是否強制經由 IOMMU）。

### 2.3 非目標（Non-Goals）

- 不做硬體編碼（BCM2712 無硬體 H.265/H.264 編碼器）。
- 不做 H.264 硬體解碼（Pi 5 已移除舊版 H.264 硬體解碼器，H.264 由 CPU 軟體解碼）。
- 第一版不做 AV1 / VP9。
- 第一版不強制支援 4K 10-bit HDR metadata 與零複製直接送 DRM plane，先以 1080p 8-bit 逐位元組正確輸出為驗收標準。

---

## 3. Userland ABI 路線評估

| 路線 | 做法 | 優點 | 缺點 |
|---|---|---|---|
| **路線 A：原生 `/dev/hevc0` ioctl + 測試工具 / FFmpeg thin backend** | 核心只暴露精簡 stateless submit ioctl（約 6–8 個），沿用 `v3d_dmabuf` 概念 | 核心碼最小（類似 `v3d.c`、`rp1_csi.c`），最容易 bring-up 與除錯 | 一般播放器（mpv/FFmpeg）需加薄適配層或先用自訂 CLI 驗證 |
| **路線 B：完整模擬 Linux V4L2 Stateless + Media Request API** | 在核心實作 `vb2`、`media_request`、數十個 `V4L2_CID_STATELESS_HEVC_*` | 理論上可直接相容未修改的 FFmpeg `v4l2request` | 工程量巨大、與本 repo 原生路線衝突、維護成本極高 |
| **路線 C：原生 `/dev/hevc0` + Userland VA-API backend（`libva` driver）** | 核心維持路線 A 的精簡 `/dev/hevc0` ioctl；在 userland 實作薄 `libva` driver | 核心保持精簡乾淨，同時讓既有 FFmpeg / mpv / GStreamer 透過 VA-API 直接吃到硬解 | 需額外實作一層 `va_backend.h`（可在 Phase 1 硬體跑通後再加） |

**建議路線：`路線 A（Phase 0–2）→ 視需求疊加路線 C（Phase 3）`**，明確排除路線 B。

理由：
1. 核心驅動只要穩定做好「供電/時脈/重設 → Phase 1 submit/IRQ → Phase 2 submit/IRQ → 輸出 Y/UV 影格 + 錯誤恢復」。
2. 在核心與 userland 邊界使用與 `v3d` 相同的原生模式，避免拖入 V4L2 `vb2` / Media Request 框架。
3. 把播放器生態相容（VA-API / FFmpeg）留在 userland，迭代速度快且不會把核心弄亂。

---

## 4. 擬議核心介面（`/dev/hevc0`）

第一版精簡 ioctl 設計（僅概念草案，暫存器與結構欄位須對照硬體實作定案）：

| ioctl | 用途 |
|---|---|
| `HEVC_IOC_GET_CAPS` | 查詢硬體版本、支援最大解析度/位元深度、是否需連續記憶體 |
| `HEVC_IOC_CREATE_BUF` / `DESTROY_BUF` | 配置/釋放 bitstream、輸出影格、內部參考緩衝區（可預留 `HEVC_IOC_EXPORT_DMABUF` 對接 `v3d_dmabuf`） |
| `HEVC_IOC_MMAP_INFO` | 取得緩衝區 mmap offset（供 CPU 寫入 bitstream 與讀回影格） |
| `HEVC_IOC_SUBMIT` | 提交單張 stateless 解碼工作（SPS/PPS/slice 參數結構、bitstream BO、DPB 參考 BO 列表、輸出 BO，回傳 job seq / fence） |
| `HEVC_IOC_WAIT` | 等待指定 job 完成或逾時（預設上限例如 200 ms，避免壞位元流卡死） |
| `HEVC_IOC_RESET` | 異常或測試時的軟重設（一般由逾時恢復自動觸發） |

鎖定與隔離原則：
- 每個 `open("/dev/hevc0")` 維護獨立的緩衝區表與 `colmv`/`pu`/`vp` context，行程結束（`close` / `SIGKILL`）時自動等待進行中工作結束或 reset 後回收所有記憶體。
- 硬體同一時間只跑一個 Phase 1 與一個 Phase 2 工作，以 `mtx` + 兩個佇列序列化（Phase 1 完成後可流水線推進至 Phase 2，讓下一張的 Phase 1 與當張的 Phase 2 重疊）。
- 所有錯誤路徑（逾時、`phase1_cb` / `post_wait` 異常、AXI error）須有 `sysctl dev.rpi_hevc.0.*` 計數器與自動 reset 恢復。

---

## 5. 分階段實作計畫與目前狀態

| 階段 | 範圍 | 狀態 / 驗收標準 |
|---|---|---|
| **Phase 0：DTB 與硬體規格核對** | 反編譯 `boot-rpi5/bcm2712-rpi-5-b.dtb` / `bcm2712d0-rpi-5-b.dtb` | **已完成**：已確認 `hevc`/`intc` 位址、`GIC_SPI 98`、`firmware_clocks` ID `11`、無 `power-domains`、共用 `iommu2`（4 GiB aperture） |
| **Phase 1：最小核心 Bring-up + `/dev/hevc0` ABI 骨架** | `rpi_hevc.c`、`rpi_hevc_reg.h`、`rpi_hevc_ioctl.h`、`bcm2712_iommu.{c,h}` 並整併至 `rpi_hevc.ko` | **已實作並通過編譯驗證**（`RPI5` / `RPI5-NODEBUG` `rc=0`、`rpi5-check.sh` 已補可選檢查）；**待實機驗證** |
| **Phase 2：單張 I-frame / 連續 P/B-frame 硬解** | 實機核對未驗證暫存器、填補 `BCM2712_IOMMU_HW_VERIFIED` 與 `RPI_HEVC_HW_SUBMIT_VERIFIED`、實作 Phase 1/2 提交與 CLI 測試工具 | 待辦：用標準 1080p 8-bit HEVC 測試片段與 FFmpeg 軟體解碼逐影格比對 |
| **Phase 3：10-bit / 4K60 / `v3d_dmabuf` 與播放器整合** | 補 10-bit、4K 工作緩衝區回收策略、Tiled→NV12/直接給 `v3d` 零複製、評估薄 VA-API backend | 待辦 |

### 5.1 已實作檔案與建置結果（2026-12-30）

| 檔案 | 說明 |
|---|---|
| [`rpi_hevc_reg.h`](../../../../sys/arm64/broadcom/bcm2712/rpi_hevc_reg.h) | 已核對 Phase 1/2 偏移（`ARG_IC_ICTRL`、`RPI_SPS0`/`SPS1`/`PPS`、`RPI_SLICE`、`RPI_TILESTART`/`TILEEND`、`RPI_SLICESTART`、`RPI_MODE`、`RPI_QP`、`RPI_CONTROL`、`RPI_STATUS`、`RPI_BFBASE`、`RPI_CFBASE`/`CFNUM`/`CFSTATUS`、`RPI_PURSTRIDE`、`RPI_COEFFRBASE`、`RPI_OUTYBASE`/`OUTCBASE`、`RPI_FRAMESIZE`、`RPI_MVBASE`）與部分 `ARG_IC_ICTRL_*` bit；未驗證欄位仍明確標註 `[UNVERIFIED]` |
| [`rpi_hevc_ioctl.h`](../../../../sys/arm64/broadcom/bcm2712/rpi_hevc_ioctl.h) | 原生 `/dev/hevc0` ioctl ABI（`GET_CAPS`、`CREATE_BUF`、`DESTROY_BUF`、`MMAP_INFO`、`SUBMIT`、`WAIT`、`RESET`），fixed-width 無指標 |
| [`bcm2712_iommu.h`](../../../../sys/arm64/broadcom/bcm2712/bcm2712_iommu.h) / [`bcm2712_iommu.c`](../../../../sys/arm64/broadcom/bcm2712/bcm2712_iommu.c) | 獨立核心模組 `bcm2712_iommu.ko`（`EXPORT_SYMS` 匯出 `find`/`map_pages`/`unmap_pages`/`flush`）；支援 `brcm,bcm2712-iommu` 與 `brcm,bcm2712-iommuc`；預設 `hw.bcm2712_iommu.enable=0`；已補核對 `MMMU_CTRL_STATS_ENABLE`/`TLB_CLEAR` 與 `PT_PA_BASE`/`STALL`/`SHOOT_DOWN`/`BYPASS_*`/`MISC` 偏移 |
| [`rpi_hevc.c`](../../../../sys/arm64/broadcom/bcm2712/rpi_hevc.c) | 獨立核心模組 `rpi_hevc.ko`（`MODULE_DEPEND(rpi_hevc, bcm2712_iommu, 1, 1, 1)`）；預設 `hw.rpi_hevc.enable=0`；啟用後建立 `/dev/hevc0`（`0660`）、per-fd `contigmalloc`/`cdev_pager_allocate` 緩衝區表、ioctl、IRQ 計數與 `dev.rpi_hevc.0.*` sysctl |
| [`src/sys/conf/files.arm64`](../../../../sys/conf/files.arm64) / [`src/sys/modules/Makefile`](../../../../sys/modules/Makefile) | 拆分 `bcm2712_iommu` 與 `rpi_hevc` 兩個獨立模組與 kernel option（`src/sys/modules/bcm2712_iommu/Makefile`、`src/sys/modules/rpi_hevc/Makefile`） |
| [`src/tools/tools/hevctest/hevctest.c`](../../../tools/hevctest/hevctest.c) / [`Makefile`](../../../tools/hevctest/Makefile) | Userland `/dev/hevc0` smoke test（`-d <device>`）：覆蓋 `GET_CAPS`、`CREATE_BUF`/`MMAP_INFO`/`mmap`/`munmap`/`DESTROY_BUF`、`SUBMIT`（接受 `error == EOPNOTSUPP` 或 `errno == EOPNOTSUPP`）、`WAIT` 逾時、`RESET`、重複 open/close 與子行程 `SIGKILL` 回收 |
| [`src/tools/rpi/rpi5-check.sh`](../../rpi5-check.sh) | 新增 `HEVC decoder`（`BCM2712 HEVC decoder`）與 `BCM2712 IOMMU` 可選檢查，並於報告中蒐集 `dev.rpi_hevc` / `dev.bcm2712_iommu` |

- **編譯驗證結果**：
  - `./src/tools/rpi/build-kernel.sh RPI5`：`rc=0`（`bcm2712_iommu.ko` 與 `rpi_hevc.ko` 皆獨立編譯連結，零 error / 零 warning）
  - `./src/tools/rpi/build-kernel.sh RPI5-NODEBUG`：`rc=0`（`bcm2712_iommu.ko` 與 `rpi_hevc.ko` 皆獨立編譯連結，零 error / 零 warning）
  - `hevctest.c` 交叉編譯檢查（`tools-xbin/clang -target aarch64-unknown-freebsd16.0 -Wall -Wextra -Werror -std=gnu11 -fsyntax-only`）：exit `0`（零 error / 零 warning）
  - `sh -n src/tools/rpi/rpi5-check.sh`：通過
  - （註：首輪 `RPI5` 建置曾發現 `rpi_hevc.c` 缺 `#include <sys/rwlock.h>`，已補齊並於後續雙核心驗證通過。）
- **尚未於實機驗證項目（已以安全開關隔離）**：
  - `hw.rpi_hevc.enable=0`、`hw.bcm2712_iommu.enable=0` 預設關閉，避免未上電/未驗證暫存器存取造成當機。
  - `BCM2712_IOMMU_HW_VERIFIED == 0`：`MMMU_PT_PA_BASE` shift、`SHOOT_DOWN`/`BYPASS_*`/`MISC`/`CAP_EXCEEDED_ABORT_EN` bit 定義、TLB flush/polling 流程、硬體 PTE 格式與 `iommuc`（`0x1000005b00`）暫存器尚未於實機驗證；`bcm2712_iommu_flush()` 回傳 `EOPNOTSUPP`。
  - `RPI_HEVC_HW_SUBMIT_VERIFIED == 0`：`HEVC_IOC_SUBMIT` 驗證參數與分配 `job_seq` 後回傳 `0`，將錯誤放在 `req->error = EOPNOTSUPP`（讓 ioctl 正確 copyout）；`bus_setup_intr()` 與 `rpi_hevc_intr()` 皆以 `#if RPI_HEVC_HW_SUBMIT_VERIFIED` 隔離，Phase 1 不註冊中斷、不盲寫未驗證的 `ARG_IC_ICTRL` bit。
  - 尚未在實機驗證 `kldload bcm2712_iommu` / `kldload rpi_hevc`、執行 `hevctest`、`/dev/hevc0` 緩衝區 mmap/回收、時脈/供電順序與 16 GB 板上是否強制依賴 IOMMU。

---

## 6. 風險與開放問題（Open Decisions）

1. **IOMMU 依賴（最大硬體未知數）**：BCM2712 上 `rpi-hevc-dec` 是否強制需要 `bcm2712-iommu` 才能存取 >4 GB 實體記憶體（16 GB Pi 5）？若只用 `busdma` 32-bit/40-bit bounce 或保留連續區域是否可行？**必須在 Phase 0 優先確認**。
2. **輸出影格像素格式**：Broadcom HEVC 解碼輸出預設為 tiled 格式（如 SAND128）；若沒有硬體格式轉換，直接輸出給 `v3d` shader 取樣 vs. `rpi_kms` 直接掃描 vs. CPU detile 的效能差異需量測。
3. **DMA-BUF / Fence 共享介面**：要直接把 `v3d_dmabuf.{c,h}` 抽成 BCM2712 共用模組（供 `v3d`、`rpi_kms`、`rpi_hevc` 一起用），還是先讓 `rpi_hevc` 走獨立 `mmap` 複製驗證完再抽共用？建議 **Phase 2 先獨立 `mmap`，Phase 3 再抽共用**。
4. **播放器對接方式**：Phase 2 跑通後，是否優先實作薄 `libva` backend（路線 C）讓 mpv/FFmpeg 直接用，還是先做 FFmpeg patch？
5. **電源與時脈控制**：需確認 HEVC 電源域與時脈是否透過 `bcm2835_firmware` mailbox 控制，並避免在未上電／無時脈狀態下讀取 `0x1000800000` 導致整機當住（比照 `v3d.c` 的 `hw.v3d.enable` 安全開關做法，建議預設 `hw.rpi_hevc.enable=0`）。
