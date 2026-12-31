# BCM2712 IOMMU、HEVC 與 PiSP-BE 實機 Bring-Up 檢查清單

本文件整理 Raspberry Pi 5（BCM2712）上 `bcm2712_iommu`、`rpi_hevc` 與 `rpi_pisp` 三個驅動程式在實機矽晶驗證前的先決順序、編譯期防護旗標（compile-time guard）解除條件，以及安全回退原則。所有內容均依據目前樹內原始碼現況：

- [bcm2712_iommu.c](../../../../sys/arm64/broadcom/bcm2712/bcm2712_iommu.c)
- [bcm2712_iommu.h](../../../../sys/arm64/broadcom/bcm2712/bcm2712_iommu.h)
- [rpi_hevc.c](../../../../sys/arm64/broadcom/bcm2712/rpi_hevc.c)
- [rpi_hevc_reg.h](../../../../sys/arm64/broadcom/bcm2712/rpi_hevc_reg.h)
- [rpi_pisp.c](../../../../sys/arm64/broadcom/bcm2712/rpi_pisp.c)

目前三個驅動程式皆維持預設停用（`enable=0`），且硬體暫存器寫入與任務送出皆由編譯期巨集封鎖（均為 `0`）。

---

## 1. 先決啟動順序與共用 4 GiB Aperture

`rpi_hevc` 與 `rpi_pisp` 在模組相依性上都宣告了 `MODULE_DEPEND(..., bcm2835_firmware, ...)` 與 `MODULE_DEPEND(..., bcm2712_iommu, ...)`，並透過 OFW `"iommus"` 屬性呼叫 `bcm2712_iommu_find()` 綁定同一個 `iommu2` 實例。必須嚴格遵守以下順序：

```text
bcm2835_firmware
  └─> bcm2712_iommu: iommuc@5b00 ("brcm,bcm2712-iommuc", 0x1000005b00, 0x80)
        └─> bcm2712_iommu: iommu2@5100 ("brcm,bcm2712-iommu", 0x1000005100, 0x80)
              ├──> rpi_hevc ("brcm,bcm2712-hevc-dec" / "raspberrypi,hevc-dec")
              └──> rpi_pisp ("raspberrypi,pispbe" / "brcm,bcm2712-pispbe")
```

關鍵硬體與資源配置：

| 元件 | 相容字串 | MMIO 位址 / 大小 | IRQ / Clock | 說明 |
| --- | --- | --- | --- | --- |
| `iommuc` | `brcm,bcm2712-iommuc` | `0x1000005b00` / `0x80` | — | 共用 L2 TLB / cache controller，透過 DT `cache = <&iommuc>` 被 `iommu2` 參考 |
| `iommu2` | `brcm,bcm2712-iommu` | `0x1000005100` / `0x80` | — | HEVC 與 PiSP 使用的 4 GiB IOVA aperture（`0x00000000`–`0xffffffff`，`BCM2712_IOMMU_APERTURE_SIZE`），目前僅唯讀映射與軟體影子頁表 |
| `iommu4` | `brcm,bcm2712-iommu` | `0x1000005200` / `0x80` | — | 板子上另一組 BCM2712 IOMMU（`iommu4@5200`）；HEVC 與 PiSP 不使用 |
| `iommu5` | `brcm,bcm2712-iommu` | `0x1000005280` / `0x80` | — | 板子上另一組 BCM2712 IOMMU（`iommu5@5280`）；HEVC 與 PiSP 不使用 |
| `rpi_hevc` | `brcm,bcm2712-hevc-dec` / `raspberrypi,hevc-dec` | `hevc`: `0x1000800000` / `0x10000`；`intc`: `0x1000840000` / `0x1000` | `GIC_SPI 98`（level high）；firmware clock ID 11 | 建立 `/dev/hevc0`（0660） |
| `rpi_pisp` | `raspberrypi,pispbe` / `brcm,bcm2712-pispbe` | `0x1000880000` / `0x4000` | `GIC_SPI 72`（level high）；firmware clock ID 7 | 建立 `/dev/pisp0`（0660） |

注意事項：

