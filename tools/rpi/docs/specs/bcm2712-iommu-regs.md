# BCM2712 IOMMU 與 HEVC 解碼器暫存器驗證與解鎖規格

本文件定義 Raspberry Pi 5 Model B Rev 1.1 上將 [bcm2712_iommu.c](../../../../sys/arm64/broadcom/bcm2712/bcm2712_iommu.c) 的 `BCM2712_IOMMU_HW_VERIFIED` 與 [rpi_hevc.c](../../../../sys/arm64/broadcom/bcm2712/rpi_hevc.c) 的 `RPI_HEVC_HW_SUBMIT_VERIFIED` 由 `0` 切換為 `1` 之前的已知實機事實、待核對符號清單、前置條件，以及分階段驗證與回滾計畫。

> [!IMPORTANT]
> 本文件不推測或新增任何未見於目前倉庫檔案的暫存器偏移量或位元定義。所有標記為 `[UNVERIFIED]` 或尚未定義的符號，必須先逐項核對上游 Linux 原始碼後才可實作硬體寫入邏輯。

相關檔案：
- [bcm2712_iommu.c](../../../../sys/arm64/broadcom/bcm2712/bcm2712_iommu.c)
- [bcm2712_iommu.h](../../../../sys/arm64/broadcom/bcm2712/bcm2712_iommu.h)
- [rpi_hevc.c](../../../../sys/arm64/broadcom/bcm2712/rpi_hevc.c)
- [rpi_hevc_reg.h](../../../../sys/arm64/broadcom/bcm2712/rpi_hevc_reg.h)
- [iommu-hevc-pisp-bringup.md](./iommu-hevc-pisp-bringup.md)
- [rpi-hevc-dec.md](./rpi-hevc-dec.md)

---

## 1. 實機唯讀驗證事實

- 驗證基準：commit `14be93748e77`，日期 `2026-12-31`，平台 Raspberry Pi 5 Model B Rev 1.1。
- 驗證模式：唯讀 attach 與暫存器快照（`BCM2712_IOMMU_HW_VERIFIED=0`、`RPI_HEVC_HW_SUBMIT_VERIFIED=0`，未對任何暫存器執行寫入）。

### 1.1 BCM2712 IOMMU 與 IOMMUC

| 裝置節點 | MMIO 區段 | `ctrl_snapshot` (`0x00`) | `cap_snapshot` (`0x14`) | 配置之 `pt_pa` | 備註 |
| --- | --- | --- | --- | --- | --- |
| `iommu@5100` | `0x1000005100-0x100000517f` | `0x00000000` | `0x00000fff` | `0x2520c9000` | 4 GiB aperture（HEVC / PiSP-BE 共用） |
| `iommu@5200` | `0x1000005200-0x100000527f` | `0x00000000` | `0x00000fff` | `0x231eac000` | 唯讀快照 |
| `iommu@5280` | `0x1000005280-0x10000052ff` | `0x00000000` | `0x00000fff` | `0x377c1d000` | 唯讀快照 |
| `iommuc@5b00` | `0x1000005b00-0x1000005b7f` | — | — | — | 共用 L2 TLB / cache controller（`cache_ready_ro`） |

### 1.2 關鍵風險：`pt_pa` 皆高於 4 GiB

實機（修改前，`14be93748e77`）三個 IOMMU 實例配置到的 root shadow page table 實體位址分別為 `0x2520c9000`、`0x231eac000`、`0x377c1d000`，**全部超過 4 GiB**（修改後的 `pt_pa` 待實機重測）。

- [bcm2712_iommu.c](../../../../sys/arm64/broadcom/bcm2712/bcm2712_iommu.c) 的 `bcm2712_iommu_attach()` **現已將第一層頁表的 `contigmalloc()` 上界限制為 `BUS_SPACE_MAXADDR_32BIT`**；硬體用的第二層頁表（L2）尚未實作。
- **明確前置條件**：在寫入 `MMMU_PT_PA_BASE_OFFSET`（`0x04`）之前，仍須：
  1. 核對上游 `drivers/iommu/bcm2712-iommu.c` 的 `MMMU_PT_PA_BASE` shift 與位元寬度，確認硬體是否能完整定址高於 4 GiB 的實體位址；
  2. （已完成，第一層頁表）`bcm2712_iommu_attach()` 的 `contigmalloc()` 上界已改為 `BUS_SPACE_MAXADDR_32BIT`；未來實作硬體用的第二層頁表（L2）時須套用相同限制或依第 1 點核定之位寬配置。

### 1.3 HEVC 解碼器（`rpi_hevc0`）

| 項目 | 實機數值 |
| --- | --- |
| MMIO `reg[0]` (`"hevc"`) | `0x1000800000-0x100080ffff`（64 KiB） |
| MMIO `reg[1]` (`"intc"`) | `0x1000840000-0x1000840fff`（4 KiB） |
| 中斷資源 | `irq 67`（DTB 註記為 `GIC_SPI 98, IRQ_TYPE_LEVEL_HIGH`） |
| 量測時脈 `clock_hz` | `910014016` Hz（`BCM2835_FIRMWARE_CLOCK_ID_HEVC`） |

另外注意 [rpi_hevc.c](../../../../sys/arm64/broadcom/bcm2712/rpi_hevc.c) 中目前有兩個實作細節須在解鎖前同步檢視：
- `rpi_hevc_ioc_create_buf()` 已將緩衝區配置限制在 `BUS_SPACE_MAXADDR_32BIT`。
- `rpi_hevc_buf_dma_ok()` 只要 `sc->iommu != NULL` 就直接回傳 `true`；目前 `hw.bcm2712_iommu.enable=1` 且 `BCM2712_IOMMU_HW_VERIFIED=0` 時，硬體轉譯尚未啟用，但 `bcm2712_iommu_find()` 已會回傳非 `NULL` 指標。解鎖過程中必須確認兩者語意一致，避免誤放行高於 4 GiB 的 DMA 緩衝區。

---

## 2. 解鎖前必須核對的上游符號與語意

在修改 `BCM2712_IOMMU_HW_VERIFIED` 或 `RPI_HEVC_HW_SUBMIT_VERIFIED` 為 `1` 之前，必須逐項核對上游 Linux 原始碼。

### 2.1 `drivers/iommu/bcm2712-iommu.c` 與 `drivers/iommu/bcm2712-iommu-cache.c`

目前 [bcm2712_iommu.c](../../../../sys/arm64/broadcom/bcm2712/bcm2712_iommu.c) 註解中已標記為 Verified 的偏移與位元：
- `MMMU_CTRL_OFFSET`（`0x00`）：`MMMU_CTRL_ENABLE`（`1U << 0`）、`MMMU_CTRL_STATS_ENABLE`（`1U << 1`）、`MMMU_CTRL_TLB_CLEAR`（`1U << 2`）、`MMMU_CTRL_CAP_EXCEEDED`（`1U << 27`）
- `MMMU_PT_PA_BASE_OFFSET`（`0x04`）—— **僅偏移已驗證，PA shift 尚未驗證**
- `MMMU_STALL_OFFSET`（`0x10`）
- `MMMU_ADDR_CAP_OFFSET`（`0x14`）：`MMMU_ADDR_CAP_ENABLE`（`1U << 31`）、`MMMU_ADDR_CAP_SHIFT`（`28`，單位 256 MiB）—— **4 GiB aperture 的精確值與遮罩編碼尚未驗證**
- `MMMU_SHOOT_DOWN_OFFSET`（`0x18`）—— **位元位置尚未驗證**
- `MMMU_BYPASS_START_OFFSET`（`0x1c`）—— **位元位置尚未驗證**
- `MMMU_BYPASS_END_OFFSET`（`0x20`）—— **位元位置尚未驗證**
- `MMMU_MISC_OFFSET`（`0x24`）—— **位元位置尚未驗證**

以下項目目前於 [bcm2712_iommu.c](../../../../sys/arm64/broadcom/bcm2712/bcm2712_iommu.c) 明確列為 **UNVERIFIED**，必須在解鎖 `BCM2712_IOMMU_HW_VERIFIED` 前完成核對：
1. `MMMU_CTRL_CAP_EXCEEDED_ABORT_EN` 的精確位元位置。
2. `MMMU_PT_PA_BASE` 的實體位址 shift 與有效位元寬度（對應第 1.2 節 `pt_pa > 4 GiB` 風險）。
3. `MMMU_SHOOT_DOWN_SHOOTING` 與 `MMMU_SHOOT_DOWN_SHOOT` 的精確位元位置。
4. `MMMU_BYPASS_START_ENABLE` 與 `MMMU_BYPASS_START_INVERT` 的精確位元位置。
5. `MMMU_BYPASS_END_ENABLE` 的精確位元位置。
6. `MMMU_MISC_SINGLE_TABLE` 的精確位元位置。
7. `MMMU_ADDR_CAP_OFFSET` 針對 4 GiB aperture 的精確值／遮罩編碼（以及為何實機唯讀快照為 `0x00000fff`）。
8. TLB clear / shootdown 的輪詢順序與逾時條件。
9. Illegal / fault address 與狀態暫存器的偏移與位元定義。
10. 硬體 L1/L2 PTE 編碼格式（4 KiB vs 2 MiB 區分、valid 位元、讀寫權限位元、cacheability 位元）。
11. `brcm,bcm2712-iommuc`（`0x1000005b00`）的 control / flush / status 暫存器映射與同步順序。
12. `bcm2712_iommu_hw_enable()` 與 `bcm2712_iommu_hw_flush()` 的實際暫存器操作流程（目前於 `#if BCM2712_IOMMU_HW_VERIFIED` 內為空殼）。