- `iommu2` 與 `iommuc` 必須先就緒（`hw.bcm2712_iommu.enable=1`），`rpi_hevc` / `rpi_pisp` 的 `bcm2712_iommu_find()` 才會回傳有效裝置並將 `iommu_attached` 設為 `1`。
- 未啟用 IOMMU 時，`rpi_hevc_buf_dma_ok()` 與 `rpi_pisp_buf_dma_ok()` 會把 DMA 緩衝區限制在低 4 GiB（在 8/16 GB Pi 5 上特別關鍵）；`contigmalloc()` 目前也以 `BUS_SPACE_MAXADDR_32BIT` 配置。
- `bcm2712_iommu_map_pages()` 與 `bcm2712_iommu_unmap_pages()` 目前只更新軟體影子 2 層頁表（1024 × 1024 × 4 KiB），`bcm2712_iommu_flush()` 回傳 `EOPNOTSUPP`。後續讓 HEVC 與 PiSP-BE 共用 `iommu2` 時，需協調 IOVA 配置器避免位址衝突。

---

## 2. Pi 5 Rev 1.1 實機唯讀載入驗證紀錄

驗證環境：Raspberry Pi 5 Model B Rev 1.1（16 GB），`FreeBSD 16.0-CURRENT #65 rpi5-support-n293303-14be93748e77`（`RPI5-NODEBUG`，`2026-12-31 19:30:01 CST`），以 `kldload bcm2712_iommu rpi_hevc rpi_pisp`（三者皆設 `enable=1`、維持唯讀且所有 `*_HW_VERIFIED` 為 `0`）實測輸出：

| 裝置 / DT 節點 | MMIO / 資源 | 實測關鍵值與狀態 |
| --- | --- | --- |
| `bcm2712_iommu0`（`iommu@5100`） | `0x1000005100-0x100000517f` | `ctrl=0x00000000`、`cap=0x00000fff`、`pt_pa=0x2520c9000` |
| `bcm2712_iommu1`（`iommu@5200`） | `0x1000005200-0x100000527f` | `ctrl=0x00000000`、`cap=0x00000fff`、`pt_pa=0x231eac000` |
| `bcm2712_iommu2`（`iommu@5280`） | `0x1000005280-0x10000052ff` | `ctrl=0x00000000`、`cap=0x00000fff`、`pt_pa=0x377c1d000` |
| `bcm2712_iommu3`（`iommuc@5b00`） | `0x1000005b00-0x1000005b7f` | `state=cache_ready_ro` |
| `rpi_hevc0`（`codec@800000`） | `mem 0x1000800000-0x100080ffff,0x1000840000-0x1000840fff`、`irq 67` | `clock_hz=910014016`、`iommu_attached=1`、`state=ready` |
| `rpi_pisp0`（`pisp_be@880000`） | `mem 0x1000880000-0x1000883fff`、`irq 68` | `clock_hz=910007424`、`iommu_attached=1`、`state=ready` |

實測注意事項：

- **16 GB Pi 5 上的 `pt_pa` 高於 4 GiB（修改前讀數）**：上述 `bcm2712_iommu0/1/2` 實測的 `pt_pa`（`0x2520c9000`、`0x231eac000`、`0x377c1d000`）為 `14be93748e77`（將第一層頁表 `contigmalloc()` 改限 `BUS_SPACE_MAXADDR_32BIT` 之前）的讀數；修改後的 `pt_pa` 待實機重測。後續解除 `BCM2712_IOMMU_HW_VERIFIED` 前，仍必須確認 `MMMU_PT_PA_BASE` 的實體位址位移與位寬（以及硬體用第二層頁表配置）。
- **`cache=none` 為預期行為**：`iommu0/1/2` attach 時顯示 `cache=none` 是因為 `iommuc@5b00`（`bcm2712_iommu3`）在它們之後才完成 attach，驅動於實際使用時再進行延遲查找（lazy lookup）。

---

## 3. 編譯期 Guard 解除前必驗項目

在實機上確認下列項目**全部通過**前，不得將對應的巨集從 `0` 改為 `1`。

### 3.1 `BCM2712_IOMMU_HW_VERIFIED`（[bcm2712_iommu.c](../../../../sys/arm64/broadcom/bcm2712/bcm2712_iommu.c)）

目前僅在 `enable=1` 時唯讀快照 `MMMU_CTRL_OFFSET`（`0x00`）與 `MMMU_ADDR_CAP_OFFSET`（`0x14`），不進行任何硬體寫入。