### 2.2 Raspberry Pi HEVC 解碼器驅動（`drivers/media/platform/raspberrypi/hevc_dec/hevc_d_hw.h`）

目前 [rpi_hevc_reg.h](../../../../sys/arm64/broadcom/bcm2712/rpi_hevc_reg.h) 註解中已標記為 `[VERIFIED]` 的項目：
- 子區塊基底：`RPI_HEVC_PHASE1_BASE`（`0x0000`）、`RPI_HEVC_PHASE2_BASE`（`0x8000`）
- 中斷控制器：`ARG_IC_ICTRL` / `RPI_HEVC_INTC_ICTRL`（`0x0000`）
  - `ARG_IC_ICTRL_ACTIVE1_INT_SET`（`1u << 0`, W1C）、`ARG_IC_ICTRL_ACTIVE1_EDGE_SET`（`1u << 1`）、`ARG_IC_ICTRL_ACTIVE1_EN_SET`（`1u << 2`）
  - `ARG_IC_ICTRL_ACTIVE2_INT_SET`（`1u << 4`, W1C）
- Phase 1：`RPI_SPS0`（`0x0000`）、`RPI_SPS1`（`0x0004`）、`RPI_PPS`（`0x0008`）、`RPI_SLICE`（`0x000c`）、`RPI_TILESTART`（`0x0010`）、`RPI_TILEEND`（`0x0014`）、`RPI_SLICESTART`（`0x0018`）、`RPI_MODE`（`0x001c`）、`RPI_QP`（`0x0030`）、`RPI_CONTROL`（`0x0034`）、`RPI_STATUS`（`0x0038`）、`RPI_BFBASE`（`0x0040`）、`RPI_CFBASE`（`0x006c`）、`RPI_CFNUM`（`0x0070`）、`RPI_CFSTATUS`（`0x0074`）
- Phase 2：`RPI_PURSTRIDE`（`0x8004`）、`RPI_COEFFRBASE`（`0x8008`）、`RPI_OUTYBASE`（`0x8018`）、`RPI_OUTCBASE`（`0x8020`）、`RPI_FRAMESIZE`（`0x802c`）、`RPI_MVBASE`（`0x8030`）

以下項目目前於 [rpi_hevc_reg.h](../../../../sys/arm64/broadcom/bcm2712/rpi_hevc_reg.h) 或 [rpi_hevc.c](../../../../sys/arm64/broadcom/bcm2712/rpi_hevc.c) 明確列為 `[UNVERIFIED]` 或尚未定義，必須在解鎖 `RPI_HEVC_HW_SUBMIT_VERIFIED` 前完成核對：
1. `ARG_IC_ICTRL_ACTIVE2_EDGE_SET`（目前標記 `[UNVERIFIED]`，值暫列 `1u << 5`）。
2. `ARG_IC_ICTRL_ACTIVE2_EN_SET`（目前標記 `[UNVERIFIED]`，值暫列 `1u << 6`）。
3. `ARG_IC_ICTRL` 的精確 W1C 與獨立 clear-bit 語意（[rpi_hevc.c](../../../../sys/arm64/broadcom/bcm2712/rpi_hevc.c) 的 `rpi_hevc_intr()` 目前僅寫回 `ictrl & ARG_IC_ICTRL_ALL_INT_MASK`）。
4. `RPI_HEVC_STATUS_PU_EXHAUSTED`（目前標記 `[UNVERIFIED]`，值暫列 `1u << 0`）。
5. `RPI_HEVC_STATUS_COEFF_EXHAUSTED`（目前標記 `[UNVERIFIED]`，值暫列 `1u << 1`）。
6. `RPI_PURBASE`（目前標記 `[UNVERIFIED]`，推測基底 `0x8000`）。
7. 尚未定義偏移量的 Phase 1 暫存器：`RPI_SLICEC`、`RPI_BFNUM`、`RPI_BFCONTROL`、`RPI_BFSTATUS`、`RPI_CFGB`、`RPI_PURST`。
8. 尚未定義偏移量的 Phase 2 暫存器：`RPI_COEFFRSTRIDE`、`RPI_BE_*`。
9. `rpi_hevc_hw_reset()` 的硬體 soft-reset 序列（目前於 `#if RPI_HEVC_HW_SUBMIT_VERIFIED` 內為佔位註解）。
10. `rpi_hevc_ioc_submit()` 的實際 Phase 1/2 CABAC 與 DPB 暫存器寫入順序（目前 `#else` 外僅設定 `sc->hw_busy = true`，尚未寫入硬體）。