- [ ] **PTE 格式與 `pt_pa` 位寬**：確認硬體 L1/L2 頁表編碼（4 KiB 與 2 MiB 項目區分、valid 位元、讀寫權限位元、cacheability 位元）與 `MMMU_PT_PA_BASE_OFFSET`（`0x04`）的實體位址位移（PA shift）與位寬（確認是否支援高於 4 GiB 的 `pt_pa`，否則需限制配置於 4 GiB 以下），補齊實機編碼函式取代目前僅含軟體旗標（`BCM2712_IOMMU_SW_*`）的影子頁表。
- [ ] **`CTRL` 與配置暫存器啟用位元**：確認 `MMMU_CTRL_OFFSET`（`0x00`）的 `ENABLE`（bit 0）、`STATS_ENABLE`（bit 1）、`TLB_CLEAR`（bit 2）、`CAP_EXCEEDED`（bit 27）及尚未驗證的 `MMMU_CTRL_CAP_EXCEEDED_ABORT_EN` 正確位元位置；同時確認 `MMMU_ADDR_CAP_OFFSET`（`0x14`）對應 4 GiB aperture 的值與遮罩、`MMMU_SHOOT_DOWN_OFFSET`（`0x18`）、`MMMU_BYPASS_START_OFFSET`（`0x1c`）、`MMMU_BYPASS_END_OFFSET`（`0x20`）、`MMMU_MISC_OFFSET`（`0x24`）各欄位定義。
- [ ] **TLB / `iommuc` flush 序列**：確認 `MMMU_CTRL_TLB_CLEAR` / `MMMU_SHOOT_DOWN_OFFSET` 的輪詢完成條件與逾時上限，以及 `iommuc@5b00`（`0x1000005b00`）的 control/flush/status 暫存器偏移與先後順序，讓 `bcm2712_iommu_hw_flush()` 不再是 stub。
- [ ] **Fault 暫存器清除**：確認非法存取 / fault address 與狀態暫存器偏移、觸發條件與清除語意（確認不會誤清其他控制位元）。

### 3.2 `RPI_HEVC_HW_SUBMIT_VERIFIED`（[rpi_hevc.c](../../../../sys/arm64/broadcom/bcm2712/rpi_hevc.c)、[rpi_hevc_reg.h](../../../../sys/arm64/broadcom/bcm2712/rpi_hevc_reg.h)）

目前 `HEVC_IOC_SUBMIT` 與 `HEVC_IOC_WAIT` 只做參數與緩衝區驗證並回傳 `req->error = EOPNOTSUPP`；中斷處理器尚未註冊（`bus_setup_intr` 受 guard 封鎖）。

- [ ] **`ARG_IC_ICTRL` W1C 與獨立清除語意**：確認 `intc`（`0x1000840000`）的 `ARG_IC_ICTRL`（`0x0000`）中 `ACTIVE1_INT_SET`（bit 0）與 `ACTIVE2_INT_SET`（bit 4）究竟是 Write-1-to-Clear（W1C）還是需要寫入獨立 clear 暫存器；確認未驗證的 `ACTIVE2_EDGE_SET`（bit 5）、`ACTIVE2_EN_SET`（bit 6）位元位置，且 ACK 時僅寫回 `ictrl & ARG_IC_ICTRL_ALL_INT_MASK`，絕不回寫 `EDGE`/`EN`/保留位元。
- [ ] **threaded interrupt 鎖定**：`rpi_hevc_intr()` 已改為 threaded handler（`NULL` filter，`INTR_TYPE_MISC | INTR_MPSAFE`），可以安全取得 `sc->mtx`（`MTX_DEF`）並呼叫 `wakeup(&sc->last_completed_seq)`；解除 guard 前仍待在實機以 `WITNESS` 核心確認無鎖定違規。
- [ ] **Clock gating 與暫存器偏移**：實測透過 `BCM2835_FIRMWARE_CLOCK_ID_HEVC`（ID 11）啟用後的 `dev.rpi_hevc.0.clock_hz` 為 `910014016` Hz（`irq 67`）；仍須確認軟重置（`rpi_hevc_hw_reset()`）後時脈是否穩定，並核對 `rpi_hevc_reg.h` 中所有 `[UNVERIFIED]` 項目（`RPI_PURBASE`、`RPI_HEVC_STATUS_PU_EXHAUSTED`、`RPI_HEVC_STATUS_COEFF_EXHAUSTED`）以及尚未定義的 Phase 1/2 暫存器偏移（如 `RPI_SLICEC`、`RPI_BFNUM`、`RPI_BFCONTROL`、`RPI_BFSTATUS`、`RPI_CFGB`、`RPI_PURST`、`RPI_COEFFRSTRIDE`、`RPI_BE_*`）。

### 3.3 `RPI_PISP_HW_SUBMIT_VERIFIED`（[rpi_pisp.c](../../../../sys/arm64/broadcom/bcm2712/rpi_pisp.c)）

目前 `PISP_IOC_SUBMIT` 與 `PISP_IOC_WAIT` 只做參數與緩衝區驗證並回傳 `req->error = EOPNOTSUPP`；硬體暫存器定義與 `bus_setup_intr()` 尚未接上。

- [ ] **`pispbe` 暫存器基底與 IRQ 對應**：已在 Pi 5 Rev 1.1 實測 `pisp_be@880000` MMIO 範圍為 `0x1000880000-0x1000883fff`、系統 `irq 68`（DT 標示 `GIC_SPI 72` level high），以及 firmware clock ID 7（`BCM2835_FIRMWARE_CLOCK_ID_ISP`）啟用後 `dev.rpi_pisp.0.clock_hz` 為 `910007424` Hz；仍待於解除 guard 前核對實際 stepping 的暫存器配置。
- [ ] **DMA descriptor ring 格式**：確認 PiSP-BE 的 job/config/tiles 緩衝區格式、對齊要求、descriptor ring 暫存器偏移與提交觸發序列，以及與 `rpi_hevc` 共用 `iommu2` 4 GiB aperture 時的 IOVA 配置策略。
- [ ] **W1C 清除語意與中斷同步**：確認 IRQ status / ACK 暫存器偏移與 W1C / clear 語意，清除時僅寫回 masked pending bits；`rpi_pisp_intr()` 已改為 threaded handler（`NULL` filter，`INTR_TYPE_MISC | INTR_MPSAFE`），可以安全取得 `sc->mtx`（`MTX_DEF`）；解除 guard 前仍待在實機以 `WITNESS` 核心確認。

---

## 4. 安全回退原則

1. **預設維持 `enable=0`**：在完整解碼與 ISP 壓力測試通過前，保持 `hw.bcm2712_iommu.enable=0`、`hw.rpi_hevc.enable=0`、`hw.rpi_pisp.enable=0` 為系統預設值，確保一般開機路徑完全不映射也不碰觸這些 MMIO 區域。
2. **單步驗證、逐一放行**：嚴格依 `iommu2`/`iommuc` -> `rpi_hevc` -> `rpi_pisp` -> 兩者並行壓力測試的順序推進，不可同時翻轉多個 `*_HW_VERIFIED` 巨集。
3. **快速回退方式**：
   - 執行期若出現 fault、IRQ storm 或系統掛起，立即於 `loader.conf` 將對應 `hw.*.enable` 設回 `0` 重新開機（`RDTUN` 變數在開機時或模組載入前以 `kenv` 設定皆有效）。
   - 編譯期若驗證失敗，將對應的 `BCM2712_IOMMU_HW_VERIFIED`、`RPI_HEVC_HW_SUBMIT_VERIFIED` 或 `RPI_PISP_HW_SUBMIT_VERIFIED` 設回 `0` 重新建置核心／模組；此時驅動會回到唯讀快照／`EOPNOTSUPP` stub 模式，不會回報假的 `DONE` 狀態。
4. **壓力測試通過門檻**：至少需通過長時間 HEVC 解碼 + PiSP-BE 並行運作、`iommu2` 共用 aperture 映射／解除映射／TLB flush 循環、軟重置（`*_IOC_RESET`）與逾時恢復、以及 `kldunload`（含 `open_count` / `active_maps` 歸零檢查）且在 `WITNESS` / `INVARIANTS` 核心下無警告或記憶體洩漏，才評估調整預設啟用狀態。