---

## 3. 分階段驗證與回滾計畫

### Phase 0：靜態核對與 `pt_pa` 位址前置修正（零硬體寫入）
- 依第 2 節清單逐項核對上游 Linux `bcm2712-iommu.c`、`bcm2712-iommu-cache.c` 與 `hevc_d_hw.h`。
- 針對第 1.2 節 `pt_pa` 皆高於 4 GiB 的發現：第一層頁表配置已完成限制至 `BUS_SPACE_MAXADDR_32BIT`（修改後 `pt_pa` 待實機重測）；仍須確認 `MMMU_PT_PA_BASE` shift／寬度，並於實作硬體用第二層頁表時套用相同限制。
- 更新 `bcm2712_iommu.c` 與 `rpi_hevc_reg.h` 中的常數與驗證註解，暫時仍維持兩個巨集為 `0`。

### Phase 1：`iommu2`（`iommu@5100`）與 `iommuc@5b00` 硬體啟用
- 實作 `bcm2712_iommu_hw_enable()`、硬體 L1/L2 PTE 編碼與 `bcm2712_iommu_hw_flush()`（包含 `iommuc@5b00` flush 序列）。
- 僅將 `BCM2712_IOMMU_HW_VERIFIED` 改為 `1`（`RPI_HEVC_HW_SUBMIT_VERIFIED` 維持 `0`）。
- 在 Pi 5 實機以 `hw.bcm2712_iommu.enable=1` 開機，驗證項目：
  - `iommu@5100` 綁定 `iommuc@5b00`，`state` 為 `ready`。
  - `pt_phys` 符合第 1.2 節核定之位址寬度限制。
  - `map_pages` / `unmap_pages` / `bcm2712_iommu_flush()` 無逾時、無 MMU fault、無系統 hang。
  - 確認 `iommu@5200` 與 `iommu@5280` 行為未影響現有開機與顯示路徑。

### Phase 2：`rpi_hevc0` 中斷 W1C 與 `WITNESS` 驗證
- 在實機啟用 `bus_setup_intr()` 路徑前，確認 `ARG_IC_ICTRL` 的 `ACTIVE1` / `ACTIVE2` enable 與 W1C 行為。
- 在啟用 `WITNESS` 的核心上驗證：
  - `rpi_hevc_intr()` 與 `rpi_hevc_ioc_wait()` / `rpi_hevc_hw_reset()` 的 lock 順序無 LOR 或睡眠違規。
  - 觸發單次測試中斷後，`ARG_IC_ICTRL` 對應 `INT` 位元正確清除，不會形成中斷風暴，`irq_count` 如預期遞增且無額外 `EDGE`/`EN` 位元被誤清。
  - 確認 `HEVC_IOC_RESET` 與逾時路徑（`HEVC_JOB_STATUS_TIMEOUT` / `HEVC_JOB_STATUS_RESET`）可正常喚醒等待者。

### Phase 3：HEVC 解碼 smoke test
- 在 Phase 1 與 Phase 2 通過後，才將 `RPI_HEVC_HW_SUBMIT_VERIFIED` 改為 `1`。
- 使用最小合法 Phase 1/2 測試 job 驗證：
  - `HEVC_IOC_SUBMIT` → `HEVC_IOC_WAIT` 回傳 `HEVC_JOB_STATUS_DONE`，且 `jobs_completed` 遞增。
  - `timeouts` 維持為 `0`，輸出緩衝區內容符合預期且無 IOMMU fault。
  - 重複執行後關閉 `/dev/hevc0` 並檢查緩衝區釋放與 `detach` / `kldunload` 路徑無漏釋放或 `WITNESS` 警告。

### 3.1 回滾計畫
- **執行期快速回滾**：在 loader 或 `/boot/loader.conf` 將 `hw.bcm2712_iommu.enable=0` 與 `hw.rpi_hevc.enable=0` 設回預設值；驅動將不會映射或觸碰任何 IOMMU / IOMMUC / HEVC MMIO 暫存器，也不會建立 `/dev/hevc0`。
- **編譯期回滾**：若特定階段於實機失敗，將對應巨集（`RPI_HEVC_HW_SUBMIT_VERIFIED` 與／或 `BCM2712_IOMMU_HW_VERIFIED`）退回 `0`，恢復唯讀快照與 `EOPNOTSUPP` 安全退回行為。
- **局部隔離**：若僅 HEVC 提交路徑異常而 `iommu@5100` 穩定，僅退回 `RPI_HEVC_HW_SUBMIT_VERIFIED=0`，保留 Phase 1 已驗證成果以便單獨排查解碼器暫存器。
